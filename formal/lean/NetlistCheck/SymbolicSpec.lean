import NetlistCheck.SymbolicLive

/-!
# Port values in formulas

Helpers for specifications stated on the AXI ports of the direct pair: the
bits of a named port or of ghost bits as formulas (`Bits`), equal values,
cleared bits, byte lanes, the cache mapping of the generator, and the ports a
specification may read. `SymbolicPairs.lean` builds the paired specification
from them.
-/
namespace NetlistCheck.Symbolic

open Std.Tactic.BVDecide

variable {n : Netlist}

/-! ## Bit vectors in formulas -/

/-- The bits of a value on an edge, as formulas. -/
structure Bits where
  width : Nat
  bit : Nat → Formula

def Bits.at (x : Bits) (b : Nat) : Formula := if b < x.width then x.bit b else .const false

/-- `x` denotes `v` on edge `e`. -/
def Bits.Means (n : Netlist) (x : Bits) (e : Edge) (v : Nat) : Prop :=
  v < 2 ^ x.width ∧ ∀ b, b < x.width → Formula.eval n e (x.bit b) = v.testBit b

theorem Bits.at_eval {x : Bits} {e : Edge} {v : Nat} (h : x.Means n e v) (b : Nat) :
    Formula.eval n e (x.at b) = v.testBit b := by
  unfold Bits.at
  split
  · exact h.2 b ‹_›
  · rename_i hb
    have : v < 2 ^ b := Nat.lt_of_lt_of_le h.1 (Nat.pow_le_pow_right (by decide) (by omega))
    simp [Formula.eval, BoolExpr.eval, Nat.testBit_lt_two_pow this]

def conjF (l : List Formula) : Formula := l.foldr andF (.const true)

theorem conjF_eval (e : Edge) :
    ∀ l : List Formula, Formula.eval n e (conjF l) = true ↔ ∀ f ∈ l, Formula.eval n e f = true
  | [] => by simp [conjF, Formula.eval]
  | f :: l => by
    have := conjF_eval e l
    simp only [conjF, List.foldr_cons] at this ⊢
    simp [andF_eval, this]

/-- Equal values, bit by bit. -/
def sameF (x y : Bits) : Formula :=
  conjF ((List.range (max x.width y.width)).map fun b => .gate .beq (x.at b) (y.at b))

theorem sameF_eval {x y : Bits} {e : Edge} {vx vy : Nat} (hx : x.Means n e vx)
    (hy : y.Means n e vy) : Formula.eval n e (sameF x y) = true ↔ vx = vy := by
  rw [sameF, conjF_eval]
  constructor
  · intro h
    apply Nat.eq_of_testBit_eq
    intro b
    by_cases hb : b < max x.width y.width
    · have := h _ (List.mem_map.mpr ⟨b, List.mem_range.mpr hb, rfl⟩)
      have ax := Bits.at_eval hx b
      have ay := Bits.at_eval hy b
      simp only [Formula.eval] at ax ay
      simp only [Formula.eval, BoolExpr.eval, Gate.eval, beq_iff_eq] at this
      rwa [ax, ay] at this
    · have lx : vx < 2 ^ b := Nat.lt_of_lt_of_le hx.1 (Nat.pow_le_pow_right (by decide) (by omega))
      have ly : vy < 2 ^ b := Nat.lt_of_lt_of_le hy.1 (Nat.pow_le_pow_right (by decide) (by omega))
      rw [Nat.testBit_lt_two_pow lx, Nat.testBit_lt_two_pow ly]
  · rintro rfl f hf
    obtain ⟨b, _, rfl⟩ := List.mem_map.mp hf
    have ax := Bits.at_eval hx b
    have ay := Bits.at_eval hy b
    simp only [Formula.eval] at ax ay
    simp [Formula.eval, BoolExpr.eval, Gate.eval, ax, ay]

/-- No bit set below `top` among the bits from `low`. -/
def clearF (x : Bits) (low top : Nat) : Formula :=
  conjF (((List.range top).filter (low ≤ ·)).map fun b => .not (x.at b))

theorem clearF_eval {x : Bits} {e : Edge} {v : Nat} (hx : x.Means n e v) {low top : Nat}
    (h : ∀ b, low ≤ b → b < top → v.testBit b = false) :
    Formula.eval n e (clearF x low top) = true := by
  rw [clearF, conjF_eval]
  intro f hf
  obtain ⟨b, hb, rfl⟩ := List.mem_map.mp hf
  simp only [List.mem_filter, List.mem_range, decide_eq_true_eq] at hb
  have := Bits.at_eval hx b
  simp only [Formula.eval] at this
  simp [Formula.eval, BoolExpr.eval, this, h b hb.2 hb.1]

