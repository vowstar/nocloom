import NetlistCheck.SymbolicFifo

/-!
# A paired port specification of the direct AXI4 pair

Each handshake is matched to its own counterpart by number: the target AR
numbered `j` carries the source AR numbered `j` among those inside the target
window, the source R numbered `j` answers the source AR numbered `j`, and so
on. Several reads and writes may be open at a time, and W may come before its
AW. A source request outside the window gets a local DECERR answer at the
source and no target handshake.

The observer holds one ghost queue per pairing (`Fifo`). The obligations
compare port bits with the queue heads, so the specification is a bit-vector
formula on each clock edge. `AxiPairCertificate.holds` turns the checked
obligations into the readable statements of `AxiPairs`.
-/

namespace NetlistCheck.Symbolic

open Std.Tactic.BVDecide

variable {n : Netlist}

/-! ## Events -/

/-- A handshake on channel `ch` of one side while reset is high. -/
def Run.shake (r : Run n) (a : AxiNames) (side : Side) (ch : String) (t : Nat) : Bool :=
  r.hi a.rst t && r.fire (a.pre side) ch t

/-- The source address on `ch` has a bit at or above `window` set. -/
def Run.outside (r : Run n) (a : AxiNames) (window : Nat) (ch : String) (t : Nat) : Bool :=
  decide (2 ^ window ≤ r.sig (a.port true ch "addr") t)

/-- A source request on `ch` inside the window. -/
def Run.inside (r : Run n) (a : AxiNames) (window : Nat) (ch : String) (t : Nat) : Bool :=
  r.shake a true ch t && !r.outside a window ch t

/-- The `P` event with the number of the `Q` event at `t` came before `t` and
    meets `R`. -/
def Paired (P Q : Nat → Bool) (t : Nat) (R : Nat → Prop) : Prop :=
  ∃ s, s < t ∧ P s = true ∧ countB P s = countB Q t ∧ R s

/-- Every `P` event is followed within `bound` edges by the `Q` event with its
    number. -/
def Answered (P Q : Nat → Bool) (bound : Nat) : Prop :=
  ∀ s, P s = true → ∃ u, s < u ∧ u ≤ s + bound ∧ Q u = true ∧ countB Q u = countB P s


/-! ## Observer layout -/

/-- A queue field: a port of the pair, or whether a source address is outside
    the window. -/
inductive Field where
  | port (side : Side) (ch f : String)
  | outside (ch : String)
  deriving DecidableEq, Repr, Inhabited

/-- The fields of a forwarded request. -/
def requestFields : List String := ["addr", "len", "size", "burst", "cache", "prot", "id"]

def request (ch : String) : List Field := requestFields.map (.port true ch ·)

/-- The queues, in ghost order: forwarded AR, open source reads, target R to
    return, open target reads, forwarded AW, open source writes, target B to
    return, open target AW, open target W, source W data, kind of each source
    AW, source W not yet answered by a source B. -/
def queueFields : List (List Field) :=
  [request "ar",
   [.port true "ar" "id", .outside "ar"],
   [.port false "r" "data", .port false "r" "resp"],
   [.port false "ar" "id"],
   request "aw",
   [.port true "aw" "id", .outside "aw"],
   [.port false "b" "resp"],
   [.port false "aw" "id"],
   [],
   [.port true "w" "data", .port true "w" "strb", .port true "w" "last"],
   [.outside "aw"],
   []]

def Field.width (n : Netlist) (a : AxiNames) : Field → Nat
  | .port side ch f => n.width (vi n (a.port side ch f))
  | .outside _ => 1

def queueField (i f : Nat) : Field := (queueFields.getD i []).getD f default

def queueWidths (n : Netlist) (a : AxiNames) (i : Nat) : List Nat :=
  (queueFields.getD i []).map (Field.width n a)

def queueSize (n : Netlist) (a : AxiNames) (depth i : Nat) : Nat :=
  depth + depth * (queueWidths n a i).sum

def queueBase (n : Netlist) (a : AxiNames) (depth : Nat) : Nat → Nat
  | 0 => 0
  | i + 1 => queueBase n a depth i + queueSize n a depth i

def queue (n : Netlist) (a : AxiNames) (depth i : Nat) : Fifo :=
  ⟨queueBase n a depth i, depth, queueWidths n a i⟩

/-- Output channels of the design whose valid and payload must hold while the
    channel is stalled: side, channel and payload fields. -/
def holdSpecs : List (Side × String × List String) :=
  [(false, "ar", requestFields ++ ["lock"]), (false, "aw", requestFields ++ ["lock"]),
   (false, "w", ["data", "strb", "last"]), (true, "r", ["data", "resp", "id", "last"]),
   (true, "b", ["resp", "id"])]

def holdSpec (i : Nat) : Side × String × List String := holdSpecs.getD i (true, "", [])

def fieldWidth (n : Netlist) (a : AxiNames) (side : Side) (ch f : String) : Nat :=
  n.width (vi n (a.port side ch f))

/-- Width of field `j` of output channel `i`. -/
def holdWidth (n : Netlist) (a : AxiNames) (i j : Nat) : Nat :=
  fieldWidth n a (holdSpec i).1 (holdSpec i).2.1 ((holdSpec i).2.2.getD j "")

def holdSize (n : Netlist) (a : AxiNames) (i : Nat) : Nat :=
  1 + ((List.range (holdSpec i).2.2.length).map (holdWidth n a i)).sum

/-- The hold bits of each output channel follow the queues: one bit that the
    channel was stalled on the edge before, then that edge's payload. Both
    are 0 while reset is low. -/
def holdBase (n : Netlist) (a : AxiNames) (depth : Nat) : Nat → Nat
  | 0 => queueBase n a depth 12
  | i + 1 => holdBase n a depth i + holdSize n a i

def holdBit (n : Netlist) (a : AxiNames) (depth i j b : Nat) : Nat :=
  holdBase n a depth i + 1 + ((List.range j).map (holdWidth n a i)).sum + b

/-- Ghost bits of the chains: endpoint waits, circuit waits, open queues. -/
structure PairBase where
  blame : Nat → Nat
  wait : Nat → Nat
  opened : Nat → Nat

def pairBase (n : Netlist) (a : AxiNames) (depth k accept bound : Nat) : PairBase :=
  let c := holdBase n a depth 5
  ⟨fun i => c + i * k, fun i => c + 9 * k + i * accept,
   fun i => c + 9 * k + 3 * accept + i * bound⟩

def pairGhosts (n : Netlist) (a : AxiNames) (depth k accept bound : Nat) : Nat :=
  holdBase n a depth 5 + 9 * k + 3 * accept + 5 * bound


/-! ## Observer formulas -/

section Formulas

variable (n : Netlist) (a : AxiNames) (window depth : Nat)

def shakeF (side : Side) (ch : String) : Formula := andF (rstF n a) (fireN n a side ch)

def addrBits (ch : String) : Bits := portBits n (a.port true ch "addr")

def outsideF (ch : String) : Formula :=
  .not (clearF (addrBits n a ch) window (addrBits n a ch).width)

def emptyNot (i : Nat) : Formula := ghostF ((queue n a depth i).valid 0)

def headBits (i f : Nat) : Bits :=
  let q := queue n a depth i
  ⟨(queueWidths n a i).getD f 0, fun b => ghostF (q.bit 0 f b)⟩

def headOut (i f : Nat) : Formula := ghostF ((queue n a depth i).bit 0 f 0)

/-- A source W leaves its queue when the target takes it, or when its AW is
    outside the window. -/
def dropF : Formula :=
  conjF [emptyNot n a depth 9, emptyNot n a depth 10, headOut n a depth 10 0,
    .not (shakeF n a false "w")]

def takeF : Formula := orF (shakeF n a false "w") (dropF n a depth)

def pushF : Nat → Formula
  | 0 => andF (shakeF n a true "ar") (.not (outsideF n a window "ar"))
  | 1 => shakeF n a true "ar"
  | 2 => shakeF n a false "r"
  | 3 => shakeF n a false "ar"
  | 4 => andF (shakeF n a true "aw") (.not (outsideF n a window "aw"))
  | 5 => shakeF n a true "aw"
  | 6 => shakeF n a false "b"
  | 7 => shakeF n a false "aw"
  | 8 => shakeF n a false "w"
  | 9 => shakeF n a true "w"
  | 10 => shakeF n a true "aw"
  | _ => shakeF n a true "w"

def popF : Nat → Formula
  | 0 => shakeF n a false "ar"
  | 1 => shakeF n a true "r"
  | 2 => andF (shakeF n a true "r") (.not (headOut n a depth 1 1))
  | 3 => shakeF n a false "r"
  | 4 => shakeF n a false "aw"
  | 5 => shakeF n a true "b"
  | 6 => andF (shakeF n a true "b") (.not (headOut n a depth 5 1))
  | 7 => shakeF n a false "b"
  | 8 => shakeF n a false "b"
  | 9 => takeF n a depth
  | 10 => takeF n a depth
  | _ => shakeF n a true "b"

def valsF (i f : Nat) : Nat → Formula :=
  match queueField i f with
  | .port side ch g => let x := portBits n (a.port side ch g); fun b => x.at b
  | .outside ch => let o := outsideF n a window ch; fun _ => o

def queueGhosts : Observer :=
  (List.range 12).flatMap fun i =>
    (queue n a depth i).ghosts (pushF n a window i) (popF n a depth i) (valsF n a window i)

/-- The payload that output channel `i` had on the edge before. -/
def prevBits (i j : Nat) : Bits :=
  let start := holdBase n a depth i + 1 + ((List.range j).map (holdWidth n a i)).sum
  ⟨holdWidth n a i j, fun b => ghostF (start + b)⟩

def holdGhosts : Observer :=
  let rst := rstF n a
  (List.range 5).flatMap fun i =>
    let base := holdBase n a depth i
    (base, andF rst (stallN n a (holdSpec i).1 (holdSpec i).2.1)) ::
    (List.range (holdSpec i).2.2.length).flatMap fun j =>
      let start := base + 1 + ((List.range j).map (holdWidth n a i)).sum
      let port := portBits n (a.port (holdSpec i).1 (holdSpec i).2.1 ((holdSpec i).2.2.getD j ""))
      (List.range (holdWidth n a i j)).map fun b => (start + b, andF rst (port.at b))

/-- Waits the endpoints cause, in the order of `AxiWaits`. -/
def pairBlame : Nat → Formula
  | 0 => stallN n a false "ar"
  | 1 => stallN n a false "aw"
  | 2 => stallN n a false "w"
  | 3 => andF (emptyNot n a depth 3) (.not (hiN n (a.port false "r" "valid")))
  | 4 => conjF [emptyNot n a depth 7, emptyNot n a depth 8, .not (hiN n (a.port false "b" "valid"))]
  | 5 => stallN n a true "r"
  | 6 => stallN n a true "b"
  | 7 => conjF [emptyNot n a depth 10, .not (emptyNot n a depth 9),
      .not (hiN n (a.port true "w" "valid"))]
  | _ => conjF [emptyNot n a depth 9, .not (emptyNot n a depth 10),
      .not (hiN n (a.port true "aw" "valid"))]

/-- Queues that must not keep an entry for more than `bound` edges without a
    pop. -/
def pairOpen : List Nat := [0, 1, 4, 5, 9]

def openCond (i : Nat) : Formula :=
  andF (emptyNot n a depth (pairOpen.getD i 0)) (.not (popF n a depth (pairOpen.getD i 0)))

def pairObserver (k accept bound : Nat) : Observer :=
  let p := resetProbe n a
  let cb := pairBase n a depth k accept bound
  queueGhosts n a window depth ++ holdGhosts n a depth ++
  ((List.range 9).flatMap fun i => p.chain (cb.blame i) k (pairBlame n a depth i)) ++
  ((List.range 3).flatMap fun i =>
    p.chain (cb.wait i) accept (stallN n a true (specWaits.getD i ""))) ++
  ((List.range 5).flatMap fun i => p.chain (cb.opened i) bound (openCond n a depth i))

