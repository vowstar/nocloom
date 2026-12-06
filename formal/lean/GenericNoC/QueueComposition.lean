namespace GenericNoC.QueueComposition

/-- One accepted input and one accepted output at most. The words already
    stored come before the new input, and any output leaves from the head. -/
def Edge (size : Nat) (before after : List α) (input output : Option α) : Prop :=
  before.length ≤ size ∧ after.length ≤ size ∧
    before ++ input.toList = output.toList ++ after

/-- A chain records the shared transfer at each connection. Its contents
    list words in delivery order, downstream storage before upstream storage. -/
inductive Chain (α : Type) : Nat → List α → List α → Option α → Option α → Prop where
  | direct (word : Option α) : Chain α 0 [] [] word word
  | connect {up down : Nat} {q q' r r' : List α} {i wire o : Option α} :
      Edge up q q' i wire → Chain α down r r' wire o →
        Chain α (up + down) (r ++ q) (r' ++ q') i o

theorem Chain.sound {size : Nat} {before after : List α} {input output : Option α}
    (h : Chain α size before after input output) : Edge size before after input output := by
  induction h with
  | direct word => simp [Edge]
  | @connect up down q q' r r' i wire o head _ rest =>
    obtain ⟨hq, hq', head⟩ := head
    obtain ⟨hr, hr', rest⟩ := rest
    simp only [Edge, List.length_append]
    refine ⟨by omega, by omega, ?_⟩
    calc
      (r ++ q) ++ i.toList = r ++ (q ++ i.toList) := List.append_assoc _ _ _
      _ = (r ++ wire.toList) ++ q' := by rw [head, List.append_assoc]
      _ = o.toList ++ (r' ++ q') := by rw [rest, List.append_assoc]