/-! ## Named signals -/

/-- The netlist value at port `name`, 0 when unknown. -/
def vi (n : Netlist) (name : String) : Nat := (signalValue n name).getD 0

def portBits (n : Netlist) (name : String) : Bits :=
  let i := vi n name
  ⟨n.width i, fun b => .literal (.bit (.now i) b)⟩

/-- The port names resolve to values of the netlist. -/
def namesOk (n : Netlist) (names : List String) : Bool :=
  names.all fun name => (signalValue n name).isSome && vi n name < n.values.size

/-- The value at port `name` on edge `t`. -/
def Run.sig (r : Run n) (name : String) (t : Nat) : Nat := signal n (r.inp t) (r.cur t) name

theorem portBits_means (hwf : n.wf = true) {name : String} {names : List String}
    (ok : namesOk n names = true) (mem : name ∈ names) (r : Run n) (g : Nat → Nat → Bool)
    (t : Nat) : (portBits n name).Means n (r.edge g t) (r.sig name t) := by
  have h := List.all_eq_true.mp ok name mem
  simp only [Bool.and_eq_true, decide_eq_true_eq, Option.isSome_iff_exists] at h
  obtain ⟨⟨i, hi⟩, hlt⟩ := h
  have hv : vi n name = i := by simp [vi, hi]
  rw [hv] at hlt
  refine ⟨?_, fun b _ => ?_⟩
  · simp only [portBits, hv, Run.sig, signal, hi]
    exact eval_lt hwf _ _ hlt
  · simp [portBits, hv, Formula.eval, Atom.eval, Sig.value, Run.sig, signal, hi, Run.edge]


/-! ## Ports of the pair -/

/-- A channel at one side: `true` is the source port, `false` the target port. -/
abbrev Side := Bool

def AxiNames.pre (a : AxiNames) (side : Side) : String := if side then a.src else a.tgt

/-- Port `pre ++ ch ++ f`. -/
def AxiNames.port (a : AxiNames) (side : Side) (ch f : String) : String := a.pre side ++ ch ++ f

def rstF (n : Netlist) (a : AxiNames) : Formula := hiF (vi n a.rst)
def hiN (n : Netlist) (name : String) : Formula := hiF (vi n name)
def fireN (n : Netlist) (a : AxiNames) (side : Side) (ch : String) : Formula :=
  andF (hiN n (a.port side ch "valid")) (hiN n (a.port side ch "ready"))
def stallN (n : Netlist) (a : AxiNames) (side : Side) (ch : String) : Formula :=
  andF (hiN n (a.port side ch "valid")) (.not (hiN n (a.port side ch "ready")))

/-- The reset value, for the chain shapes. -/
def resetProbe (n : Netlist) (a : AxiNames) : AxiProbe := ⟨vi n a.rst⟩

/-- Source channels whose waits the circuit causes. -/
def specWaits : List String := ["ar", "aw", "w"]


/-! ## Values as formulas -/

def isN (n : Netlist) (name : String) (k : Nat) : Formula := .literal (.is (.now (vi n name)) k)
def impF (f h : Formula) : Formula := orF (.not f) h

/-- `c ||| ((c &&& 4) <<< 1)`: a read allocate also marks other allocate. -/
def readCache (c : Nat) : Nat := c ||| ((c &&& 4) <<< 1)
/-- `c ||| ((c &&& 8) >>> 1)`: a write allocate also marks other allocate. -/
def writeCache (c : Nat) : Nat := c ||| ((c &&& 8) >>> 1)

def readCacheBits (c : Bits) : Bits :=
  ⟨4, fun b => if b = 3 then orF (c.at 3) (c.at 2) else c.at b⟩
def writeCacheBits (c : Bits) : Bits :=
  ⟨4, fun b => if b = 2 then orF (c.at 2) (c.at 3) else c.at b⟩

/-- Value 0, as a formula. -/
def zeroF (x : Bits) : Formula := clearF x 0 x.width

/-- `data` when `resp` is 0, else 0. -/
def okayBits (data resp : Bits) : Bits := ⟨data.width, fun b => andF (data.at b) (zeroF resp)⟩

