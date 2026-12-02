import NetlistCheck.Sound
import NetlistCheck.ReadRefinement
import Std.Tactic.BVDecide

/-!
# A clock edge of a netlist as a bit-vector formula

Each netlist value before the edge and each register after it is one
bit-vector variable. `valueEq` ties a combinational value to its operands by
its `BitVec` operation, and `nextEq` ties a register after the edge to its next
or reset value as `rising` defines it. `rising` updates every register on one
common rising edge: it does not model several clocks or clock gates, so a
formula that reads a register after the edge (`Sig.next`) describes a netlist
with one ungated clock. Observer bits (ghosts) run beside the circuit with
their own update formulas.

`valueEq_holds`, `nextEq_holds` and `ghostEq_holds` show that the variables of
`assignment` meet these ties on every clock edge of the netlist
(`NetlistCheck/Fragment.lean` uses them).
-/

namespace NetlistCheck.Symbolic

open Std.Tactic.BVDecide
open NetlistCheck.ReadRefinement (rising)

/-- A signal of one clock edge: value `i` before the edge, or register value
    `i` after it. -/
inductive Sig where
  | now (i : Nat)
  | next (i : Nat)
  deriving DecidableEq, Repr, Inhabited

/-- Atoms of edge formulas. -/
inductive Atom where
  | bit (s : Sig) (b : Nat)
  | is (s : Sig) (k : Nat)
  | same (s t : Sig)
  | ghost (g : Nat)
  | ghostNext (g : Nat)
  deriving DecidableEq, Repr, Inhabited

abbrev Formula := BoolExpr Atom

/-- One clock edge: input port values, leaf values before the edge, and the
    observer bits before and after it. -/
structure Edge where
  inp : Nat → Nat
  cur : Nat → Nat
  ghost : Nat → Bool
  ghost' : Nat → Bool

def Sig.value (n : Netlist) (e : Edge) : Sig → Nat
  | .now i => n.eval e.inp e.cur i
  | .next i => rising n e.inp e.cur i

def Sig.width (n : Netlist) : Sig → Nat
  | .now i | .next i => n.width i

def Atom.eval (n : Netlist) (e : Edge) : Atom → Bool
  | .bit s b => (s.value n e).testBit b
  | .is s k => s.value n e == k
  | .same s t => s.value n e == t.value n e
  | .ghost g => e.ghost g
  | .ghostNext g => e.ghost' g

def Formula.eval (n : Netlist) (e : Edge) (f : Formula) : Bool :=
  BoolExpr.eval (Atom.eval n e) f

/-! ## Which formulas the compilation covers -/

def Sig.ok (n : Netlist) : Sig → Bool
  | .now i => i < n.values.size
  | .next i => n.isStateAt i

/-- `ghosts` bounds the observer bits. -/
def Atom.ok (n : Netlist) (ghosts : Nat) : Atom → Bool
  | .bit s _ | .is s _ => s.ok n
  | .same s t => s.ok n && t.ok n && s.width n == t.width n
  | .ghost g | .ghostNext g => g < ghosts

def Formula.ok (n : Netlist) (ghosts : Nat) : Formula → Bool
  | .literal a => a.ok n ghosts
  | .const _ => true
  | .not f => Formula.ok n ghosts f
  | .gate _ f g => Formula.ok n ghosts f && Formula.ok n ghosts g
  | .ite c f g => Formula.ok n ghosts c && Formula.ok n ghosts f && Formula.ok n ghosts g

/-! ## Compilation -/

def Sig.var : Sig → Nat
  | .now i => 4 * i
  | .next i => 4 * i + 1

def ghostVar (g : Nat) : Nat := 4 * g + 2
def ghostNextVar (g : Nat) : Nat := 4 * g + 3

/-- Value `i` before the edge, read at width `w`. -/
def nowAt (w i : Nat) : BVExpr w := .var (4 * i)

def Atom.compile (n : Netlist) : Atom → BVLogicalExpr
  | .bit s b => .literal (.getLsbD (.var s.var : BVExpr (s.width n)) b)
  | .is s k =>
    if k < 2 ^ s.width n then
      .literal (.bin (.var s.var : BVExpr (s.width n)) .eq (.const (BitVec.ofNat _ k)))
    else .const false
  | .same s t => .literal (.bin (.var s.var : BVExpr (t.width n)) .eq (.var t.var))
  | .ghost g => .literal (.getLsbD (.var (ghostVar g) : BVExpr 1) 0)
  | .ghostNext g => .literal (.getLsbD (.var (ghostNextVar g) : BVExpr 1) 0)