/-- One byte-conserving stage transition. Input and output transfers carry
    arbitrary byte lists (empty when idle, a fragment's bytes on a handshake),
    covering pipes, 2:1 serializers, 1:2 or wider deserializers and crossings. -/
def ByteEdge (cap : Nat) (before after inp out : List β) : Prop :=
  before.length ≤ cap ∧ after.length ≤ cap ∧
    before ++ inp = out ++ after

theorem ByteEdge.compose {up down : Nat} {q q' r r' inp mid out : List β}
    (h1 : ByteEdge up q q' inp mid) (h2 : ByteEdge down r r' mid out) :
    ByteEdge (up + down) (r ++ q) (r' ++ q') inp out := by
  obtain ⟨hq, hq', he1⟩ := h1
  obtain ⟨hr, hr', he2⟩ := h2
  simp only [ByteEdge, List.length_append]
  refine ⟨by omega, by omega, ?_⟩
  calc
    (r ++ q) ++ inp = r ++ (q ++ inp) := List.append_assoc _ _ _
    _ = (r ++ mid) ++ q' := by rw [he1, List.append_assoc]
    _ = out ++ (r' ++ q') := by rw [he2, List.append_assoc]

/-- Inductive composition of byte-conserving stages in link order.
    Downstream buffered bytes appear ahead of upstream buffered bytes. -/
inductive ByteChain (β : Type) : Nat → List β → List β → List β → List β → Prop where
  | direct (bytes : List β) : ByteChain β 0 [] [] bytes bytes
  | connect {up down : Nat} {q q' r r' inp mid out : List β} :
      ByteEdge up q q' inp mid → ByteChain β down r r' mid out →
        ByteChain β (up + down) (r ++ q) (r' ++ q') inp out

theorem ByteChain.sound {cap : Nat} {before after inp out : List β}
    (h : ByteChain β cap before after inp out) : ByteEdge cap before after inp out := by
  induction h with
  | direct bytes => simp [ByteEdge]
  | connect head _ rest => exact ByteEdge.compose head rest

/-- Multi-step byte conservation across a finite trace of transitions. -/
inductive ByteTrace (β : Type) (cap : Nat) :
    List β → List β → List β → List β → Prop where
  | nil (q : List β) (h : q.length ≤ cap) : ByteTrace β cap q q [] []
  | cons {q0 q1 q2 inp out inps outs : List β} :
      ByteEdge cap q0 q1 inp out → ByteTrace β cap q1 q2 inps outs →
        ByteTrace β cap q0 q2 (inp ++ inps) (out ++ outs)

theorem ByteTrace.sound {cap : Nat} {q0 qn inps outs : List β}
    (h : ByteTrace β cap q0 qn inps outs) : ByteEdge cap q0 qn inps outs := by
  induction h with
  | nil q hq => exact ⟨hq, hq, by simp⟩
  | @cons q0 q1 q2 inp out inps outs step _ rest =>
    obtain ⟨h0, _, hstep⟩ := step
    obtain ⟨_, h2, hrest⟩ := rest
    refine ⟨h0, h2, ?_⟩
    calc
      q0 ++ (inp ++ inps) = (q0 ++ inp) ++ inps := (List.append_assoc _ _ _).symm
      _ = (out ++ q1) ++ inps := by rw [hstep]
      _ = out ++ (q1 ++ inps) := List.append_assoc _ _ _
      _ = out ++ (outs ++ q2) := by rw [hrest]
      _ = (out ++ outs) ++ q2 := (List.append_assoc _ _ _).symm

/-- Handshake interface observation at one cycle boundary. -/
structure OutputStep (β : Type) where
  valid : Bool
  ready : Bool
  payload : List β

/-- Stalled payload stability: valid and not ready holds valid and payload to the next cycle. -/
def StallStable (prev next : OutputStep β) : Prop :=
  prev.valid = true → prev.ready = false →
    next.valid = true ∧ next.payload = prev.payload

/-- Reset safety: after reset, storage is empty and output valid is deasserted. -/
def ResetSafe (stored : List β) (step : OutputStep β) : Prop :=
  stored = [] ∧ step.valid = false

/-- A chain of stall-preserving stages: each stage maps a stall-stable upstream
    boundary to a stall-stable downstream boundary. -/
inductive StallChain (β : Type) :
    OutputStep β → OutputStep β → OutputStep β → OutputStep β → Prop where
  | nil (prev next : OutputStep β) : StallChain β prev next prev next
  | cons {uPrev uNext mPrev mNext dPrev dNext : OutputStep β} :
      (StallStable uPrev uNext → StallStable mPrev mNext) →
      StallChain β mPrev mNext dPrev dNext →
        StallChain β uPrev uNext dPrev dNext

theorem stallChain_sound {uPrev uNext dPrev dNext : OutputStep β}
    (hchain : StallChain β uPrev uNext dPrev dNext)
    (hup : StallStable uPrev uNext) :
    StallStable dPrev dNext := by
  induction hchain with
  | nil _ _ => exact hup
  | cons hstep _ ih => exact ih (hstep hup)

/-- Reset safety of a composed chain: empty storage and quiet output at every stage. -/
inductive ChainResetSafe (β : Type) : List β → OutputStep β → Prop where
  | direct {step : OutputStep β} :
      ResetSafe ([] : List β) step → ChainResetSafe β [] step
  | connect {q r : List β} {midStep outStep : OutputStep β} :
      ResetSafe q midStep → ChainResetSafe β r outStep →
        ChainResetSafe β (r ++ q) outStep

theorem ChainResetSafe.sound {stored : List β} {step : OutputStep β}
    (h : ChainResetSafe β stored step) : ResetSafe stored step := by
  induction h with
  | direct hr => exact hr
  | connect head _ rest =>
    obtain ⟨hq, _⟩ := head
    obtain ⟨hr, hv⟩ := rest
    exact ⟨by simp [hq, hr], hv⟩

/-- Link stage kinds reported in the map's `network.link_stages` and path report. -/
inductive StageKind where
  | pipe
  | serializer
  | deserializer
  | crossing
deriving DecidableEq, Repr

/-- One stage in a link chain with input word, output word and slot count. -/
structure LinkStage where
  kind : StageKind
  inWord : Nat
  outWord : Nat
  slots : Nat
deriving DecidableEq, Repr

/-- Supported transport word sizes in bytes: 4, 8, 16, 32, 64 and 128. -/
def validWord (w : Nat) : Bool :=
  w == 4 || w == 8 || w == 16 || w == 32 || w == 64 || w == 128

/-- Local well-formedness of one link stage. Edge-aligned crossings carry zero FIFO slots
    plus one receive stage, so crossings allow `slots ≥ 0`. -/
def checkStage (s : LinkStage) : Bool :=
  validWord s.inWord && validWord s.outWord &&
  match s.kind with
  | .pipe => s.inWord == s.outWord && s.slots > 0
  | .serializer => s.inWord == 2 * s.outWord
  | .deserializer => s.outWord > s.inWord && s.outWord % s.inWord == 0
  | .crossing => s.inWord == s.outWord

/-- Decidable check that a list of stages forms a valid word-matched chain from
    `startWord` to `endWord`. -/
def checkLinkChain (startWord endWord : Nat) : List LinkStage → Bool
  | [] => validWord startWord && startWord == endWord
  | s :: rest => checkStage s && s.inWord == startWord && checkLinkChain s.outWord endWord rest

/-- Byte capacity bound contributed by one stage. -/
def stageCap (s : LinkStage) : Nat :=
  match s.kind with
  | .pipe => s.slots * s.inWord
  | .serializer => s.inWord
  | .deserializer => s.outWord
  | .crossing => (s.slots + 1) * s.inWord

/-- Total byte capacity of a chain of link stages. -/
def chainCap : List LinkStage → Nat
  | [] => 0
  | s :: rest => stageCap s + chainCap rest

/-- A word-typed byte-conserving transition: both endpoint word widths are valid
    transport words, the input and output transfers fit within their respective
    word widths, and stored plus transferred bytes are conserved within `cap`. -/
def WordByteEdge (inWord outWord cap : Nat) (before after inp out : List β) : Prop :=
  validWord inWord = true ∧ validWord outWord = true ∧
  inp.length ≤ inWord ∧ out.length ≤ outWord ∧
  ByteEdge cap before after inp out

/-- One stage's byte-conserving edge respecting its declared input and output word sizes. -/
def StageEdge (s : LinkStage) (before after inp out : List β) : Prop :=
  inp.length ≤ s.inWord ∧ out.length ≤ s.outWord ∧
  ByteEdge (stageCap s) before after inp out

/-- Stage-by-stage realization of a stage list where each stage satisfies `StageEdge`. -/
inductive StageChain (β : Type) :
    Nat → List LinkStage → List β → List β → List β → List β → Prop where
  | nil (w : Nat) (bytes : List β) (hlen : bytes.length ≤ w) :
      StageChain β w [] [] [] bytes bytes
  | cons {s : LinkStage} {rest : List LinkStage} {q q' r r' inp mid out : List β} :
      StageEdge s q q' inp mid →
      StageChain β s.outWord rest r r' mid out →
        StageChain β s.inWord (s :: rest) (r ++ q) (r' ++ q') inp out

theorem checkLinkChain_validWords {startWord endWord : Nat} {stages : List LinkStage}
    (h : checkLinkChain startWord endWord stages = true) :
    validWord startWord = true ∧ validWord endWord = true := by
  induction stages generalizing startWord with
  | nil =>
    simp [checkLinkChain] at h
    rcases h with ⟨hv, heq⟩
    exact ⟨hv, heq ▸ hv⟩
  | cons s rest ih =>
    simp only [checkLinkChain, Bool.and_eq_true, beq_iff_eq] at h
    rcases h with ⟨⟨hs, hin⟩, hrest⟩
    have hsw : validWord s.inWord = true := by
      simp only [checkStage, Bool.and_eq_true] at hs
      exact hs.1.1
    exact ⟨hin ▸ hsw, (ih hrest).2⟩

theorem checkLinkChain_conserves {startWord endWord : Nat} {stages : List LinkStage}
    {before after inp out : List β}
    (hchk : checkLinkChain startWord endWord stages = true)
    (hrun : StageChain β startWord stages before after inp out) :
    WordByteEdge startWord endWord (chainCap stages) before after inp out := by
  induction hrun with
  | nil w bytes hlen =>
    simp only [checkLinkChain, Bool.and_eq_true, beq_iff_eq] at hchk
    rcases hchk with ⟨hv, heq⟩
    refine ⟨hv, heq ▸ hv, hlen, heq ▸ hlen, ?_⟩
    simp [chainCap, ByteEdge]
  | @cons s rest q q' r r' inp mid out hhead hrest ih =>
    simp only [checkLinkChain, Bool.and_eq_true, beq_iff_eq] at hchk
    rcases hchk with ⟨⟨hs, _⟩, htail⟩
    have hsw : validWord s.inWord = true := by
      simp only [checkStage, Bool.and_eq_true] at hs
      exact hs.1.1
    obtain ⟨_, hend, _, hout, htail_edge⟩ := ih htail
    obtain ⟨hin, _, hhead_edge⟩ := hhead
    exact ⟨hsw, hend, hin, hout, ByteEdge.compose hhead_edge htail_edge⟩

theorem checkLinkChain_false_of_mismatch {startWord endWord : Nat} {s : LinkStage}
    {rest : List LinkStage} (hne : s.inWord ≠ startWord) :
    checkLinkChain startWord endWord (s :: rest) = false := by
  have hbeq : (s.inWord == startWord) = false := beq_false_of_ne hne
  simp [checkLinkChain, hbeq]

end GenericNoC.QueueComposition