/-- The assumptions on each edge: endpoint waits, aligned full-width INCR
    source requests, and target answers that match an open request. -/
def pairEnv (k accept bound size : Nat) : Formula :=
  let cb := pairBase n a depth k accept bound
  let src := fun ch f => portBits n (a.port true ch f)
  let tgt := fun ch f => portBits n (a.port false ch f)
  conjF (((List.range 9).map fun i =>
      .not (andF (pairBlame n a depth i) (ghostF (cb.blame i + k - 1)))) ++
    (["ar", "aw"].map fun ch =>
      impF (hiN n (a.port true ch "valid")) (conjF [
        clearF (src ch "addr") 0 size,
        isN n (a.port true ch "size") size, isN n (a.port true ch "burst") 1])) ++
    [impF (hiN n (a.port false "r" "valid")) (conjF [emptyNot n a depth 3,
       sameF (tgt "r" "id") (headBits n a depth 3 0), hiN n (a.port false "r" "last"),
       .not (isN n (a.port false "r" "resp") 1)]),
     impF (hiN n (a.port false "b" "valid")) (conjF [emptyNot n a depth 7, emptyNot n a depth 8,
       sameF (tgt "b" "id") (headBits n a depth 7 0),
       .not (isN n (a.port false "b" "resp") 1)])])

def forwardF (ch : String) (i : Nat) (read : Bool) : Formula :=
  let tgt := fun f => portBits n (a.port false ch f)
  impF (shakeF n a false ch) (conjF [emptyNot n a depth i,
    sameF (tgt "addr") (headBits n a depth i 0), sameF (tgt "len") (headBits n a depth i 1),
    sameF (tgt "size") (headBits n a depth i 2), sameF (tgt "burst") (headBits n a depth i 3),
    sameF (tgt "cache") ((if read then readCacheBits else writeCacheBits) (headBits n a depth i 4)),
    sameF (tgt "prot") (headBits n a depth i 5), sameF (tgt "id") (headBits n a depth i 6),
    isN n (a.port false ch "lock") 0])

def forwardWF : Formula :=
  let tgt := fun f => portBits n (a.port false "w" f)
  impF (shakeF n a false "w") (conjF [emptyNot n a depth 9, emptyNot n a depth 10,
    .not (headOut n a depth 10 0),
    sameF (tgt "strb") (headBits n a depth 9 1), sameF (tgt "last") (headBits n a depth 9 2),
    lanesF (tgt "data") (headBits n a depth 9 0) (headBits n a depth 9 1)])

def answerRF : Formula :=
  let src := fun f => portBits n (a.port true "r" f)
  impF (shakeF n a true "r") (conjF [emptyNot n a depth 1,
    sameF (src "id") (headBits n a depth 1 0), hiN n (a.port true "r" "last"),
    .ite (headOut n a depth 1 1) (andF (isN n (a.port true "r" "resp") 3) (zeroF (src "data")))
      (conjF [emptyNot n a depth 2, sameF (src "resp") (headBits n a depth 2 1),
        sameF (src "data") (okayBits (headBits n a depth 2 0) (headBits n a depth 2 1))])])

def answerBF : Formula :=
  let src := fun f => portBits n (a.port true "b" f)
  impF (shakeF n a true "b") (conjF [emptyNot n a depth 5, emptyNot n a depth 11,
    sameF (src "id") (headBits n a depth 5 0),
    .ite (headOut n a depth 5 1) (isN n (a.port true "b" "resp") 3)
      (andF (emptyNot n a depth 6) (sameF (src "resp") (headBits n a depth 6 0)))])

def pairWaitF (k accept bound i : Nat) : Formula :=
  .not (andF (stallN n a true (specWaits.getD i ""))
    (ghostF ((pairBase n a depth k accept bound).wait i + accept - 1)))

def pairOpenF (k accept bound i : Nat) : Formula :=
  .not (andF (openCond n a depth i)
    (ghostF ((pairBase n a depth k accept bound).opened i + bound - 1)))

/-- A stalled output channel keeps its valid high and its payload. -/
def holdF (i : Nat) : Formula :=
  impF (ghostF (holdBase n a depth i))
    (conjF (hiN n (a.port (holdSpec i).1 (holdSpec i).2.1 "valid") ::
      (List.range (holdSpec i).2.2.length).map fun j =>
        sameF (portBits n (a.port (holdSpec i).1 (holdSpec i).2.1 ((holdSpec i).2.2.getD j "")))
          (prevBits n a depth i j)))

def pairOkF (i : Nat) : Formula :=
  (queue n a depth i).okF (pushF n a window i) (popF n a depth i)

/-- The parts of the port specification on each edge. -/
def pairGoalList (k accept bound : Nat) : List Formula :=
  (List.range 3).map (pairWaitF n a depth k accept bound) ++
  (List.range 5).map (pairOpenF n a depth k accept bound) ++
  (List.range 12).map (pairOkF n a window depth) ++ (List.range 5).map (holdF n a depth) ++
  [forwardF n a depth "ar" 0 true, forwardF n a depth "aw" 4 false, forwardWF n a depth,
   answerRF n a depth, answerBF n a depth]

def pairGoal (k accept bound : Nat) : Formula :=
  conjF (pairGoalList n a window depth k accept bound)

end Formulas


/-! ## The readable specification -/

section Readable

variable (r : Run n) (a : AxiNames)

/-- Source requests: AR and AW aligned to the full data width, with full size
    and INCR bursts. -/
structure AxiSources (size : Nat) : Prop where
  address : ∀ ch ∈ ["ar", "aw"], ∀ t, r.valid a.src ch t = true →
    r.sig (a.port true ch "addr") t % 2 ^ size = 0 ∧ r.sig (a.port true ch "size") t = size ∧
      r.sig (a.port true ch "burst") t = 1

/-- Target answers: an R only for an open target read, with the ID of the
    target AR with its number, last set and no EXOKAY; a B only after the
    target AW and W with its number, with that AW's ID and no EXOKAY. -/
structure AxiTargets : Prop where
  read : ∀ t, r.valid a.tgt "r" t = true →
    Paired (r.shake a false "ar") (r.shake a false "r") t
      (fun s => r.sig (a.port false "r" "id") t = r.sig (a.port false "ar" "id") s) ∧
    r.sig (a.port false "r" "last") t = 1 ∧ r.sig (a.port false "r" "resp") t ≠ 1
  write : ∀ t, r.valid a.tgt "b" t = true →
    Paired (r.shake a false "aw") (r.shake a false "b") t
      (fun s => r.sig (a.port false "b" "id") t = r.sig (a.port false "aw" "id") s) ∧
    countB (r.shake a false "b") t < countB (r.shake a false "w") t ∧
    r.sig (a.port false "b" "resp") t ≠ 1

/-- Endpoint waits of at most `k` consecutive edges: the target taking AR, AW
    and W, the target answering an open read or write, the source taking R
    and B, and the source sending the W or AW that completes a write. -/
structure AxiWaits (k : Nat) : Prop where
  targetTakesAr : Brief k (r.stalled a.tgt "ar")
  targetTakesAw : Brief k (r.stalled a.tgt "aw")
  targetTakesW : Brief k (r.stalled a.tgt "w")
  targetAnswersRead : Brief k fun t =>
    decide (countB (r.shake a false "r") t < countB (r.shake a false "ar") t) &&
      !r.valid a.tgt "r" t
  targetAnswersWrite : Brief k fun t =>
    decide (countB (r.shake a false "b") t < countB (r.shake a false "aw") t) &&
      decide (countB (r.shake a false "b") t < countB (r.shake a false "w") t) &&
      !r.valid a.tgt "b" t
  sourceTakesR : Brief k (r.stalled a.src "r")
  sourceTakesB : Brief k (r.stalled a.src "b")
  sourceSendsW : Brief k fun t =>
    decide (countB (r.shake a true "w") t < countB (r.shake a true "aw") t) &&
      !r.valid a.src "w" t
  sourceSendsAw : Brief k fun t =>
    decide (countB (r.shake a true "aw") t < countB (r.shake a true "w") t) &&
      !r.valid a.src "aw" t

/-- The target AR or AW at `t` carries the fields of the source AR or AW at `s`
    as the generator maps them: address, length, size, burst, protection and
    ID equal, cache mapped, lock cleared. -/
def Carries (ch : String) (read : Bool) (s t : Nat) : Prop :=
  (∀ f ∈ ["addr", "len", "size", "burst", "prot", "id"],
    r.sig (a.port false ch f) t = r.sig (a.port true ch f) s) ∧
  r.sig (a.port false ch "cache") t =
    (if read then readCache else writeCache) (r.sig (a.port true ch "cache") s) ∧
  r.sig (a.port false ch "lock") t = 0

/-- The paired port specification of the direct pair.

    Forwarding: the target AR or AW numbered `j` carries the source AR or AW
    numbered `j` among those inside the window. The target W numbered `j`
    carries the enabled data bytes, strobes and last of the source W for the
    source AW numbered `j` inside the window, where the W and AW of a write
    have the same number.

    Answers: the source R or B numbered `j` answers the source AR or AW
    numbered `j` with its ID. Outside the window the answer is DECERR, with
    read data zero. Inside, it returns the target R or B whose number is the
    request's number among those inside the window, with read data zero
    unless the response is OKAY.

    Holding: a stalled target AR, AW or W, or source R or B, keeps its valid
    high and its payload on the next edge. A source B comes after the W of
    its write.

    Time: each source request channel stalls for at most `accept` consecutive
    edges. Each accepted AR or AW gets its target handshake (inside the window)
    and its source answer within `bound` edges. -/
structure AxiPairs (window accept bound : Nat) : Prop where
  forwardsAr : ∀ t, r.shake a false "ar" t = true →
    Paired (r.inside a window "ar") (r.shake a false "ar") t fun s => Carries r a "ar" true s t
  forwardsAw : ∀ t, r.shake a false "aw" t = true →
    Paired (r.inside a window "aw") (r.shake a false "aw") t fun s => Carries r a "aw" false s t
  forwardsW : ∀ t, r.shake a false "w" t = true →
    Paired (r.inside a window "aw") (r.shake a false "w") t fun s =>
      ∃ w, w < t ∧ r.shake a true "w" w = true ∧
        countB (r.shake a true "w") w = countB (r.shake a true "aw") s ∧
        r.sig (a.port false "w" "strb") t = r.sig (a.port true "w" "strb") w ∧
        r.sig (a.port false "w" "last") t = r.sig (a.port true "w" "last") w ∧
        LanesAgree (r.sig (a.port false "w" "data") t) (r.sig (a.port true "w" "data") w)
          (r.sig (a.port true "w" "strb") w)
  answersR : ∀ t, r.shake a true "r" t = true →
    Paired (r.shake a true "ar") (r.shake a true "r") t fun s =>
      r.sig (a.port true "r" "id") t = r.sig (a.port true "ar" "id") s ∧
      r.sig (a.port true "r" "last") t = 1 ∧
      if r.outside a window "ar" s then
        r.sig (a.port true "r" "resp") t = 3 ∧ r.sig (a.port true "r" "data") t = 0
      else ∃ u, u < t ∧ r.shake a false "r" u = true ∧
        countB (r.shake a false "r") u = countB (r.inside a window "ar") s ∧
        r.sig (a.port true "r" "resp") t = r.sig (a.port false "r" "resp") u ∧
        r.sig (a.port true "r" "data") t =
          if r.sig (a.port false "r" "resp") u = 0 then r.sig (a.port false "r" "data") u else 0
  answersB : ∀ t, r.shake a true "b" t = true →
    Paired (r.shake a true "aw") (r.shake a true "b") t fun s =>
      r.sig (a.port true "b" "id") t = r.sig (a.port true "aw" "id") s ∧
      (∃ w, w < t ∧ r.shake a true "w" w = true ∧
        countB (r.shake a true "w") w = countB (r.shake a true "aw") s) ∧
      if r.outside a window "aw" s then r.sig (a.port true "b" "resp") t = 3
      else ∃ u, u < t ∧ r.shake a false "b" u = true ∧
        countB (r.shake a false "b") u = countB (r.inside a window "aw") s ∧
        r.sig (a.port true "b" "resp") t = r.sig (a.port false "b" "resp") u
  takes : ∀ ch ∈ ["ar", "aw", "w"], ∀ t, 1 ≤ t →
    ∃ i, i ≤ accept ∧ r.stalled a.src ch (t + i) = false
  holds : ∀ side ch fs, (side, ch, fs) ∈ holdSpecs → ∀ t, 1 ≤ t →
    r.stalled (a.pre side) ch t = true → r.valid (a.pre side) ch (t + 1) = true ∧
      ∀ f ∈ fs, r.sig (a.port side ch f) (t + 1) = r.sig (a.port side ch f) t
  arrives : Answered (r.inside a window "ar") (r.shake a false "ar") bound ∧
    Answered (r.shake a true "ar") (r.shake a true "r") bound ∧
    Answered (r.inside a window "aw") (r.shake a false "aw") bound ∧
    Answered (r.shake a true "aw") (r.shake a true "b") bound