/-- The byte lanes that `strobe` enables carry equal bits. -/
def lanesF (x y strobe : Bits) : Formula :=
  conjF ((List.range strobe.width).map fun i =>
    impF (strobe.at i) (conjF ((List.range 8).map fun j =>
      .gate .beq (x.at (8 * i + j)) (y.at (8 * i + j)))))


/-! ## Formulas against the readable signals -/

section Links

variable {r : Run n} {names : List String}

theorem resolved {name : String} (ok : namesOk n names = true) (mem : name ∈ names) :
    signalValue n name = some (vi n name) := by
  have h := List.all_eq_true.mp ok name mem
  simp only [Bool.and_eq_true, decide_eq_true_eq, Option.isSome_iff_exists] at h
  obtain ⟨⟨i, hi⟩, _⟩ := h
  simp [vi, hi]

theorem hiN_eval {name : String} (ok : namesOk n names = true) (mem : name ∈ names)
    (g : Nat → Nat → Bool) (t : Nat) :
    Formula.eval n (r.edge g t) (hiN n name) = r.hi name t :=
  hiF_eval r (resolved ok mem) g t

theorem isN_eval {name : String} (ok : namesOk n names = true) (mem : name ∈ names)
    (g : Nat → Nat → Bool) (t k : Nat) :
    Formula.eval n (r.edge g t) (isN n name k) = (r.sig name t == k) := by
  simp [isN, Formula.eval, Atom.eval, Sig.value, Run.edge, Run.sig, signal, resolved ok mem]

theorem notF_eval' (e : Edge) (f : Formula) : Formula.eval n e (.not f) = !Formula.eval n e f :=
  notF_eval e f

theorem impF_eval (e : Edge) (f h : Formula) :
    Formula.eval n e (impF f h) = (!Formula.eval n e f || Formula.eval n e h) := by
  simp [impF, orF_eval, notF_eval]