def Formula.compile (n : Netlist) : Formula → BVLogicalExpr
  | .literal a => a.compile n
  | .const b => .const b
  | .not f => .not (Formula.compile n f)
  | .gate g f h => .gate g (Formula.compile n f) (Formula.compile n h)
  | .ite c f h => .ite (Formula.compile n c) (Formula.compile n f) (Formula.compile n h)

/-- Value `i` with operation `v` as a function of its operands. Each
    constraint reads value `i` at the width of the operation's result. -/
def valueEq (n : Netlist) (i : Nat) (v : Value) : BVLogicalExpr :=
  let w := v.width
  let eq (u : Nat) (e : BVExpr u) : BVLogicalExpr := .literal (.bin (nowAt u i) .eq e)
  let flag (p : BVPred) : BVLogicalExpr :=
    .gate .beq (.literal (.getLsbD (nowAt 1 i) 0)) (.literal p)
  match v.op with
  | .input _ | .state _ | .gate .. => .const true
  | .const l => eq w (.const (BitVec.ofNat w l))
  | .zext a => eq w (.extract 0 w (nowAt (n.width a) a))
  | .ult a b => flag (.bin (nowAt (n.width a) a) .ult (nowAt (n.width a) b))
  | .eq a b => flag (.bin (nowAt (n.width a) a) .eq (nowAt (n.width a) b))
  | .not a => eq w (.un .not (nowAt w a))
  | .and a b => eq w (.bin (nowAt w a) .and (nowAt w b))
  | .or a b => eq w (.bin (nowAt w a) .or (nowAt w b))
  | .xor a b => eq w (.bin (nowAt w a) .xor (nowAt w b))
  | .keep a => eq w (nowAt w a)
  | .sub a b => eq w (.bin (nowAt w a) .add (.bin (.un .not (nowAt w b)) .add (.const 1)))
  | .select c a b =>
    .ite (.literal (.getLsbD (nowAt 1 c) 0)) (eq w (nowAt w a)) (eq w (nowAt w b))
  | .slice a o => eq w (.extract (n.lit o) w (nowAt (n.width a) a))
  | .concat a b => eq _ (.append (nowAt (n.width a) a) (nowAt (n.width b) b) rfl)

/-- A register after the edge: its next value, or its reset value while the
    low-active reset is 0. -/
def nextEq (n : Netlist) (s : State) : BVLogicalExpr :=
  let w := n.width s.output
  let after : BVExpr w := .var (4 * s.output + 1)
  let load : BVLogicalExpr := .literal (.bin after .eq (nowAt w s.next))
  match s.reset with
  | none => load
  | some (r, init) =>
    .ite (.literal (.getLsbD (nowAt 1 r) 0)) load
      (.literal (.bin after .eq (.const (BitVec.ofNat w init))))

def ghostEq (n : Netlist) (g : Nat) (f : Formula) : BVLogicalExpr :=
  .gate .beq ((Atom.ghostNext g).compile n) (Formula.compile n f)

def conj (l : List BVLogicalExpr) : BVLogicalExpr :=
  l.foldr (fun a b => .gate .and a b) (.const true)

/-- Observer bits and their update formulas over the edge before it. -/
abbrev Observer := List (Nat × Formula)

/-! ## An assignment from a clock edge -/

/-- A balanced lookup tree for `f` on `[lo, lo + len)`. -/
def tree {α : Type} (f : Nat → α) (lo : Nat) : Nat → Lean.RArray α
  | 0 | 1 => .leaf (f lo)
  | len + 2 =>
    let h := (len + 2) / 2
    .branch (lo + h) (tree f lo h) (tree f (lo + h) (len + 2 - h))
termination_by len => len
decreasing_by all_goals omega

theorem tree_get {α : Type} (f : Nat → α) (len : Nat) :
    ∀ lo k, lo ≤ k → k < lo + len → (tree f lo len).get k = f k := by
  induction len using Nat.strongRecOn with
  | ind len ih =>
  intro lo k hlo hk
  match len, ih with
  | 0, _ => omega
  | 1, _ =>
    have : k = lo := by omega
    subst this
    simp [tree, Lean.RArray.get]
  | len + 2, ih =>
    rw [tree]
    simp only [Lean.RArray.get]
    by_cases hc : lo + (len + 2) / 2 ≤ k
    · have : Nat.ble (lo + (len + 2) / 2) k = true := Nat.ble_eq.mpr hc
      simp only [this]
      exact ih _ (by omega) _ _ hc (by omega)
    · have : Nat.ble (lo + (len + 2) / 2) k = false := by
        cases h : Nat.ble (lo + (len + 2) / 2) k
        · rfl
        · exact absurd (Nat.ble_eq.mp h) hc
      simp only [this]
      exact ih _ (by omega) _ _ hlo (by omega)