end Readable

/-! ## Formulas against the readable signals -/

section Links

variable (r : Run n) {a : AxiNames}

theorem clearF_iff {x : Bits} {e : Edge} {v : Nat} (hx : x.Means n e v) {low top : Nat} :
    Formula.eval n e (clearF x low top) = true ↔
      ∀ b, low ≤ b → b < top → v.testBit b = false := by
  constructor
  · intro h b lo hi
    rw [clearF, conjF_eval] at h
    have := h _ (List.mem_map.mpr ⟨b, by simp [lo, hi], rfl⟩)
    have e' := Bits.at_eval hx b
    simp only [Formula.eval] at this e'
    simp only [BoolExpr.eval, e'] at this
    simpa using this
  · exact clearF_eval hx

theorem low_iff {v w window : Nat} (hv : v < 2 ^ w) :
    (∀ b, window ≤ b → b < w → v.testBit b = false) ↔ v < 2 ^ window := by
  constructor
  · intro h
    apply Nat.lt_pow_two_of_testBit
    intro i hi
    rcases Nat.lt_or_ge i w with lt | ge
    · exact h i hi lt
    · exact Nat.testBit_lt_two_pow (Nat.lt_of_lt_of_le hv (Nat.pow_le_pow_right (by decide) ge))
  · intro h b lo _
    exact Nat.testBit_lt_two_pow (Nat.lt_of_lt_of_le h (Nat.pow_le_pow_right (by decide) lo))

theorem rstF_eval (ok : namesOk n (specNames a) = true) (g : Nat → Nat → Bool) (t : Nat) :
    Formula.eval n (r.edge g t) (rstF n a) = r.hi a.rst t :=
  hiN_eval ok rst_mem g t

theorem shakeF_eval (ok : namesOk n (specNames a) = true) {side : Side} {ch : String}
    (hv : inPorts side ch "valid" = true) (hr : inPorts side ch "ready" = true)
    (g : Nat → Nat → Bool) (t : Nat) :
    Formula.eval n (r.edge g t) (shakeF n a side ch) = r.shake a side ch t := by
  rw [shakeF, andF_eval, rstF_eval r ok, fireN_eval r ok hv hr]
  rfl

theorem outsideF_eval (hwf : n.wf = true) (ok : namesOk n (specNames a) = true) {ch : String}
    (hp : inPorts true ch "addr" = true) (window : Nat) (g : Nat → Nat → Bool) (t : Nat) :
    Formula.eval n (r.edge g t) (outsideF n a window ch) = r.outside a window ch t := by
  have am := portBits_means hwf ok (port_mem hp) r g t
  rw [outsideF, notF_eval, Run.outside]
  have iff := (clearF_iff am (low := window)).trans (low_iff (window := window) am.1)
  cases hc : Formula.eval n (r.edge g t) (clearF (addrBits n a ch) window (addrBits n a ch).width)
  · have : ¬ r.sig (a.port true ch "addr") t < 2 ^ window := fun h => by
      have := iff.mpr h
      rw [show addrBits n a ch = portBits n (a.port true ch "addr") from rfl] at hc
      rw [hc] at this
      exact absurd this (by decide)
    simp only [Bool.not_false]
    exact (decide_eq_true (by omega)).symm
  · have := iff.mp hc
    simp only [Bool.not_true]
    exact (decide_eq_false (by omega)).symm

end Links

/-! ## The certificate -/

def PairLow (n : Netlist) {m : TransactionRefinement.Map} (safe : Certificate n m)
    (a : AxiNames) (depth k accept bound : Nat) : Formula :=
  andF (.literal (.is (.now safe.reset) 0)) (ghostsClear (pairGhosts n a depth k accept bound))

def PairHyp (n : Netlist) {m : TransactionRefinement.Map} (safe : Certificate n m)
    (a : AxiNames) (inv : Formula) (depth k accept bound size : Nat) : Formula :=
  .gate .and inv (andF safe.inv (andF safe.env (andF (pairEnv n a depth k accept bound size)
    (.literal (.is (.now safe.reset) 1)))))

/-- The per-design facts of the paired port specification. -/
structure AxiPairCertificate (n : Netlist) (m : TransactionRefinement.Map)
    (safe : Certificate n m) (a : AxiNames) where
  depth : Nat
  k : Nat
  accept : Nat
  bound : Nat
  window : Nat
  size : Nat
  depthPos : 0 < depth
  kPos : 0 < k
  acceptPos : 0 < accept
  boundPos : 0 < bound
  inv : Formula
  names : namesOk n (specNames a) = true
  caches : cachesOk n a = true
  sameReset : vi n a.rst = safe.reset
  ready : (pairObserver n a window depth k accept bound).ready = true
  okObs : (pairObserver n a window depth k accept bound).ok n
    (pairGhosts n a depth k accept bound) = true
  regs : Formula.regsOnly n inv = true
  safeInv : Formula.noGhost safe.inv = true
  safeEnv : Formula.noGhost safe.env = true
  okLow : Formula.ok n (pairGhosts n a depth k accept bound)
    (PairLow n safe a depth k accept bound) = true
  okShift : Formula.ok n (pairGhosts n a depth k accept bound) (Formula.shift inv) = true
  okHyp : Formula.ok n (pairGhosts n a depth k accept bound)
    (PairHyp n safe a inv depth k accept bound size) = true
  okGoal : Formula.ok n (pairGhosts n a depth k accept bound)
    (pairGoal n a window depth k accept bound) = true
  init : (obligation n (pairObserver n a window depth k accept bound)
    (PairLow n safe a depth k accept bound) (Formula.shift inv)).Unsat
  step : (obligation n (pairObserver n a window depth k accept bound)
    (PairHyp n safe a inv depth k accept bound size) (Formula.shift inv)).Unsat
  goal : (obligation n (pairObserver n a window depth k accept bound)
    (PairHyp n safe a inv depth k accept bound size)
    (pairGoal n a window depth k accept bound)).Unsat

namespace AxiPairCertificate

variable {m : TransactionRefinement.Map} {safe : Certificate n m} {a : AxiNames}
  (c : AxiPairCertificate n m safe a)

abbrev obs : Observer := pairObserver n a c.window c.depth c.k c.accept c.bound
abbrev q (i : Nat) : Fifo := queue n a c.depth i
abbrev gh (r : Run n) : Nat → Nat → Bool := ghostRun n c.obs r

/-- What the observer pushes and pops on queue `i`, and the values of its
    fields, along a run. -/
def push (r : Run n) (i t : Nat) : Bool :=
  Formula.eval n (r.edge (c.gh r) t) (pushF n a c.window i)
def pop (r : Run n) (i t : Nat) : Bool :=
  Formula.eval n (r.edge (c.gh r) t) (popF n a c.depth i)

end AxiPairCertificate

def fieldValue (r : Run n) (a : AxiNames) (window : Nat) : Field → Nat → Nat
  | .port side ch f, t => r.sig (a.port side ch f) t
  | .outside ch, t => if r.outside a window ch t then 1 else 0

theorem getD_map_lt {α β : Type} [Inhabited α] (g : α → β) (d : β) :
    ∀ (l : List α) (f : Nat), f < l.length → (l.map g).getD f d = g (l.getD f default)
  | [], _, h => by simp at h
  | x :: l, 0, _ => rfl
  | x :: l, f + 1, h => by
    simp only [List.map_cons, List.getD_cons_succ]
    exact getD_map_lt g d l f (by simp at h; omega)

/-- Every port a queue holds is a port of the specification. -/
theorem fields_in_ports : ∀ i, i < 12 → ∀ f, f < (queueFields.getD i []).length →
    (match queueField i f with
      | .port side ch fl => inPorts side ch fl
      | .outside ch => inPorts true ch "addr") = true := by decide

section Queues

variable {m : TransactionRefinement.Map} {safe : Certificate n m} {a : AxiNames}
  (c : AxiPairCertificate n m safe a) (r : Run n)

theorem queue_mem {i : Nat} (hi : i < 12) :
    ∀ x ∈ (c.q i).ghosts (pushF n a c.window i) (popF n a c.depth i) (valsF n a c.window i),
      x ∈ c.obs := fun _ h =>
  List.mem_append_left _ (List.mem_append_left _ (List.mem_append_left _
    (List.mem_append_left _ (List.mem_flatMap.mpr ⟨i, List.mem_range.mpr hi, h⟩))))

theorem queue_width {i f : Nat} (hf : f < (queueFields.getD i []).length) :
    (c.q i).width f = (queueField i f).width n a :=
  getD_map_lt _ 0 _ f hf

theorem queue_len (i : Nat) : (c.q i).widths.length = (queueFields.getD i []).length := by
  simp [AxiPairCertificate.q, queue, queueWidths]

theorem vals_eval (g : Nat → Nat → Bool) (t : Nat) {i f b : Nat} (hi : i < 12)
    (hf : f < (c.q i).widths.length) (hb : b < (c.q i).width f) :
    Formula.eval n (r.edge g t) (valsF n a c.window i f b) =
      (fieldValue r a c.window (queueField i f) t).testBit b := by
  rw [queue_len] at hf
  have inp := fields_in_ports i hi f hf
  rw [queue_width c hf] at hb
  unfold valsF
  revert inp hb
  cases queueField i f with
  | port side ch fl =>
    intro _ inp
    exact Bits.at_eval (portBits_means safe.wf c.names (port_mem inp) r g t) b
  | outside ch =>
    intro hb inp
    have : b = 0 := by simp [Field.width] at hb; omega
    subst this
    simp only [fieldValue]
    rw [outsideF_eval r safe.wf c.names inp]
    cases r.outside a c.window ch t <;> rfl

/-- All twelve queues hold what `Fifo.Holds` says before edge `t`. -/
def AllHold (t : Nat) : Prop :=
  ∀ i, i < 12 → (c.q i).Holds (c.gh r) (c.push r i) (c.pop r i)
    (fun f => fieldValue r a c.window (queueField i f)) t

theorem allHold_zero : AllHold c r 0 := fun _ _ => Fifo.Holds.zero (fun _ => rfl)

theorem allHold_succ {t : Nat} (h : AllHold c r t)
    (fit : ∀ i, i < 12 →
      (c.pop r i t = true → c.gh r t ((c.q i).valid 0) = true) ∧
      (c.push r i t = true → c.pop r i t = false →
        c.gh r t ((c.q i).valid ((c.q i).depth - 1)) = false)) :
    AllHold c r (t + 1) := fun i hi =>
  Fifo.Holds.succ r (fun x hx => ghostRun_succ c.ready r (queue_mem c hi x hx) t) rfl rfl
    (fun _ _ hf hb => vals_eval c r _ t hi hf hb) (fit i hi).1 (fit i hi).2 c.depthPos (h i hi)

end Queues

section Events

variable {m : TransactionRefinement.Map} {safe : Certificate n m} {a : AxiNames}
  (c : AxiPairCertificate n m safe a) (r : Run n)

theorem shake_eval {side : Side} {ch : String} (hv : inPorts side ch "valid" = true := by decide)
    (hr : inPorts side ch "ready" = true := by decide) (t : Nat) :
    Formula.eval n (r.edge (c.gh r) t) (shakeF n a side ch) = r.shake a side ch t :=
  shakeF_eval r c.names hv hr _ t

theorem inside_eval {ch : String} (hv : inPorts true ch "valid" = true := by decide)
    (hr : inPorts true ch "ready" = true := by decide)
    (ha : inPorts true ch "addr" = true := by decide) (t : Nat) :
    Formula.eval n (r.edge (c.gh r) t)
      (andF (shakeF n a true ch) (.not (outsideF n a c.window ch))) = r.inside a c.window ch t := by
  rw [andF_eval, notF_eval, shake_eval c r hv hr, outsideF_eval r safe.wf c.names ha]
  rfl

theorem push_eq : c.push r 0 = r.inside a c.window "ar" ∧ c.push r 1 = r.shake a true "ar" ∧
    c.push r 2 = r.shake a false "r" ∧ c.push r 3 = r.shake a false "ar" ∧
    c.push r 4 = r.inside a c.window "aw" ∧ c.push r 5 = r.shake a true "aw" ∧
    c.push r 6 = r.shake a false "b" ∧ c.push r 7 = r.shake a false "aw" ∧
    c.push r 8 = r.shake a false "w" ∧ c.push r 9 = r.shake a true "w" ∧
    c.push r 10 = r.shake a true "aw" := by
  refine ⟨?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_⟩ <;> funext t <;>
    first
    | exact inside_eval c r (t := t)
    | exact shake_eval c r (t := t)

theorem pop_eq : c.pop r 0 = r.shake a false "ar" ∧ c.pop r 1 = r.shake a true "r" ∧
    c.pop r 3 = r.shake a false "r" ∧ c.pop r 4 = r.shake a false "aw" ∧
    c.pop r 5 = r.shake a true "b" ∧ c.pop r 7 = r.shake a false "b" ∧
    c.pop r 8 = r.shake a false "b" := by
  refine ⟨?_, ?_, ?_, ?_, ?_, ?_, ?_⟩ <;> funext t <;> exact shake_eval c r (t := t)

theorem pop2_eq (t : Nat) : c.pop r 2 t =
    (r.shake a true "r" t && !c.gh r t ((c.q 1).bit 0 1 0)) := by
  simp only [AxiPairCertificate.pop, popF, andF_eval, notF_eval,
    shake_eval c r (side := true) (ch := "r"), headOut, ghostF_eval]

theorem pop6_eq (t : Nat) : c.pop r 6 t =
    (r.shake a true "b" t && !c.gh r t ((c.q 5).bit 0 1 0)) := by
  simp only [AxiPairCertificate.pop, popF, andF_eval, notF_eval,
    shake_eval c r (side := true) (ch := "b"), headOut, ghostF_eval]

theorem pop9_eq (t : Nat) : c.pop r 9 t = (r.shake a false "w" t ||
    (c.gh r t ((c.q 9).valid 0) && c.gh r t ((c.q 10).valid 0) && c.gh r t ((c.q 10).bit 0 0 0) &&
      !r.shake a false "w" t)) := by
  simp only [AxiPairCertificate.pop, popF, takeF, dropF, orF_eval, conjF, List.foldr_cons,
    List.foldr_nil, andF_eval, notF_eval, shake_eval c r (side := false) (ch := "w"), emptyNot,
    headOut, ghostF_eval, constF_eval, Bool.and_true, Bool.and_assoc]

theorem pop10_eq : c.pop r 10 = c.pop r 9 := rfl

theorem push11_eq : c.push r 11 = r.shake a true "w" := funext fun t => shake_eval c r (t := t)

theorem pop11_eq : c.pop r 11 = r.shake a true "b" := funext fun t => shake_eval c r (t := t)

end Events

section Heads

variable {m : TransactionRefinement.Map} {safe : Certificate n m} {a : AxiNames}
  (c : AxiPairCertificate n m safe a) (r : Run n)

theorem field_lt {i f : Nat} (hi : i < 12) (hf : f < (queueFields.getD i []).length) (s : Nat) :
    fieldValue r a c.window (queueField i f) s < 2 ^ (c.q i).width f := by
  have inp := fields_in_ports i hi f hf
  rw [queue_width c hf]
  revert inp
  cases queueField i f with
  | port side ch fl =>
    intro inp
    exact (portBits_means safe.wf c.names (port_mem inp) r (fun _ _ => false) s).1
  | outside ch =>
    intro _
    simp only [fieldValue, Field.width]
    split <;> decide

/-- The head of a non-empty queue holds the fields of the push with the
    number of the pops so far. -/
theorem head_means {i t : Nat} (hi : i < 12) (h : AllHold c r t)
    (ne : 0 < countB (c.push r i) t - countB (c.pop r i) t) :
    ∃ s, s < t ∧ c.push r i s = true ∧ countB (c.push r i) s = countB (c.pop r i) t ∧
      ∀ f, f < (queueFields.getD i []).length →
        (headBits n a c.depth i f).Means n (r.edge (c.gh r) t)
          (fieldValue r a c.window (queueField i f) s) := by
  obtain ⟨s, hs, ps, cs, bits⟩ := (h i hi).entry 0 ne
  refine ⟨s, hs, ps, by simpa using cs, fun f hf => ⟨field_lt c r hi hf s, fun b hb => ?_⟩⟩
  rw [headBits, ghostF_eval]
  exact bits f b (by rw [queue_len]; exact hf) hb

theorem valid_head {i t : Nat} (hi : i < 12) (h : AllHold c r t) :
    c.gh r t ((c.q i).valid 0) = decide (0 < countB (c.push r i) t - countB (c.pop r i) t) :=
  (h i hi).valid 0 c.depthPos

end Heads

/-- `brief_chain` when the condition implies the endpoint's wait only up to `t`. -/
theorem brief_upto (r : Run n) {obs : Observer} (ready : obs.ready = true) {p : AxiProbe}
    {k b' : Nat} (kPos : 0 < k) {cond : Formula} (sub : ∀ q ∈ p.chain b' k cond, q ∈ obs)
    {E E' : Nat → Bool} (he : ∀ t, Formula.eval n (r.edge (ghostRun n obs r) t) cond = E t)
    (brief : Brief k E') {t : Nat} (mono : ∀ u, u ≤ t → E u = true → E' u = true) :
    Formula.eval n (r.edge (ghostRun n obs r) t) (.not (andF cond (ghostF (b' + k - 1)))) =
      true := by
  rw [notF_eval, andF_eval, he, ghostF_eval]
  cases hE : E t
  · rfl
  cases hg : ghostRun n obs r t (b' + k - 1)
  · rfl
  exfalso
  have e : b' + k - 1 = b' + (k - 1) := by omega
  rw [e] at hg
  obtain ⟨lt, seen⟩ := chain_held r ready sub he (k - 1) (by omega) t hg
  obtain ⟨i, hi, off⟩ := brief (t - k)
  rcases Nat.lt_or_ge i k with small | big
  · have := seen (k - 1 - i) (by omega)
    have e2 : t - 1 - (k - 1 - i) = t - k + i := by omega
    rw [e2] at this
    rw [mono _ (by omega) this] at off
    exact absurd off (by decide)
  · have e3 : t - k + i = t := by omega
    rw [e3, mono t (Nat.le_refl _) hE] at off
    exact absurd off (by decide)

section Env

variable {m : TransactionRefinement.Map} {safe : Certificate n m} {a : AxiNames}
  (c : AxiPairCertificate n m safe a) (r : Run n)

theorem blame_mem' {i : Nat} (hi : i < 9) :
    ∀ x ∈ (resetProbe n a).chain ((pairBase n a c.depth c.k c.accept c.bound).blame i) c.k
      (pairBlame n a c.depth i), x ∈ c.obs := fun _ h =>
  List.mem_append_left _ (List.mem_append_left _ (List.mem_append_right _
    (List.mem_flatMap.mpr ⟨i, List.mem_range.mpr hi, h⟩)))

theorem wait_mem' {i : Nat} (hi : i < 3) :
    ∀ x ∈ (resetProbe n a).chain ((pairBase n a c.depth c.k c.accept c.bound).wait i) c.accept
      (stallN n a true (specWaits.getD i "")), x ∈ c.obs := fun _ h =>
  List.mem_append_left _ (List.mem_append_right _
    (List.mem_flatMap.mpr ⟨i, List.mem_range.mpr hi, h⟩))

theorem open_mem' {i : Nat} (hi : i < 5) :
    ∀ x ∈ (resetProbe n a).chain ((pairBase n a c.depth c.k c.accept c.bound).opened i) c.bound
      (openCond n a c.depth i), x ∈ c.obs := fun _ h =>
  List.mem_append_right _ (List.mem_flatMap.mpr ⟨i, List.mem_range.mpr hi, h⟩)

theorem nonempty_iff {i t : Nat} (hi : i < 12) (h : AllHold c r t) :
    c.gh r t ((c.q i).valid 0) = decide (countB (c.pop r i) t < countB (c.push r i) t) := by
  rw [valid_head c r hi h]
  exact decide_eq_decide.mpr (by omega)

/-- A target answer that matches its request by number finds that request at
    the queue head. -/
theorem paired_head {i t : Nat} (hi : i < 12) (h : AllHold c r t) {P Q : Nat → Bool}
    (hP : c.push r i = P) (hQ : c.pop r i = Q) {R : Nat → Prop} (pr : Paired P Q t R) :
    c.gh r t ((c.q i).valid 0) = true ∧ ∃ s, R s ∧ ∀ f, f < (queueFields.getD i []).length →
      (headBits n a c.depth i f).Means n (r.edge (c.gh r) t)
        (fieldValue r a c.window (queueField i f) s) := by
  subst hP hQ
  obtain ⟨s, hs, ps, cs, rs⟩ := pr
  have more := countB_lt _ hs ps
  have ne : 0 < countB (c.push r i) t - countB (c.pop r i) t := by omega
  obtain ⟨s', _, ps', cs', means⟩ := head_means c r hi h ne
  have := countB_inj _ ps' ps (cs'.trans cs.symm)
  subst this
  exact ⟨by rw [valid_head c r hi h]; exact decide_eq_true ne, s', rs, means⟩

theorem pairEnv_holds (src : AxiSources r a c.size) (tgt : AxiTargets r a)
    (waits : AxiWaits r a c.k)
    {t : Nat} (h : ∀ u, u ≤ t → AllHold c r u) :
    Formula.eval n (r.edge (c.gh r) t) (pairEnv n a c.depth c.k c.accept c.bound c.size) =
      true := by
  have ⟨p0, p1, p2, p3, p4, p5, p6, p7, p8, p9, p10⟩ := push_eq c r
  have ⟨q0, q1, q3, q4, q5, q7, q8⟩ := pop_eq c r
  have hi := fun {side : Side} {ch f : String} (hp : inPorts side ch f = true) u =>
    hiN_eval (r := r) c.names (port_mem (a := a) hp) (c.gh r) u
  have stall := fun {side : Side} {ch : String} (hv : inPorts side ch "valid" = true)
    (hr : inPorts side ch "ready" = true) u => stallN_eval r c.names hv hr (c.gh r) u
  have bl : ∀ {i : Nat} (hi : i < 9) {E' : Nat → Bool}, Brief c.k E' →
      (∀ u, u ≤ t → Formula.eval n (r.edge (c.gh r) u) (pairBlame n a c.depth i) = true →
        E' u = true) →
      Formula.eval n (r.edge (c.gh r) t) (.not (andF (pairBlame n a c.depth i)
        (ghostF ((pairBase n a c.depth c.k c.accept c.bound).blame i + c.k - 1)))) = true :=
    fun {_} hi {_} brief mono =>
      brief_upto r c.ready c.kPos (blame_mem' c hi) (fun _ => rfl) brief mono
  have direct : ∀ {i : Nat} (hi : i < 9) {E : Nat → Bool}, Brief c.k E →
      (∀ u, Formula.eval n (r.edge (c.gh r) u) (pairBlame n a c.depth i) = E u) →
      Formula.eval n (r.edge (c.gh r) t) (.not (andF (pairBlame n a c.depth i)
        (ghostF ((pairBase n a c.depth c.k c.accept c.bound).blame i + c.k - 1)))) = true :=
    fun {_} hi {_} brief he => bl hi brief fun u _ hu => (he u).symm.trans hu
  have ne := fun {i u : Nat} (hi : i < 12) (hu : u ≤ t) => nonempty_iff c r hi (h u hu)
  simp only [pairEnv]
  rw [conjF_eval]
  intro f hf
  simp only [List.mem_append, List.mem_map, List.mem_range, List.mem_cons, List.mem_nil_iff,
    or_false] at hf
  rcases hf with ((⟨i, hi9, rfl⟩ | ⟨ch, hch, rfl⟩) | rest)
  · rcases i with _ | _ | _ | _ | _ | _ | _ | _ | _ | i
    · exact direct hi9 waits.targetTakesAr (stall (side := false) (ch := "ar") rfl rfl)
    · exact direct hi9 waits.targetTakesAw (stall (side := false) (ch := "aw") rfl rfl)
    · exact direct hi9 waits.targetTakesW (stall (side := false) (ch := "w") rfl rfl)
    · refine bl hi9 waits.targetAnswersRead fun u hu e => ?_
      simp only [pairBlame, andF_eval, notF_eval, emptyNot, ghostF_eval,
        hi (by decide : inPorts false "r" "valid" = true), Bool.and_eq_true] at e
      rw [ne (i := 3) (by decide) hu, p3, q3] at e
      simpa [Run.valid, AxiNames.port, AxiNames.pre] using e
    · refine bl hi9 waits.targetAnswersWrite fun u hu e => ?_
      simp only [pairBlame, conjF, List.foldr_cons, List.foldr_nil, andF_eval, notF_eval,
        emptyNot, ghostF_eval, constF_eval, Bool.and_true,
        hi (by decide : inPorts false "b" "valid" = true), Bool.and_eq_true] at e
      rw [ne (i := 7) (by decide) hu, ne (i := 8) (by decide) hu, p7, q7, p8, q8] at e
      simpa [Run.valid, AxiNames.port, AxiNames.pre, and_assoc] using e
    · exact direct hi9 waits.sourceTakesR (stall (side := true) (ch := "r") rfl rfl)
    · exact direct hi9 waits.sourceTakesB (stall (side := true) (ch := "b") rfl rfl)
    · refine bl hi9 waits.sourceSendsW fun u hu e => ?_
      simp only [pairBlame, conjF, List.foldr_cons, List.foldr_nil, andF_eval, notF_eval,
        emptyNot, ghostF_eval, constF_eval, Bool.and_true,
        hi (by decide : inPorts true "w" "valid" = true), Bool.and_eq_true] at e
      rw [ne (i := 10) (by decide) hu, ne (i := 9) (by decide) hu, p10, p9,
        pop10_eq] at e
      simp only [Bool.not_eq_true', decide_eq_true_eq, decide_eq_false_iff_not, Nat.not_lt] at e
      simp only [Bool.and_eq_true, decide_eq_true_eq, Bool.not_eq_true']
      refine ⟨by omega, ?_⟩
      simpa [Run.valid, AxiNames.port, AxiNames.pre] using e.2.2
    · refine bl hi9 waits.sourceSendsAw fun u hu e => ?_
      simp only [pairBlame, conjF, List.foldr_cons, List.foldr_nil, andF_eval, notF_eval,
        emptyNot, ghostF_eval, constF_eval, Bool.and_true,
        hi (by decide : inPorts true "aw" "valid" = true), Bool.and_eq_true] at e
      rw [ne (i := 10) (by decide) hu, ne (i := 9) (by decide) hu, p10, p9,
        pop10_eq] at e
      simp only [Bool.not_eq_true', decide_eq_true_eq, decide_eq_false_iff_not, Nat.not_lt] at e
      simp only [Bool.and_eq_true, decide_eq_true_eq, Bool.not_eq_true']
      refine ⟨by omega, ?_⟩
      simpa [Run.valid, AxiNames.port, AxiNames.pre] using e.2.2
    · omega
  · have hch' : ch = "ar" ∨ ch = "aw" := by simpa using hch
    rw [impF_eval]
    have pv : inPorts true ch "valid" = true := by rcases hch' with rfl | rfl <;> decide
    have pa : inPorts true ch "addr" = true := by rcases hch' with rfl | rfl <;> decide
    have ps : inPorts true ch "size" = true := by rcases hch' with rfl | rfl <;> decide
    have pb : inPorts true ch "burst" = true := by rcases hch' with rfl | rfl <;> decide
    rw [hi pv]
    cases hv : r.hi (a.port true ch "valid") t
    · rfl
    · obtain ⟨md, sz, bu⟩ := src.address ch (by rcases hch' with rfl | rfl <;> simp) t hv
      have am := portBits_means safe.wf c.names (port_mem pa) r (c.gh r) t
      simp only [Bool.not_true, Bool.false_or]
      rw [conjF_eval]
      intro g hg
      simp only [List.mem_cons, List.mem_nil_iff, or_false] at hg
      rcases hg with rfl | rfl | rfl
      · exact clearF_eval am (fun b _ hb => clear_low md b hb)
      · simp [isN_eval c.names (port_mem ps) (c.gh r) t, sz]
      · simp [isN_eval c.names (port_mem pb) (c.gh r) t, bu]
  · rcases rest with rfl | rfl
    · rw [impF_eval, hi (by decide : inPorts false "r" "valid" = true)]
      cases hv : r.hi (a.port false "r" "valid") t
      · rfl
      · obtain ⟨pr, last, resp⟩ := tgt.read t hv
        obtain ⟨v0, s, rid, means⟩ := paired_head c r (i := 3) (by decide) (h t (Nat.le_refl _))
          p3 q3 pr
        simp only [Bool.not_true, Bool.false_or]
        rw [conjF_eval]
        intro g hg
        simp only [List.mem_cons, List.mem_nil_iff, or_false] at hg
        rcases hg with rfl | rfl | rfl | rfl
        · exact v0
        · exact (sameF_eval (portBits_means safe.wf c.names (port_mem (by decide)) r _ t)
            (means 0 (by decide))).mpr rid
        · rw [hi (by decide : inPorts false "r" "last" = true)]
          show (r.sig _ t == 1) = true
          simp [last]
        · rw [notF_eval, isN_eval c.names (port_mem (by decide : inPorts false "r" "resp" = true))]
          simp [resp]
    · rw [impF_eval, hi (by decide : inPorts false "b" "valid" = true)]
      cases hv : r.hi (a.port false "b" "valid") t
      · rfl
      · obtain ⟨pr, wsent, resp⟩ := tgt.write t hv
        obtain ⟨v0, s, bid, means⟩ := paired_head c r (i := 7) (by decide) (h t (Nat.le_refl _))
          p7 q7 pr
        simp only [Bool.not_true, Bool.false_or]
        rw [conjF_eval]
        intro g hg
        simp only [List.mem_cons, List.mem_nil_iff, or_false] at hg
        rcases hg with rfl | rfl | rfl | rfl
        · exact v0
        · rw [emptyNot, ghostF_eval, ne (i := 8) (by decide) (Nat.le_refl _), p8, q8]
          exact decide_eq_true wsent
        · exact (sameF_eval (portBits_means safe.wf c.names (port_mem (by decide)) r _ t)
            (means 0 (by decide))).mpr bid
        · rw [notF_eval, isN_eval c.names (port_mem (by decide : inPorts false "b" "resp" = true))]
          simp [resp]

end Env

/-- Every port a hold register reads is a port of the specification. -/
theorem holds_in_ports : ∀ i, i < 5 →
    inPorts (holdSpec i).1 (holdSpec i).2.1 "valid" = true ∧
    inPorts (holdSpec i).1 (holdSpec i).2.1 "ready" = true ∧
    ∀ j, j < (holdSpec i).2.2.length →
      inPorts (holdSpec i).1 (holdSpec i).2.1 ((holdSpec i).2.2.getD j "") = true := by decide

section Hold

variable {m : TransactionRefinement.Map} {safe : Certificate n m} {a : AxiNames}
  (c : AxiPairCertificate n m safe a) (r : Run n)

theorem held_mem {i : Nat} (hi : i < 5) :
    (holdBase n a c.depth i,
      andF (rstF n a) (stallN n a (holdSpec i).1 (holdSpec i).2.1)) ∈ c.obs :=
  List.mem_append_left _ (List.mem_append_left _ (List.mem_append_left _
    (List.mem_append_right _ (List.mem_flatMap.mpr ⟨i, List.mem_range.mpr hi,
      List.mem_cons_self⟩))))

theorem prev_mem {i j b : Nat} (hi : i < 5) (hj : j < (holdSpec i).2.2.length)
    (hb : b < holdWidth n a i j) :
    (holdBit n a c.depth i j b, andF (rstF n a)
      ((portBits n (a.port (holdSpec i).1 (holdSpec i).2.1 ((holdSpec i).2.2.getD j ""))).at b)) ∈
      c.obs :=
  List.mem_append_left _ (List.mem_append_left _ (List.mem_append_left _
    (List.mem_append_right _ (List.mem_flatMap.mpr ⟨i, List.mem_range.mpr hi,
      List.mem_cons_of_mem _ (List.mem_flatMap.mpr ⟨j, List.mem_range.mpr hj,
        List.mem_map.mpr ⟨b, List.mem_range.mpr hb, rfl⟩⟩)⟩))))

theorem hold_mem {i : Nat} (hi : i < 5) :
    holdF n a c.depth i ∈ pairGoalList n a c.window c.depth c.k c.accept c.bound :=
  List.mem_append_left _ (List.mem_append_right _
    (List.mem_map.mpr ⟨i, List.mem_range.mpr hi, rfl⟩))

/-- From the hold goal on the next edge: a stalled output channel keeps its
    valid and its payload. -/
theorem hold_at (G : ∀ t, 1 ≤ t → ∀ f ∈ pairGoalList n a c.window c.depth c.k c.accept c.bound,
      Formula.eval n (r.edge (c.gh r) t) f = true)
    (high : ∀ t, 1 ≤ t → r.hi a.rst t = true) {i : Nat} (hi : i < 5) {t : Nat} (ht : 1 ≤ t)
    (st : r.stalled (a.pre (holdSpec i).1) (holdSpec i).2.1 t = true) :
    r.valid (a.pre (holdSpec i).1) (holdSpec i).2.1 (t + 1) = true ∧
      ∀ f ∈ (holdSpec i).2.2, r.sig (a.port (holdSpec i).1 (holdSpec i).2.1 f) (t + 1) =
        r.sig (a.port (holdSpec i).1 (holdSpec i).2.1 f) t := by
  obtain ⟨pv, pr, pf⟩ := holds_in_ports i hi
  have held : c.gh r (t + 1) (holdBase n a c.depth i) = true := by
    rw [AxiPairCertificate.gh, ghostRun_succ c.ready r (held_mem c hi) t, andF_eval,
      rstF_eval r c.names, stallN_eval r c.names pv pr, high t ht]
    exact st
  have hx := G (t + 1) (by omega) _ (hold_mem c hi)
  rw [holdF, impF_eval, ghostF_eval, held, Bool.not_true, Bool.false_or, conjF_eval] at hx
  refine ⟨?_, fun f hf => ?_⟩
  · have := hx _ List.mem_cons_self
    rw [hiN_eval c.names (port_mem pv)] at this
    exact this
  · obtain ⟨j, hj, rfl⟩ := List.mem_iff_getElem.mp hf
    have hj' : (holdSpec i).2.2.getD j "" = (holdSpec i).2.2[j] := by simp [hj]
    have prev : (prevBits n a c.depth i j).Means n (r.edge (c.gh r) (t + 1))
        (r.sig (a.port (holdSpec i).1 (holdSpec i).2.1 ((holdSpec i).2.2.getD j "")) t) := by
      have pm := portBits_means safe.wf c.names (port_mem (pf j hj)) r (c.gh r) t
      refine ⟨pm.1, fun b hb => ?_⟩
      show Formula.eval n _ (ghostF (holdBit n a c.depth i j b)) = _
      rw [ghostF_eval, AxiPairCertificate.gh, ghostRun_succ c.ready r (prev_mem c hi hj hb) t,
        andF_eval, rstF_eval r c.names, high t ht, Bool.true_and]
      exact Bits.at_eval pm b
    have := (sameF_eval (portBits_means safe.wf c.names (port_mem (pf j hj)) r (c.gh r) (t + 1))
      prev).mp (hx _ (List.mem_cons_of_mem _ (List.mem_map.mpr ⟨j, List.mem_range.mpr hj, rfl⟩)))
    rwa [hj'] at this

end Hold

section Induction

variable {m : TransactionRefinement.Map} {safe : Certificate n m} {a : AxiNames}
  (c : AxiPairCertificate n m safe a) {r : Run n}

theorem reset_levels (reset : inputValue n a.rst = some safe.reset)
    (adm : Admitted n a.rst a.src r) :
    r.hi a.rst 0 = false ∧ ∀ t, 1 ≤ t → r.hi a.rst t = true := by
  have hs : signalValue n a.rst = some safe.reset := by simp [signalValue, reset]
  refine ⟨?_, fun t ht => ?_⟩
  · have := adm.start
    rw [← inputValue_eval safe.wf reset (r.inp 0) (r.cur 0)] at this
    simp [Run.hi, signal, hs, this]
  · have := adm.high t ht
    rw [← inputValue_eval safe.wf reset (r.inp t) (r.cur t)] at this
    simp [Run.hi, signal, hs, this]

theorem quiet_zero (low : r.hi a.rst 0 = false) {i : Nat} (hi : i < 12) :
    c.push r i 0 = false ∧ c.pop r i 0 = false := by
  have ⟨p0, p1, p2, p3, p4, p5, p6, p7, p8, p9, p10⟩ := push_eq c r
  have ⟨q0, q1, q3, q4, q5, q7, q8⟩ := pop_eq c r
  have sh : ∀ side ch, r.shake a side ch 0 = false := fun _ _ => by simp [Run.shake, low]
  have ins : ∀ ch, r.inside a c.window ch 0 = false := fun _ => by simp [Run.inside, sh]
  rcases i with _ | _ | _ | _ | _ | _ | _ | _ | _ | _ | _ | i
  · rw [p0, q0]; exact ⟨ins _, sh _ _⟩
  · rw [p1, q1]; exact ⟨sh _ _, sh _ _⟩
  · refine ⟨by rw [p2]; exact sh _ _, ?_⟩; rw [pop2_eq c r, sh]; rfl
  · rw [p3, q3]; exact ⟨sh _ _, sh _ _⟩
  · rw [p4, q4]; exact ⟨ins _, sh _ _⟩
  · rw [p5, q5]; exact ⟨sh _ _, sh _ _⟩
  · refine ⟨by rw [p6]; exact sh _ _, ?_⟩; rw [pop6_eq c r, sh]; rfl
  · rw [p7, q7]; exact ⟨sh _ _, sh _ _⟩
  · rw [p8, q8]; exact ⟨sh _ _, sh _ _⟩
  · refine ⟨by rw [p9]; exact sh _ _, ?_⟩
    rw [pop9_eq c r, sh]
    simp [AxiPairCertificate.gh, ghostRun]
  · refine ⟨by rw [p10]; exact sh _ _, ?_⟩
    rw [pop10_eq, pop9_eq c r, sh]
    simp [AxiPairCertificate.gh, ghostRun]
  · rcases i with _ | i
    · rw [push11_eq c r, pop11_eq c r]; exact ⟨sh _ _, sh _ _⟩
    · omega

theorem ok_mem {i : Nat} (hi : i < 12) :
    pairOkF n a c.window c.depth i ∈ pairGoalList n a c.window c.depth c.k c.accept c.bound :=
  List.mem_append_left _ (List.mem_append_left _ (List.mem_append_right _
    (List.mem_map.mpr ⟨i, List.mem_range.mpr hi, rfl⟩)))

/-- The queue facts and the invariant, edge by edge: the assumptions on edge
    `t` need the queue facts up to `t`, the goal on edge `t` needs the
    assumptions and the invariant, and the queue facts on edge `t + 1` need
    the goal on edge `t`. -/
theorem holds_upto (reset : inputValue n a.rst = some safe.reset)
    (env : safe.env = singleBeat n a.src) (ports : singleBeatOk n a.src = true)
    (adm : Admitted n a.rst a.src r) (src : AxiSources r a c.size) (tgt : AxiTargets r a)
    (waits : AxiWaits r a c.k) :
    ∀ t, (∀ u, u ≤ t → AllHold c r u) ∧
      (1 ≤ t → Formula.eval n (r.edge (c.gh r) t) c.inv = true) ∧
      (1 ≤ t → Formula.eval n (r.edge (c.gh r) t)
        (pairGoal n a c.window c.depth c.k c.accept c.bound) = true) := by
  have admits := safe.admits reset env ports adm.start adm.high adm.single
  have steps := ghostRun_steps c.ready r
  have ⟨low, high⟩ := reset_levels reset adm
  have hyp : ∀ t, 1 ≤ t → (∀ u, u ≤ t → AllHold c r u) →
      Formula.eval n (r.edge (c.gh r) t) c.inv = true →
      Formula.eval n (r.edge (c.gh r) t)
        (PairHyp n safe a c.inv c.depth c.k c.accept c.bound c.size) = true := by
    intro t ht h inv
    have si : Formula.eval n (r.edge (c.gh r) t) safe.inv = true := by
      rw [edge_ghosts, Formula.eval_noGhost _ _ _ c.safeInv]
      exact safe.inv_at admits t ht
    have se : Formula.eval n (r.edge (c.gh r) t) safe.env = true := by
      rw [edge_ghosts, Formula.eval_noGhost _ _ _ c.safeEnv]
      exact admits.env t ht
    have pe := pairEnv_holds c r src tgt waits h
    show Formula.eval n _ (andF c.inv (andF safe.inv (andF safe.env (andF
      (pairEnv n a c.depth c.k c.accept c.bound c.size) (.literal (.is (.now safe.reset) 1)))))) =
      true
    rw [andF_eval, andF_eval, andF_eval, andF_eval, inv, si, se, pe]
    simpa [Formula.eval, Atom.eval, Sig.value, Run.edge] using admits.high t ht
  have goalAt : ∀ t, 1 ≤ t → (∀ u, u ≤ t → AllHold c r u) →
      Formula.eval n (r.edge (c.gh r) t) c.inv = true →
      Formula.eval n (r.edge (c.gh r) t)
        (pairGoal n a c.window c.depth c.k c.accept c.bound) = true := fun t ht h inv =>
    obligation_sound safe.wf c.okObs c.okHyp c.okGoal c.goal _ (steps t) (hyp t ht h inv)
  intro t
  induction t with
  | zero =>
    refine ⟨fun u hu => ?_, fun h => absurd h (by omega), fun h => absurd h (by omega)⟩
    have : u = 0 := by omega
    subst this
    exact allHold_zero c r
  | succ t ih =>
    obtain ⟨hold, inv, goal⟩ := ih
    have fit : ∀ i, i < 12 →
        (c.pop r i t = true → c.gh r t ((c.q i).valid 0) = true) ∧
        (c.push r i t = true → c.pop r i t = false →
          c.gh r t ((c.q i).valid ((c.q i).depth - 1)) = false) := by
      intro i hi
      rcases Nat.eq_zero_or_pos t with rfl | pos
      · have ⟨p0, q0⟩ := quiet_zero c low hi
        exact ⟨fun h => absurd (q0 ▸ h) (by decide), fun h => absurd (p0 ▸ h) (by decide)⟩
      · exact Fifo.okF_holds r rfl rfl ((conjF_eval _ _).mp (goal pos) _ (ok_mem c hi))
    have next := allHold_succ c r (hold t (Nat.le_refl _)) fit
    have hold' : ∀ u, u ≤ t + 1 → AllHold c r u := fun u hu => by
      rcases Nat.lt_or_ge u (t + 1) with lt | ge
      · exact hold u (by omega)
      · have : u = t + 1 := by omega
        subst this
        exact next
    have inv' : Formula.eval n (r.edge (c.gh r) (t + 1)) c.inv = true := by
      rw [← Formula.shift_eval safe.wf (r.follows (c.gh r) t) c.regs]
      rcases Nat.eq_zero_or_pos t with rfl | pos
      · apply obligation_sound safe.wf c.okObs c.okLow c.okShift c.init _ (steps 0)
        rw [PairLow, andF_eval, ghostsClear, (conjF_eval _ _).mpr]
        · simpa [Formula.eval, Atom.eval, Sig.value, Run.edge] using admits.start
        · intro f hf
          obtain ⟨g, _, rfl⟩ := List.mem_map.mp hf
          simp [notF_eval, ghostF_eval, ghostRun]
      · exact obligation_sound safe.wf c.okObs c.okHyp c.okShift c.step _ (steps t)
          (hyp t pos hold (inv pos))
    exact ⟨hold', fun _ => inv', fun _ => goalAt (t + 1) (by omega) hold' inv'⟩

end Induction

section Readable

variable {m : TransactionRefinement.Map} {safe : Certificate n m} {a : AxiNames}
  (c : AxiPairCertificate n m safe a) {r : Run n}

theorem head_bit {i f t v : Nat} (hm : (headBits n a c.depth i f).Means n (r.edge (c.gh r) t) v)
    (pos : 0 < (headBits n a c.depth i f).width) :
    c.gh r t ((c.q i).bit 0 f 0) = v.testBit 0 := by
  have := hm.2 0 pos
  rwa [headBits, ghostF_eval] at this

theorem outside_bit (o : Bool) : (if o = true then 1 else 0).testBit 0 = o := by
  cases o <;> rfl

theorem shake_pos {side : Side} {ch : String} (low : r.hi a.rst 0 = false) {t : Nat}
    (h : r.shake a side ch t = true) : 1 ≤ t := by
  rcases Nat.eq_zero_or_pos t with rfl | pos
  · simp [Run.shake, low] at h
  · exact pos

end Readable

section Main

variable {m : TransactionRefinement.Map} {safe : Certificate n m} {a : AxiNames}
  (c : AxiPairCertificate n m safe a) {r : Run n}

theorem tail_mem {f : Formula}
    (h : f ∈ [forwardF n a c.depth "ar" 0 true, forwardF n a c.depth "aw" 4 false,
      forwardWF n a c.depth, answerRF n a c.depth, answerBF n a c.depth]) :
    f ∈ pairGoalList n a c.window c.depth c.k c.accept c.bound :=
  List.mem_append_right _ h

/-- The forwarded request on `ch` at a target handshake, from the goal. -/
theorem forwards (G : ∀ t, 1 ≤ t → ∀ f ∈ pairGoalList n a c.window c.depth c.k c.accept c.bound,
      Formula.eval n (r.edge (c.gh r) t) f = true)
    (H : ∀ t, AllHold c r t) (low : r.hi a.rst 0 = false)
    {ch : String} {i : Nat} {read : Bool} (hi : i < 12)
    (mem : forwardF n a c.depth ch i read ∈ pairGoalList n a c.window c.depth c.k c.accept c.bound)
    (hv : inPorts false ch "valid" = true) (hr : inPorts false ch "ready" = true)
    (pf : ∀ f ∈ "lock" :: requestFields, inPorts false ch f = true)
    (fld : ∀ f, f < 7 → queueField i f = .port true ch (requestFields.getD f ""))
    (len : (queueFields.getD i []).length = 7)
    (w4 : (headBits n a c.depth i 4).width = 4)
    {P Q : Nat → Bool} (hP : c.push r i = P) (hQ : c.pop r i = Q) :
    ∀ t, r.shake a false ch t = true → Paired P Q t fun s => Carries r a ch read s t := by
  intro t fired
  have ht := shake_pos low fired
  have hx := G t ht _ mem
  simp only [forwardF] at hx
  rw [impF_eval, shakeF_eval r c.names hv hr, fired, Bool.not_true, Bool.false_or, conjF_eval]
    at hx
  simp only [List.forall_mem_cons] at hx
  obtain ⟨v0, addr, alen, size, burst, cache, prot, id, lock⟩ := hx
  rw [emptyNot, ghostF_eval, nonempty_iff c r hi (H t)] at v0
  obtain ⟨s, hs, ps, cs, means⟩ := head_means c r hi (H t)
    (by have := of_decide_eq_true v0; omega)
  subst hP hQ
  refine ⟨s, hs, ps, cs, ⟨fun f hf => ?_, ?_, ?_⟩⟩
  · have pm := fun (f : String) (h : inPorts false ch f = true) =>
      portBits_means safe.wf c.names (port_mem h) r (c.gh r) t
    simp only [List.mem_cons, List.mem_nil_iff, or_false] at hf
    have one : ∀ (j : Nat) (f : String), j < 7 → requestFields.getD j "" = f →
        f ∈ "lock" :: requestFields →
        Formula.eval n (r.edge (c.gh r) t) (sameF (portBits n (a.port false ch f))
          (headBits n a c.depth i j)) = true →
        r.sig (a.port false ch f) t = r.sig (a.port true ch f) s := by
      intro j f hj hf mem h
      have := (sameF_eval (pm _ (pf _ mem)) (means j (by omega))).mp h
      rwa [fld j hj, hf] at this
    rcases hf with rfl | rfl | rfl | rfl | rfl | rfl
    · exact one 0 _ (by decide) rfl (by simp [requestFields]) addr
    · exact one 1 _ (by decide) rfl (by simp [requestFields]) alen
    · exact one 2 _ (by decide) rfl (by simp [requestFields]) size
    · exact one 3 _ (by decide) rfl (by simp [requestFields]) burst
    · exact one 5 _ (by decide) rfl (by simp [requestFields]) prot
    · exact one 6 _ (by decide) rfl (by simp [requestFields]) id
  · have := (sameF_eval (portBits_means safe.wf c.names
      (port_mem (pf "cache" (by simp [requestFields]))) r (c.gh r) t)
      (cacheBits_means (means 4 (by omega)) w4 read)).mp cache
    rwa [fld 4 (by decide)] at this
  · rw [isN_eval c.names (port_mem (pf "lock" (by simp)))] at lock
    simpa using lock

theorem outside_width {i f : Nat} {ch : String} (fo : queueField i f = .outside ch)
    (len : f < (queueFields.getD i []).length) : (headBits n a c.depth i f).width = 1 := by
  show (c.q i).width f = 1
  rw [queue_width c len, fo]
  rfl

/-- The queue head's outside bit at the take of a request. -/
theorem head_outside (H : ∀ t, AllHold c r t) {i f : Nat} {ch : String} (hi : i < 12)
    (fo : queueField i f = .outside ch) (len : f < (queueFields.getD i []).length) {v : Nat}
    (ne : countB (c.pop r i) v < countB (c.push r i) v) :
    ∃ s, c.push r i s = true ∧ countB (c.push r i) s = countB (c.pop r i) v ∧
      c.gh r v ((c.q i).bit 0 f 0) = r.outside a c.window ch s := by
  obtain ⟨s, _, ps, cs, means⟩ := head_means c r hi (H v) (by omega)
  refine ⟨s, ps, cs, ?_⟩
  have := head_bit c (means f len) (by rw [outside_width c fo len]; decide)
  rw [this, fo]
  exact outside_bit _

/-- Responses returned from the target count the requests inside the window. -/
theorem ret_count (H : ∀ t, AllHold c r t)
    (popLt : ∀ i, i < 12 → ∀ t, c.pop r i t = true → countB (c.pop r i) t < countB (c.push r i) t)
    {io ir : Nat} (hio : io < 12) {ch : String} (fo : queueField io 1 = .outside ch)
    (len : 1 < (queueFields.getD io []).length)
    (hq : ∀ v, c.pop r ir v = (c.pop r io v && !c.gh r v ((c.q io).bit 0 1 0))) :
    ∀ t s, c.push r io s = true → countB (c.push r io) s = countB (c.pop r io) t →
      countB (c.pop r ir) t =
        countB (fun v => c.push r io v && !r.outside a c.window ch v) s := by
  intro t s ps cs
  have count := select_count (P := c.push r io) (hit := fun v => !r.outside a c.window ch v)
    (T := c.pop r io) (Q := c.pop r ir) (fun v tv => by
      obtain ⟨s', ps', cs', hb⟩ := head_outside c H hio fo len (popLt io hio v tv)
      exact ⟨s', ps', cs', by rw [hq, tv, hb]; rfl⟩)
    (fun v qv => by
      rw [hq] at qv
      simp only [Bool.and_eq_true] at qv
      exact qv.1) t
  rw [count, flagged_count, cs]

/-- The checked obligations give the paired port specification on every run
    that meets the reset, source, endpoint and answer assumptions. Each
    request is answered within `depth * (bound + 1)` edges. -/
theorem AxiPairCertificate.holds (r : Run n) (reset : inputValue n a.rst = some safe.reset)
    (env : safe.env = singleBeat n a.src) (ports : singleBeatOk n a.src = true)
    (adm : Admitted n a.rst a.src r) (src : AxiSources r a c.size) (tgt : AxiTargets r a)
    (waits : AxiWaits r a c.k) :
    AxiPairs r a c.window c.accept (c.depth * (c.bound + 1)) := by
  have all := holds_upto c reset env ports adm src tgt waits
  have H : ∀ t, AllHold c r t := fun t => (all t).1 t (Nat.le_refl _)
  have G : ∀ t, 1 ≤ t → ∀ f ∈ pairGoalList n a c.window c.depth c.k c.accept c.bound,
      Formula.eval n (r.edge (c.gh r) t) f = true :=
    fun t ht => (conjF_eval _ _).mp ((all t).2.2 ht)
  have ⟨low, high⟩ := reset_levels reset adm
  have ⟨p0, p1, p2, p3, p4, p5, p6, p7, p8, p9, p10⟩ := push_eq c r
  have ⟨q0, q1, q3, q4, q5, q7, q8⟩ := pop_eq c r
  have hr : signalValue n a.rst = some (resetProbe n a).rst := resolved c.names rst_mem
  have popLt : ∀ i, i < 12 → ∀ t, c.pop r i t = true →
      countB (c.pop r i) t < countB (c.push r i) t := by
    intro i hi t pt
    rcases Nat.eq_zero_or_pos t with rfl | pos
    · rw [(quiet_zero c low hi).2] at pt
      exact absurd pt (by decide)
    · have := (Fifo.okF_holds r rfl rfl (G t pos _ (ok_mem c hi))).1 pt
      rw [nonempty_iff c r hi (H t)] at this
      exact of_decide_eq_true this
  have answered : ∀ (i : Nat) (hi : i < 5), Answered (c.push r (pairOpen.getD i 0))
      (c.pop r (pairOpen.getD i 0)) (c.depth * (c.bound + 1)) := by
    intro i hi
    have hq : pairOpen.getD i 0 < 12 := by
      rcases i with _ | _ | _ | _ | _ | i <;> first | decide | omega
    apply arrives_of (popLt _ hq) (fun t => (H t _ hq).fits)
    intro t ht
    have := brief_of_chain r c.ready c.boundPos (open_mem' c hi) (fun _ => rfl) hr high
      (fun u hu ⟨h1, h2⟩ => by
        have w := G u hu (pairOpenF n a c.depth c.k c.accept c.bound i)
          (List.mem_append_left _ (List.mem_append_left _ (List.mem_append_left _
            (List.mem_append_right _ (List.mem_map.mpr ⟨i, List.mem_range.mpr hi, rfl⟩)))))
        rw [pairOpenF, notF_eval, andF_eval, ghostF_eval, h1] at w
        simp [AxiPairCertificate.gh, h2] at w) t ht
    obtain ⟨j, hj, off⟩ := this
    refine ⟨j, hj, ?_⟩
    have e := nonempty_iff c r hq (H (t + j))
    simp only [AxiPairCertificate.gh] at e
    rw [openCond, andF_eval, notF_eval, emptyNot, ghostF_eval, e] at off
    exact off
  refine ⟨?_, ?_, ?_, ?_, ?_, ?_, ?_, ?_⟩
  · exact forwards c G H low (i := 0) (by decide) (tail_mem c (by simp)) (by decide) (by decide)
      (by decide) (fun f hf => by
        rcases f with _ | _ | _ | _ | _ | _ | _ | f <;> first | rfl | omega) rfl
      (by
        have cc := c.caches
        simp only [cachesOk, Bool.and_eq_true, beq_iff_eq] at cc
        exact cc.1) p0 q0
  · exact forwards c G H low (i := 4) (by decide) (tail_mem c (by simp)) (by decide) (by decide)
      (by decide) (fun f hf => by
        rcases f with _ | _ | _ | _ | _ | _ | _ | f <;> first | rfl | omega) rfl
      (by
        have cc := c.caches
        simp only [cachesOk, Bool.and_eq_true, beq_iff_eq] at cc
        exact cc.2) p4 q4
  · intro t fired
    have ht := shake_pos low fired
    have hx := G t ht _ (tail_mem c (f := forwardWF n a c.depth) (by simp))
    simp only [forwardWF] at hx
    rw [impF_eval, shakeF_eval r c.names (by decide) (by decide), fired, Bool.not_true,
      Bool.false_or, conjF_eval] at hx
    simp only [List.forall_mem_cons] at hx
    obtain ⟨v9, v10, kindIn, strb, last, lanes, -⟩ := hx
    rw [emptyNot, ghostF_eval, nonempty_iff c r (by decide) (H t)] at v9 v10
    obtain ⟨sa, hsa, psa, csa, ma⟩ := head_means c r (i := 10) (by decide) (H t)
      (by have := of_decide_eq_true v10; omega)
    obtain ⟨sw, hsw, psw, csw, mw⟩ := head_means c r (i := 9) (by decide) (H t)
      (by have := of_decide_eq_true v9; omega)
    have outA : r.outside a c.window "aw" sa = false := by
      rw [notF_eval, headOut, ghostF_eval] at kindIn
      have hb := head_bit c (ma 0 (by decide)) (by rw [outside_width c rfl (by decide)]; decide)
      have ob : (fieldValue r a c.window (queueField 10 0) sa).testBit 0 =
          r.outside a c.window "aw" sa := outside_bit _
      rw [hb, ob] at kindIn
      simpa using kindIn
    have count := select_count (P := c.push r 10) (hit := fun v => !r.outside a c.window "aw" v)
      (T := c.pop r 10) (Q := r.shake a false "w") (fun v tv => by
        obtain ⟨s', ps', cs', hb⟩ := head_outside c H (i := 10) (f := 0) (by decide) rfl
          (by decide) (popLt 10 (by decide) v tv)
        refine ⟨s', ps', cs', ?_⟩
        cases hw : r.shake a false "w" v
        · rw [pop10_eq, pop9_eq c r, hw] at tv
          simp only [Bool.false_or, Bool.not_false, Bool.and_true, Bool.and_eq_true] at tv
          show false = !r.outside a c.window "aw" s'
          rw [← hb, tv.2]
          rfl
        · have hy := G v (shake_pos low hw) _ (tail_mem c (f := forwardWF n a c.depth) (by simp))
          simp only [forwardWF] at hy
          rw [impF_eval, shakeF_eval r c.names (by decide) (by decide), hw, Bool.not_true,
            Bool.false_or, conjF_eval] at hy
          simp only [List.forall_mem_cons] at hy
          have k := hy.2.2.1
          rw [notF_eval, headOut, ghostF_eval, hb] at k
          simpa using k.symm)
      (fun v qv => by
        rw [pop10_eq, pop9_eq c r, qv]
        rfl) t
    have cin := flagged_count (c.push r 10) (fun v => !r.outside a c.window "aw" v) sa
    rw [csa, ← count, p10] at cin
    rw [p10] at psa
    rw [p9] at psw
    rw [p9] at csw
    refine ⟨sa, hsa, by simp [Run.inside, psa, outA], cin, sw, hsw, psw, ?_, ?_, ?_, ?_⟩
    · rw [csw, ← p10, csa]
      rfl
    · exact (sameF_eval (portBits_means safe.wf c.names (port_mem (by decide)) r _ t)
        (mw 1 (by decide))).mp strb
    · exact (sameF_eval (portBits_means safe.wf c.names (port_mem (by decide)) r _ t)
        (mw 2 (by decide))).mp last
    · exact lanesF_eval (portBits_means safe.wf c.names (port_mem (by decide)) r _ t)
        (mw 0 (by decide)) (mw 1 (by decide)) lanes
  · intro t fired
    have ht := shake_pos low fired
    have hx := G t ht _ (tail_mem c (f := answerRF n a c.depth) (by simp))
    simp only [answerRF] at hx
    rw [impF_eval, shakeF_eval r c.names (by decide) (by decide), fired, Bool.not_true,
      Bool.false_or, conjF_eval] at hx
    simp only [List.forall_mem_cons] at hx
    obtain ⟨v1, rid, rlast, rest, -⟩ := hx
    rw [emptyNot, ghostF_eval, nonempty_iff c r (by decide) (H t)] at v1
    obtain ⟨s, hs, ps, cs, ms⟩ := head_means c r (i := 1) (by decide) (H t)
      (by have := of_decide_eq_true v1; omega)
    have ret := ret_count c H popLt (io := 1) (ir := 2) (by decide) (ch := "ar") rfl (by decide)
      (fun v => by rw [pop2_eq c r, q1]) t s ps cs
    have hb := head_bit c (ms 1 (by decide)) (by rw [outside_width c rfl (by decide)]; decide)
    have ob : (fieldValue r a c.window (queueField 1 1) s).testBit 0 =
        r.outside a c.window "ar" s := outside_bit _
    rw [iteF_eval, headOut, ghostF_eval, hb, ob] at rest
    rw [p1] at ps
    rw [p1, q1] at cs
    refine ⟨s, hs, ps, cs, ?_, ?_, ?_⟩
    · exact (sameF_eval (portBits_means safe.wf c.names (port_mem (by decide)) r _ t)
        (ms 0 (by decide))).mp rid
    · rw [hiN_eval c.names (port_mem (by decide : inPorts true "r" "last" = true))] at rlast
      simpa [Run.hi, Run.sig] using rlast
    · cases ho : r.outside a c.window "ar" s
      · rw [ho] at rest
        simp only [Bool.false_eq_true, if_false]
        simp only [cond_false, conjF_eval, List.forall_mem_cons] at rest
        obtain ⟨v2, resp, data, -⟩ := rest
        rw [emptyNot, ghostF_eval, nonempty_iff c r (by decide) (H t)] at v2
        obtain ⟨u, hu, pu, cu, mu⟩ := head_means c r (i := 2) (by decide) (H t)
          (by have := of_decide_eq_true v2; omega)
        rw [← cu, p1, p2] at ret
        rw [p2] at pu
        have rs := (sameF_eval (portBits_means safe.wf c.names (port_mem (by decide)) r _ t)
          (mu 1 (by decide))).mp resp
        refine ⟨u, hu, pu, ret, rs, ?_⟩
        exact (sameF_eval (portBits_means safe.wf c.names (port_mem (by decide)) r _ t)
          (okayBits_means (mu 0 (by decide)) (mu 1 (by decide)))).mp data
      · rw [ho] at rest
        simp only [if_true]
        simp only [cond_true, andF_eval, Bool.and_eq_true] at rest
        refine ⟨?_, ?_⟩
        · rw [isN_eval c.names (port_mem (by decide : inPorts true "r" "resp" = true))] at rest
          simpa using rest.1
        · have := zeroF_eval (portBits_means safe.wf c.names
            (port_mem (by decide : inPorts true "r" "data" = true)) r (c.gh r) t)
          rw [this] at rest
          simpa using rest.2
  · intro t fired
    have ht := shake_pos low fired
    have hx := G t ht _ (tail_mem c (f := answerBF n a c.depth) (by simp))
    simp only [answerBF] at hx
    rw [impF_eval, shakeF_eval r c.names (by decide) (by decide), fired, Bool.not_true,
      Bool.false_or, conjF_eval] at hx
    simp only [List.forall_mem_cons] at hx
    obtain ⟨v5, v11, bid, rest, -⟩ := hx
    rw [emptyNot, ghostF_eval, nonempty_iff c r (by decide) (H t)] at v5
    rw [emptyNot, ghostF_eval, nonempty_iff c r (by decide) (H t), push11_eq c r,
      pop11_eq c r] at v11
    obtain ⟨s, hs, ps, cs, ms⟩ := head_means c r (i := 5) (by decide) (H t)
      (by have := of_decide_eq_true v5; omega)
    have ret := ret_count c H popLt (io := 5) (ir := 6) (by decide) (ch := "aw") rfl (by decide)
      (fun v => by rw [pop6_eq c r, q5]) t s ps cs
    have hb := head_bit c (ms 1 (by decide)) (by rw [outside_width c rfl (by decide)]; decide)
    have ob : (fieldValue r a c.window (queueField 5 1) s).testBit 0 =
        r.outside a c.window "aw" s := outside_bit _
    rw [iteF_eval, headOut, ghostF_eval, hb, ob] at rest
    rw [p5] at ps
    rw [p5, q5] at cs
    refine ⟨s, hs, ps, cs, ?_, ?_, ?_⟩
    · exact (sameF_eval (portBits_means safe.wf c.names (port_mem (by decide)) r _ t)
        (ms 0 (by decide))).mp bid
    · obtain ⟨w, _, hw, pw, cw⟩ := countB_cross (r.shake a true "w")
        (j := countB (r.shake a true "aw") s) (t := 0) (Nat.zero_le _) t (Nat.zero_le _)
        (by have := of_decide_eq_true v11; omega)
      exact ⟨w, hw, pw, cw⟩
    · cases ho : r.outside a c.window "aw" s
      · rw [ho] at rest
        simp only [Bool.false_eq_true, if_false]
        simp only [cond_false, andF_eval, Bool.and_eq_true] at rest
        obtain ⟨v6, resp⟩ := rest
        rw [emptyNot, ghostF_eval, nonempty_iff c r (by decide) (H t)] at v6
        obtain ⟨u, hu, pu, cu, mu⟩ := head_means c r (i := 6) (by decide) (H t)
          (by have := of_decide_eq_true v6; omega)
        rw [← cu, p5, p6] at ret
        rw [p6] at pu
        exact ⟨u, hu, pu, ret, (sameF_eval (portBits_means safe.wf c.names (port_mem (by decide))
          r _ t) (mu 0 (by decide))).mp resp⟩
      · rw [ho] at rest
        simp only [if_true]
        simp only [cond_true] at rest
        rw [isN_eval c.names (port_mem (by decide : inPorts true "b" "resp" = true))] at rest
        simpa using rest
  · intro ch hch t ht
    have idx : ∃ i, i < 3 ∧ specWaits.getD i "" = ch := by
      simp only [List.mem_cons, List.mem_nil_iff, or_false] at hch
      rcases hch with rfl | rfl | rfl
      · exact ⟨0, by decide, rfl⟩
      · exact ⟨1, by decide, rfl⟩
      · exact ⟨2, by decide, rfl⟩
    obtain ⟨i, hi, rfl⟩ := idx
    have pv : inPorts true (specWaits.getD i "") "valid" = true ∧
        inPorts true (specWaits.getD i "") "ready" = true := by
      rcases i with _ | _ | _ | i <;> first | decide | omega
    exact brief_of_chain r c.ready c.acceptPos (wait_mem' c hi)
      (fun u => stallN_eval r c.names pv.1 pv.2 _ u) hr high (fun u hu ⟨h1, h2⟩ => by
        have w := G u hu (pairWaitF n a c.depth c.k c.accept c.bound i)
          (List.mem_append_left _ (List.mem_append_left _ (List.mem_append_left _
            (List.mem_append_left _ (List.mem_map.mpr ⟨i, List.mem_range.mpr hi, rfl⟩)))))
        rw [pairWaitF, notF_eval, andF_eval, stallN_eval r c.names pv.1 pv.2, ghostF_eval, h1] at w
        simp [AxiPairCertificate.gh, h2] at w) t ht
  · intro side ch fs mem t ht st
    simp only [holdSpecs, requestFields, List.cons_append, List.nil_append, List.mem_cons,
      List.mem_nil_iff, or_false, Prod.mk.injEq] at mem
    rcases mem with ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ | ⟨rfl, rfl, rfl⟩ |
      ⟨rfl, rfl, rfl⟩
    · exact hold_at c r G high (i := 0) (by decide) ht st
    · exact hold_at c r G high (i := 1) (by decide) ht st
    · exact hold_at c r G high (i := 2) (by decide) ht st
    · exact hold_at c r G high (i := 3) (by decide) ht st
    · exact hold_at c r G high (i := 4) (by decide) ht st
  · have a0 := answered 0 (by decide)
    have a1 := answered 1 (by decide)
    have a2 := answered 2 (by decide)
    have a3 := answered 3 (by decide)
    simp only [pairOpen, List.getD_cons_zero, List.getD_cons_succ] at a0 a1 a2 a3
    rw [p0, q0] at a0
    rw [p1, q1] at a1
    rw [p4, q4] at a2
    rw [p5, q5] at a3
    exact ⟨a0, a1, a2, a3⟩

end Main

end NetlistCheck.Symbolic