theorem zeroF_eval {x : Bits} {e : Edge} {v : Nat} (hx : x.Means n e v) :
    Formula.eval n e (zeroF x) = (v == 0) := by
  rw [Bool.eq_iff_iff, zeroF, clearF, conjF_eval]
  constructor
  · intro h
    simp only [beq_iff_eq]
    apply Nat.eq_of_testBit_eq
    intro b
    by_cases hb : b < x.width
    · have := h _ (List.mem_map.mpr ⟨b, by simp [hb], rfl⟩)
      have e' := Bits.at_eval hx b
      simp only [Formula.eval] at this e'
      simp only [BoolExpr.eval, e'] at this
      simpa using this
    · have : v < 2 ^ b := Nat.lt_of_lt_of_le hx.1 (Nat.pow_le_pow_right (by decide) (by omega))
      simp [Nat.testBit_lt_two_pow this]
  · intro h f hf
    simp only [beq_iff_eq] at h
    subst h
    obtain ⟨b, _, rfl⟩ := List.mem_map.mp hf
    have e' := Bits.at_eval hx b
    simp only [Formula.eval] at e'
    simp [Formula.eval, BoolExpr.eval, e']

theorem okayBits_means {d c : Bits} {e : Edge} {vd vc : Nat} (hd : d.Means n e vd)
    (hc : c.Means n e vc) : (okayBits d c).Means n e (if vc = 0 then vd else 0) := by
  refine ⟨?_, fun b hb => ?_⟩
  · split
    · exact hd.1
    · exact Nat.two_pow_pos _
  · have e1 := Bits.at_eval hd b
    have e2 := zeroF_eval hc
    show Formula.eval n e (andF (d.at b) (zeroF c)) = _
    rw [andF_eval, e1, e2]
    by_cases h : vc = 0 <;> simp [h]

theorem readCache_small : ∀ c, c < 16 → ∀ b, b < 4 →
    (readCache c).testBit b = if b = 3 then c.testBit 3 || c.testBit 2 else c.testBit b := by decide

theorem readCache_lt : ∀ c, c < 16 → readCache c < 16 := by decide

theorem readCache_bit {c : Nat} (hc : c < 16) (b : Nat) :
    (readCache c).testBit b = if b = 3 then c.testBit 3 || c.testBit 2 else c.testBit b := by
  by_cases hb : b < 4
  · exact readCache_small c hc b hb
  · have big : 16 ≤ 2 ^ b :=
      calc 16 = 2 ^ 4 := rfl
        _ ≤ 2 ^ b := Nat.pow_le_pow_right (by decide) (by omega)
    rw [Nat.testBit_lt_two_pow (Nat.lt_of_lt_of_le (readCache_lt c hc) big), if_neg (by omega),
      Nat.testBit_lt_two_pow (Nat.lt_of_lt_of_le hc big)]

theorem writeCache_small : ∀ c, c < 16 → ∀ b, b < 4 →
    (writeCache c).testBit b = if b = 2 then c.testBit 2 || c.testBit 3 else c.testBit b := by
  decide

theorem writeCache_lt : ∀ c, c < 16 → writeCache c < 16 := by decide

theorem writeCache_bit {c : Nat} (hc : c < 16) (b : Nat) :
    (writeCache c).testBit b = if b = 2 then c.testBit 2 || c.testBit 3 else c.testBit b := by
  by_cases hb : b < 4
  · exact writeCache_small c hc b hb
  · have big : 16 ≤ 2 ^ b :=
      calc 16 = 2 ^ 4 := rfl
        _ ≤ 2 ^ b := Nat.pow_le_pow_right (by decide) (by omega)
    rw [Nat.testBit_lt_two_pow (Nat.lt_of_lt_of_le (writeCache_lt c hc) big), if_neg (by omega),
      Nat.testBit_lt_two_pow (Nat.lt_of_lt_of_le hc big)]

theorem cacheBits_means {c : Bits} {e : Edge} {v : Nat} (hc : c.Means n e v) (w4 : c.width = 4)
    (read : Bool) :
    ((if read then readCacheBits else writeCacheBits) c).Means n e
      ((if read then readCache else writeCache) v) := by
  have lt : v < 16 := by have := hc.1; rw [w4] at this; exact this
  have at3 := Bits.at_eval hc 3
  have at2 := Bits.at_eval hc 2
  cases read
  · refine ⟨writeCache_lt v lt, fun b _ => ?_⟩
    have ab := Bits.at_eval hc b
    simp only [Bool.false_eq_true, if_false, writeCacheBits, writeCache_bit lt]
    split
    · show Formula.eval n e (orF (c.at 2) (c.at 3)) = _
      rw [orF_eval, at2, at3]
    · exact ab
  · refine ⟨readCache_lt v lt, fun b _ => ?_⟩
    have ab := Bits.at_eval hc b
    simp only [if_true, readCacheBits, readCache_bit lt]
    split
    · show Formula.eval n e (orF (c.at 3) (c.at 2)) = _
      rw [orF_eval, at3, at2]
    · exact ab

/-- The byte lanes that `strobe` enables carry equal bits. -/
def LanesAgree (x y strobe : Nat) : Prop :=
  ∀ i, strobe.testBit i = true → ∀ j, j < 8 → x.testBit (8 * i + j) = y.testBit (8 * i + j)

theorem lanesF_eval {x y st : Bits} {e : Edge} {vx vy vs : Nat} (hx : x.Means n e vx)
    (hy : y.Means n e vy) (hs : st.Means n e vs)
    (h : Formula.eval n e (lanesF x y st) = true) : LanesAgree vx vy vs := by
  intro i hi j hj
  have hiw : i < st.width := by
    rcases Nat.lt_or_ge i st.width with lt | ge
    · exact lt
    · have : vs < 2 ^ i := Nat.lt_of_lt_of_le hs.1 (Nat.pow_le_pow_right (by decide) ge)
      rw [Nat.testBit_lt_two_pow this] at hi
      exact absurd hi (by decide)
  rw [lanesF, conjF_eval] at h
  have hl := h _ (List.mem_map.mpr ⟨i, List.mem_range.mpr hiw, rfl⟩)
  have es := Bits.at_eval hs i
  simp only [Formula.eval] at es
  rw [impF_eval] at hl
  simp only [Formula.eval, es, hi, Bool.not_true, Bool.false_or] at hl
  have hl' : Formula.eval n e (conjF ((List.range 8).map fun j =>
      .gate .beq (x.at (8 * i + j)) (y.at (8 * i + j)))) = true := hl
  rw [conjF_eval] at hl'
  have hj' := hl' _ (List.mem_map.mpr ⟨j, List.mem_range.mpr hj, rfl⟩)
  have ex := Bits.at_eval hx (8 * i + j)
  have ey := Bits.at_eval hy (8 * i + j)
  simp only [Formula.eval] at ex ey
  simp only [Formula.eval, BoolExpr.eval, Gate.eval, beq_iff_eq] at hj'
  rwa [ex, ey] at hj'