def packed (n : Netlist) (e : Edge) (k : Nat) : BVExpr.PackedBitVec :=
  match k % 4 with
  | 0 => ⟨BitVec.ofNat (n.width (k / 4)) (n.eval e.inp e.cur (k / 4))⟩
  | 1 => ⟨BitVec.ofNat (n.width (k / 4)) (rising n e.inp e.cur (k / 4))⟩
  | 2 => ⟨BitVec.ofBool (e.ghost (k / 4))⟩
  | _ => ⟨BitVec.ofBool (e.ghost' (k / 4))⟩

def assignment (n : Netlist) (ghosts : Nat) (e : Edge) : BVExpr.Assignment :=
  tree (packed n e) 0 (4 * (n.values.size + ghosts))


/-! ## The assignment satisfies the system -/

section Proofs

variable {n : Netlist} {G : Nat} {e : Edge}

theorem truncate_ofNat {v w x : Nat} (hx : x < 2 ^ v) :
    BitVec.truncate w (BitVec.ofNat v x) = BitVec.ofNat w x := by
  apply BitVec.eq_of_toNat_eq
  simp [BitVec.truncate_eq_setWidth, Nat.mod_eq_of_lt hx]

theorem assignment_get {k : Nat} (hk : k < 4 * (n.values.size + G)) :
    (assignment n G e).get k = packed n e k :=
  tree_get _ _ 0 k (Nat.zero_le _) (by simpa using hk)

theorem packed_now (i : Nat) :
    packed n e (4 * i) = ⟨BitVec.ofNat (n.width i) (n.eval e.inp e.cur i)⟩ := by
  have h4 : 4 * i / 4 = i := by omega
  unfold packed
  split
  all_goals first
    | omega
    | (exfalso; rename_i a b c
       first | exact a (by omega) | exact b (by omega) | exact c (by omega))
    | (generalize 4 * i / 4 = j at h4 ⊢; subst h4; rfl)

theorem packed_after (i : Nat) :
    packed n e (4 * i + 1) = ⟨BitVec.ofNat (n.width i) (rising n e.inp e.cur i)⟩ := by
  have h4 : (4 * i + 1) / 4 = i := by omega
  unfold packed
  split
  all_goals first
    | omega
    | (exfalso; rename_i a b c
       first | exact a (by omega) | exact b (by omega) | exact c (by omega))
    | (generalize (4 * i + 1) / 4 = j at h4 ⊢; subst h4; rfl)

theorem packed_ghost (g : Nat) : packed n e (ghostVar g) = ⟨BitVec.ofBool (e.ghost g)⟩ := by
  have h4 : (4 * g + 2) / 4 = g := by omega
  unfold packed ghostVar
  split
  all_goals first
    | omega
    | (exfalso; rename_i a b c
       first | exact a (by omega) | exact b (by omega) | exact c (by omega))
    | (generalize (4 * g + 2) / 4 = j at h4 ⊢; subst h4; rfl)

theorem packed_ghostNext (g : Nat) :
    packed n e (ghostNextVar g) = ⟨BitVec.ofBool (e.ghost' g)⟩ := by
  have h4 : (4 * g + 3) / 4 = g := by omega
  unfold packed ghostNextVar
  split
  all_goals first
    | omega
    | (exfalso; rename_i a b c
       first | exact a (by omega) | exact b (by omega) | exact c (by omega))
    | (generalize (4 * g + 3) / 4 = j at h4 ⊢; subst h4; rfl)

theorem eval_now (hwf : n.wf = true) {i w : Nat} (hi : i < n.values.size) :
    BVExpr.eval (assignment n G e) (.var (4 * i) : BVExpr w) =
      BitVec.ofNat w (n.eval e.inp e.cur i) := by
  rw [BVExpr.eval_var, assignment_get (by omega), packed_now]
  exact truncate_ofNat (eval_lt hwf _ _ hi)

theorem stateOk_wf (hwf : n.wf = true) {k : Nat} {s : State} (hs : n.states[k]? = some s) :
    n.stateOk k s = true := by
  simp only [Netlist.wf, Bool.and_eq_true] at hwf
  obtain ⟨⟨⟨⟨_, _⟩, hstates⟩, _⟩, _⟩ := hwf
  obtain ⟨hk, _⟩ := Array.getElem?_eq_some_iff.mp hs
  have := List.all_eq_true.mp hstates k (List.mem_range.mpr hk)
  simpa [hs] using this

/-- The register row of a state value. -/
theorem state_row (hwf : n.wf = true) {i : Nat} (hs : n.isStateAt i = true) :
    ∃ k s, n.op? i = some (.state k) ∧ n.states[k]? = some s ∧ s.output = i ∧
      n.stateOk k s = true := by
  unfold Netlist.isStateAt at hs
  split at hs
  · rename_i k hk
    obtain ⟨v, hv, hop⟩ : ∃ v, n.values[i]? = some v ∧ v.op = .state k := by
      unfold Netlist.op? at hk
      cases hv : n.values[i]? with
      | none => simp [hv] at hk
      | some v => exact ⟨v, rfl, by simpa [hv] using hk⟩
    have hok := valueOk_wf hwf hv
    rcases v with ⟨w, op⟩
    simp only at hop
    subst hop
    simp only [Netlist.valueOk, Bool.and_eq_true] at hok
    have hrow := hok.2
    split at hrow
    · rename_i s hs'
      exact ⟨k, s, hk, hs', by simpa using hrow, stateOk_wf hwf hs'⟩
    · simp at hrow
  · simp at hs

theorem isStateAt_lt {i : Nat} (hs : n.isStateAt i = true) : i < n.values.size := by
  unfold Netlist.isStateAt Netlist.op? at hs
  cases hv : n.values[i]? with
  | none => simp [hv] at hs
  | some _ => exact (Array.getElem?_eq_some_iff.mp hv).1

/-- The value a register takes at the edge, as `rising` reads it. -/
theorem rising_row {inp cur : Nat → Nat} {k : Nat} {s : State}
    (hk : n.op? s.output = some (.state k)) (hs : n.states[k]? = some s) :
    rising n inp cur s.output =
      match s.reset with
      | some (r, init) => if n.eval inp cur r = 0 then init else n.eval inp cur s.next
      | none => n.eval inp cur s.next := by
  simp only [rising, hk, hs]
  cases s.reset with
  | none => rfl
  | some p => simp [beq_iff_eq]

theorem rising_lt (hwf : n.wf = true) {inp cur : Nat → Nat} {i : Nat} (hs : n.isStateAt i = true) :
    rising n inp cur i < 2 ^ n.width i := by
  obtain ⟨k, s, hk, hrow, hout, hok⟩ := state_row hwf hs
  subst hout
  rw [rising_row hk hrow]
  simp only [Netlist.stateOk, Bool.and_eq_true, decide_eq_true_eq, beq_iff_eq] at hok
  obtain ⟨⟨⟨⟨⟨⟨_, _⟩, hnext⟩, hw⟩, _⟩, _⟩, hreset⟩ := hok
  have hlt : n.eval inp cur s.next < 2 ^ n.width s.output := hw ▸ eval_lt hwf _ _ hnext
  split
  · rename_i r init hr
    simp only [hr, Bool.and_eq_true, decide_eq_true_eq, beq_iff_eq] at hreset
    split
    · exact hreset.2
    · exact hlt
  · exact hlt

theorem eval_after (hwf : n.wf = true) {i w : Nat} (hs : n.isStateAt i = true) :
    BVExpr.eval (assignment n G e) (.var (4 * i + 1) : BVExpr w) =
      BitVec.ofNat w (rising n e.inp e.cur i) := by
  have hi := isStateAt_lt hs
  rw [BVExpr.eval_var, assignment_get (by omega), packed_after]
  exact truncate_ofNat (rising_lt hwf hs)

theorem eval_ghost {g : Nat} (hg : g < G) :
    BVExpr.eval (assignment n G e) (.var (ghostVar g) : BVExpr 1) = BitVec.ofBool (e.ghost g) := by
  rw [BVExpr.eval_var, assignment_get (by simp only [ghostVar]; omega), packed_ghost]
  simp

theorem eval_ghostNext {g : Nat} (hg : g < G) :
    BVExpr.eval (assignment n G e) (.var (ghostNextVar g) : BVExpr 1) =
      BitVec.ofBool (e.ghost' g) := by
  rw [BVExpr.eval_var, assignment_get (by simp only [ghostNextVar]; omega), packed_ghostNext]
  simp

theorem Sig.eval_var (hwf : n.wf = true) {s : Sig} (ok : s.ok n = true) {w : Nat} :
    BVExpr.eval (assignment n G e) (.var s.var : BVExpr w) = BitVec.ofNat w (s.value n e) := by
  cases s with
  | now i => exact eval_now hwf (by simpa [Sig.ok] using ok)
  | next i => exact eval_after hwf (by simpa [Sig.ok] using ok)

theorem Sig.value_lt (hwf : n.wf = true) {s : Sig} (ok : s.ok n = true) :
    s.value n e < 2 ^ s.width n := by
  cases s with
  | now i => exact eval_lt hwf _ _ (by simpa [Sig.ok] using ok)
  | next i => exact rising_lt hwf (by simpa [Sig.ok] using ok)

theorem ofNat_beq {w x y : Nat} (hx : x < 2 ^ w) (hy : y < 2 ^ w) :
    (BitVec.ofNat w x == BitVec.ofNat w y) = (x == y) := by
  have := eq_bv hx hy
  by_cases h : x = y
  · subst h
    simp
  · have hne : BitVec.ofNat w x ≠ BitVec.ofNat w y := fun heq => h (this.mp heq)
    rw [beq_eq_false_iff_ne.mpr hne, beq_eq_false_iff_ne.mpr h]

theorem Atom.compile_eval (hwf : n.wf = true) {a : Atom} (ok : a.ok n G = true) :
    (a.compile n).eval (assignment n G e) = a.eval n e := by
  cases a with
  | bit s b =>
    simp only [Atom.ok] at ok
    simp only [Atom.compile, BVLogicalExpr.eval_literal, BVPred.eval_getLsbD, Sig.eval_var hwf ok,
      BitVec.getLsbD_ofNat, Atom.eval]
    by_cases hb : b < s.width n
    · simp [hb]
    · have hlt : s.value n e < 2 ^ b :=
        Nat.lt_of_lt_of_le (Sig.value_lt hwf ok) (Nat.pow_le_pow_right (by decide) (by omega))
      simp [hb, Nat.testBit_lt_two_pow hlt]
  | is s k =>
    simp only [Atom.ok] at ok
    simp only [Atom.compile, Atom.eval]
    split
    · rename_i hk
      simp only [BVLogicalExpr.eval_literal, BVPred.eval_bin, BVBinPred.eval_eq, BVExpr.eval_const,
        Sig.eval_var hwf ok]
      exact ofNat_beq (Sig.value_lt hwf ok) hk
    · rename_i hk
      have : s.value n e ≠ k := fun h => hk (h ▸ Sig.value_lt hwf ok)
      simp [BVLogicalExpr.eval_const, this]
  | same s t =>
    simp only [Atom.ok, Bool.and_eq_true, beq_iff_eq] at ok
    obtain ⟨⟨oks, okt⟩, hw⟩ := ok
    simp only [Atom.compile, Atom.eval, BVLogicalExpr.eval_literal, BVPred.eval_bin,
      BVBinPred.eval_eq, Sig.eval_var hwf oks, Sig.eval_var hwf okt]
    exact ofNat_beq (hw ▸ Sig.value_lt hwf oks) (Sig.value_lt hwf okt)
  | ghost g =>
    simp only [Atom.ok, decide_eq_true_eq] at ok
    simp [Atom.compile, Atom.eval, eval_ghost ok]
  | ghostNext g =>
    simp only [Atom.ok, decide_eq_true_eq] at ok
    simp [Atom.compile, Atom.eval, eval_ghostNext ok]

theorem Formula.compile_eval (hwf : n.wf = true) :
    ∀ {f : Formula}, Formula.ok n G f = true →
      (Formula.compile n f).eval (assignment n G e) = Formula.eval n e f
  | .literal a, ok => by
    simpa [Formula.compile, Formula.eval] using
      Atom.compile_eval hwf (by simpa [Formula.ok] using ok)
  | .const b, _ => by simp [Formula.compile, Formula.eval]
  | .not f, ok => by
    have ih := Formula.compile_eval hwf (f := f) (by simpa [Formula.ok] using ok)
    simp only [Formula.eval] at ih ⊢
    simp [Formula.compile, ih]
  | .gate g f h, ok => by
    simp only [Formula.ok, Bool.and_eq_true] at ok
    have ihf := Formula.compile_eval hwf (f := f) ok.1
    have ihh := Formula.compile_eval hwf (f := h) ok.2
    simp only [Formula.eval] at ihf ihh ⊢
    simp [Formula.compile, ihf, ihh]
  | .ite c f h, ok => by
    simp only [Formula.ok, Bool.and_eq_true] at ok
    have ihc := Formula.compile_eval hwf (f := c) ok.1.1
    have ihf := Formula.compile_eval hwf (f := f) ok.1.2
    have ihh := Formula.compile_eval hwf (f := h) ok.2
    simp only [Formula.eval] at ihc ihf ihh ⊢
    simp [Formula.compile, ihc, ihf, ihh]

theorem conj_eval {ρ : BVExpr.Assignment} :
    ∀ {l : List BVLogicalExpr}, (∀ x ∈ l, x.eval ρ = true) → (conj l).eval ρ = true
  | [], _ => by simp [conj]
  | x :: l, h => by
    have := conj_eval (l := l) (fun y hy => h y (List.mem_cons_of_mem _ hy))
    simp only [conj, List.foldr_cons] at this ⊢
    simp [h x List.mem_cons_self, this, Gate.eval]

theorem eval_unfold (hwf : n.wf = true) {inp cur : Nat → Nat} {i : Nat} {v : Value}
    (hv : n.values[i]? = some v) :
    n.eval inp cur i = n.evalValue inp cur (n.eval inp cur) i v := by
  have hok := valueOk_wf hwf hv
  have hops : ∀ a ∈ v.op.operands, a < i := by
    simp only [Netlist.valueOk, Bool.and_eq_true, List.all_eq_true, decide_eq_true_eq] at hok
    exact hok.1.1.2
  rw [Netlist.eval, hv]
  rcases v with ⟨w, op⟩
  cases op <;> simp_all [Netlist.evalValue, Op.operands]

theorem bit0_ofNat (y : Nat) :
    (BitVec.ofNat 1 y).getLsbD 0 = decide (BitVec.ofNat 1 y = 1#1) := by
  have h : (BitVec.ofNat 1 y = 1#1) ↔ y % 2 = 1 := by
    constructor
    · intro h
      have := congrArg BitVec.toNat h
      simpa using this
    · intro h
      apply BitVec.eq_of_toNat_eq
      simpa using h
  rw [BitVec.getLsbD_ofNat]
  simp [Nat.testBit_zero, h]

theorem bit0_flag (c : Bool) : (BitVec.ofNat 1 (if c = true then 1 else 0)).getLsbD 0 = c := by
  cases c <;> rfl

theorem bit0_decide (p : Prop) [Decidable p] :
    (BitVec.ofNat 1 (if p then 1 else 0)).getLsbD 0 = decide p := by
  by_cases h : p <;> simp [h]

theorem ofNat_toNat_self {w : Nat} (x : BitVec w) : BitVec.ofNat w x.toNat = x := by simp

theorem valueEq_holds (hwf : n.wf = true) {i : Nat} {v : Value} (hv : n.values[i]? = some v) :
    (valueEq n i v).eval (assignment n G e) = true := by
  have hi : i < n.values.size := (Array.getElem?_eq_some_iff.mp hv).1
  have hok := valueOk_wf hwf hv
  have hun := eval_unfold hwf (inp := e.inp) (cur := e.cur) hv
  have hops : ∀ a ∈ v.op.operands, a < n.values.size := by
    simp only [Netlist.valueOk, Bool.and_eq_true, List.all_eq_true, decide_eq_true_eq] at hok
    exact fun a ha => Nat.lt_trans (hok.1.1.2 a ha) hi
  have E : ∀ {j w : Nat}, j < n.values.size →
      BVExpr.eval (assignment n G e) (.var (4 * j) : BVExpr w) =
        BitVec.ofNat w (n.eval e.inp e.cur j) := fun hj => eval_now hwf hj
  rcases v with ⟨w, op⟩
  cases op with
  | input _ => simp [valueEq]
  | state _ => simp [valueEq]
  | gate _ _ _ => simp [valueEq]
  | const l =>
    simp only [valueEq, nowAt, E hi, hun, Netlist.evalValue, Netlist.bv, ofNat_toNat_self,
      BVLogicalExpr.eval_literal, BVPred.eval_bin, BVBinPred.eval_eq, BVExpr.eval_const,
      beq_self_eq_true]
  | zext a =>
    have ha := hops a (by simp [Op.operands])
    simp only [valueEq, nowAt, E hi, hun, Netlist.evalValue, Netlist.bv, ofNat_toNat_self,
      BVLogicalExpr.eval_literal, BVPred.eval_bin, BVBinPred.eval_eq, BVExpr.eval_extract, E ha]
    rw [beq_iff_eq]
    apply BitVec.eq_of_toNat_eq
    simp
  | ult a b =>
    have ha := hops a (by simp [Op.operands])
    have hb := hops b (by simp [Op.operands])
    simp only [valueEq, nowAt, E hi, hun, Netlist.evalValue, Netlist.bv, BVLogicalExpr.eval_literal,
      BVLogicalExpr.eval_gate, BVPred.eval_bin, BVPred.eval_getLsbD, BVBinPred.eval_ult, Gate.eval,
      E ha, E hb]
    rw [bit0_flag]
    simp
  | eq a b =>
    have ha := hops a (by simp [Op.operands])
    have hb := hops b (by simp [Op.operands])
    simp only [valueEq, nowAt, E hi, hun, Netlist.evalValue, Netlist.bv, BVLogicalExpr.eval_literal,
      BVLogicalExpr.eval_gate, BVPred.eval_bin, BVPred.eval_getLsbD, BVBinPred.eval_eq, Gate.eval,
      E ha, E hb]
    rw [bit0_decide]
    by_cases h : BitVec.ofNat (n.width a) (n.eval e.inp e.cur a) =
        BitVec.ofNat (n.width a) (n.eval e.inp e.cur b) <;> simp [h]
  | not a =>
    have ha := hops a (by simp [Op.operands])
    simp only [valueEq, nowAt, E hi, hun, Netlist.evalValue, Netlist.bv, ofNat_toNat_self,
      BVLogicalExpr.eval_literal, BVPred.eval_bin, BVBinPred.eval_eq, BVExpr.eval_un,
      BVUnOp.eval_not, beq_self_eq_true, E ha]
  | and a b =>
    have ha := hops a (by simp [Op.operands])
    have hb := hops b (by simp [Op.operands])
    simp only [valueEq, nowAt, E hi, hun, Netlist.evalValue, Netlist.bv, ofNat_toNat_self,
      BVLogicalExpr.eval_literal, BVPred.eval_bin, BVBinPred.eval_eq, BVExpr.eval_bin,
      BVBinOp.eval_and, beq_self_eq_true, E ha, E hb]
  | or a b =>
    have ha := hops a (by simp [Op.operands])
    have hb := hops b (by simp [Op.operands])
    simp only [valueEq, nowAt, E hi, hun, Netlist.evalValue, Netlist.bv, ofNat_toNat_self,
      BVLogicalExpr.eval_literal, BVPred.eval_bin, BVBinPred.eval_eq, BVExpr.eval_bin,
      BVBinOp.eval_or, beq_self_eq_true, E ha, E hb]
  | xor a b =>
    have ha := hops a (by simp [Op.operands])
    have hb := hops b (by simp [Op.operands])
    simp only [valueEq, nowAt, E hi, hun, Netlist.evalValue, Netlist.bv, ofNat_toNat_self,
      BVLogicalExpr.eval_literal, BVPred.eval_bin, BVBinPred.eval_eq, BVExpr.eval_bin,
      BVBinOp.eval_xor, beq_self_eq_true, E ha, E hb]
  | keep a =>
    have ha := hops a (by simp [Op.operands])
    simp only [valueEq, nowAt, E hi, hun, Netlist.evalValue, Netlist.bv, ofNat_toNat_self,
      BVLogicalExpr.eval_literal, BVPred.eval_bin, BVBinPred.eval_eq, beq_self_eq_true, E ha]
  | sub a b =>
    have ha := hops a (by simp [Op.operands])
    have hb := hops b (by simp [Op.operands])
    simp only [valueEq, nowAt, E hi, hun, Netlist.evalValue, Netlist.bv, ofNat_toNat_self,
      BVLogicalExpr.eval_literal, BVPred.eval_bin, BVBinPred.eval_eq, BVExpr.eval_bin,
      BVExpr.eval_un, BVExpr.eval_const, BVBinOp.eval_add, BVUnOp.eval_not, E ha, E hb]
    simp [BitVec.sub_eq_add_neg, BitVec.neg_eq_not_add]
  | select c a b =>
    have hc := hops c (by simp [Op.operands])
    have ha := hops a (by simp [Op.operands])
    have hb := hops b (by simp [Op.operands])
    simp only [valueEq, nowAt, E hi, hun, Netlist.evalValue, Netlist.bv, BVLogicalExpr.eval_literal,
      BVLogicalExpr.eval_ite, BVPred.eval_bin, BVPred.eval_getLsbD, BVBinPred.eval_eq, E hc, E ha,
      E hb]
    rw [bit0_ofNat]
    by_cases h : BitVec.ofNat 1 (n.eval e.inp e.cur c) = 1#1 <;>
      simp only [h, if_true, if_false, decide_true, decide_false, cond_true, cond_false,
        ofNat_toNat_self, beq_self_eq_true]
  | slice a o =>
    have ha := hops a (by simp [Op.operands])
    simp only [valueEq, nowAt, E hi, hun, Netlist.evalValue, Netlist.bv, ofNat_toNat_self,
      BVLogicalExpr.eval_literal, BVPred.eval_bin, BVBinPred.eval_eq, BVExpr.eval_extract,
      beq_self_eq_true, E ha]
  | concat a b =>
    have ha := hops a (by simp [Op.operands])
    have hb := hops b (by simp [Op.operands])
    simp only [valueEq, nowAt, E hi, hun, Netlist.evalValue, Netlist.bv, ofNat_toNat_self,
      BVLogicalExpr.eval_literal, BVPred.eval_bin, BVBinPred.eval_eq, BVExpr.eval_append,
      beq_self_eq_true, E ha, E hb]

theorem bit0_lt_two {y : Nat} (hy : y < 2) : (BitVec.ofNat 1 y).getLsbD 0 = !(y == 0) := by
  rcases y with _ | _ | y
  · rfl
  · rfl
  · omega

theorem nextEq_holds (hwf : n.wf = true) {s : State} (hs : s ∈ n.states.toList) :
    (nextEq n s).eval (assignment n G e) = true := by
  obtain ⟨k, hk, hks⟩ := List.mem_iff_getElem.mp hs
  have hrow : n.states[k]? = some s := by
    simp only [Array.length_toList] at hk
    rw [Array.getElem?_eq_getElem hk]
    simpa using hks
  have hok := stateOk_wf hwf hrow
  simp only [Netlist.stateOk, Bool.and_eq_true, decide_eq_true_eq, beq_iff_eq] at hok
  obtain ⟨⟨⟨⟨⟨⟨hout, hop⟩, hnext⟩, hw⟩, _⟩, _⟩, hreset⟩ := hok
  have hstate : n.isStateAt s.output = true := by simp [Netlist.isStateAt, hop]
  have hr := rising_row (inp := e.inp) (cur := e.cur) hop hrow
  have A := eval_after (G := G) (e := e) (w := n.width s.output) hwf hstate
  have N := eval_now (G := G) (e := e) (w := n.width s.output) hwf hnext
  cases hres : s.reset with
  | none =>
    rw [hres] at hr
    simp only [nextEq, hres, nowAt, BVLogicalExpr.eval_literal, BVPred.eval_bin, BVBinPred.eval_eq,
      A, N, hr, beq_self_eq_true]
  | some p =>
    obtain ⟨r, init⟩ := p
    rw [hres] at hr
    simp only [hres, Bool.and_eq_true, decide_eq_true_eq, beq_iff_eq] at hreset
    obtain ⟨⟨hrlt, hrw⟩, _⟩ := hreset
    have hrv : n.eval e.inp e.cur r < 2 := by
      have := eval_lt hwf e.inp e.cur hrlt
      rwa [hrw] at this
    simp only [nextEq, hres, nowAt, BVLogicalExpr.eval_ite, BVLogicalExpr.eval_literal,
      BVPred.eval_getLsbD, BVPred.eval_bin, BVBinPred.eval_eq, eval_now hwf hrlt, A, N,
      BVExpr.eval_const, bit0_lt_two hrv, hr]
    by_cases h0 : n.eval e.inp e.cur r = 0 <;> simp [h0]

theorem ghostEq_holds (hwf : n.wf = true) {g : Nat} {f : Formula} (hg : g < G)
    (ok : Formula.ok n G f = true) (step : e.ghost' g = Formula.eval n e f) :
    (ghostEq n g f).eval (assignment n G e) = true := by
  have ha := Atom.compile_eval (e := e) hwf (a := .ghostNext g) (by simpa [Atom.ok] using hg)
  simp only [ghostEq, BVLogicalExpr.eval_gate, Gate.eval, ha, Formula.compile_eval hwf ok,
    Atom.eval, step, beq_self_eq_true]

def Observer.steps (n : Netlist) (e : Edge) (obs : Observer) : Prop :=
  ∀ p ∈ obs, e.ghost' p.1 = Formula.eval n e p.2

end Proofs

end NetlistCheck.Symbolic