theorem iteF_eval (e : Edge) (c x y : Formula) :
    Formula.eval n e (.ite c x y) =
      bif Formula.eval n e c then Formula.eval n e x else Formula.eval n e y := by
  simp [Formula.eval, BoolExpr.eval]

end Links


/-! ## Names the specification reads -/

/-- Every port of the specification, by side and channel. -/
def specPorts : List (Side × String × List String) :=
  [(true, "ar", ["valid", "ready", "addr", "len", "size", "burst", "cache", "prot", "id"]),
   (true, "aw", ["valid", "ready", "addr", "len", "size", "burst", "cache", "prot", "id"]),
   (true, "w", ["valid", "ready", "data", "strb", "last"]),
   (true, "r", ["valid", "ready", "data", "resp", "id", "last"]),
   (true, "b", ["valid", "ready", "resp", "id"]),
   (false, "ar", ["valid", "ready", "addr", "len", "size", "burst", "cache", "prot", "id", "lock"]),
   (false, "aw", ["valid", "ready", "addr", "len", "size", "burst", "cache", "prot", "id", "lock"]),
   (false, "w", ["valid", "ready", "data", "strb", "last"]),
   (false, "r", ["valid", "ready", "data", "resp", "id", "last"]),
   (false, "b", ["valid", "ready", "resp", "id"])]

def inPorts (side : Side) (ch f : String) : Bool :=
  specPorts.any fun (s, c, fs) => s == side && c == ch && fs.contains f

def specNames (a : AxiNames) : List String :=
  a.rst :: specPorts.flatMap fun (side, ch, fs) => fs.map (a.port side ch ·)

theorem port_mem {a : AxiNames} {side : Side} {ch f : String} (h : inPorts side ch f = true) :
    a.port side ch f ∈ specNames a := by
  simp only [inPorts, List.any_eq_true, Bool.and_eq_true, beq_iff_eq, List.contains_iff_mem]
    at h
  obtain ⟨⟨s, c, fs⟩, mem, ⟨rfl, rfl⟩, hf⟩ := h
  exact List.mem_cons_of_mem _ (List.mem_flatMap.mpr ⟨_, mem, List.mem_map.mpr ⟨f, hf, rfl⟩⟩)


/-! ## Handshakes as formulas -/

section Handshakes

variable (r : Run n) {a : AxiNames}

theorem fireN_eval (ok : namesOk n (specNames a) = true) {side : Side} {ch : String}
    (hv : inPorts side ch "valid" = true) (hr : inPorts side ch "ready" = true)
    (g : Nat → Nat → Bool) (t : Nat) :
    Formula.eval n (r.edge g t) (fireN n a side ch) = r.fire (a.pre side) ch t := by
  simp only [fireN, andF_eval, hiN_eval ok (port_mem hv), hiN_eval ok (port_mem hr)]
  rfl

theorem stallN_eval (ok : namesOk n (specNames a) = true) {side : Side} {ch : String}
    (hv : inPorts side ch "valid" = true) (hr : inPorts side ch "ready" = true)
    (g : Nat → Nat → Bool) (t : Nat) :
    Formula.eval n (r.edge g t) (stallN n a side ch) = r.stalled (a.pre side) ch t := by
  simp only [stallN, andF_eval, notF_eval, hiN_eval ok (port_mem hv), hiN_eval ok (port_mem hr)]
  rfl

theorem rst_mem {a : AxiNames} : a.rst ∈ specNames a := List.mem_cons_self

end Handshakes


/-! ## Value facts -/

/-- Both source cache ports are four bits wide. -/
def cachesOk (n : Netlist) (a : AxiNames) : Bool :=
  n.width (vi n (a.port true "ar" "cache")) == 4 && n.width (vi n (a.port true "aw" "cache")) == 4

/-- Every ghost bit below `count` is clear, as before the first edge. -/
def ghostsClear (count : Nat) : Formula := conjF ((List.range count).map fun g => .not (ghostF g))

theorem clear_low {x s : Nat} (h : x % 2 ^ s = 0) : ∀ b, b < s → x.testBit b = false := by
  intro b hb
  have := Nat.testBit_mod_two_pow x s b
  rw [h, Nat.zero_testBit] at this
  simpa [hb] using this.symm

end NetlistCheck.Symbolic
