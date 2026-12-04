import NetlistCheck.SymbolicSystem
import NetlistCheck.TransactionCompletion

/-!
# Runs of a netlist, inductive invariants and the refinement map

A `Run` is a sequence of clock edges: the registers before edge `t + 1` are
the registers that `rising` gives after edge `t`. From three unsatisfiable
obligations (after reset, one step, and the edge guard) the invariant holds on
every edge after reset and the refinement guard of
`NetlistCheck.TransactionRefinement` accepts every such edge. The accepted
edges then form a `TransactionRefinement.Run`, whose cycles lift to a run of
the imported transport model (`Wormhole.ReadRefinement.run`).
-/

namespace NetlistCheck.Symbolic

open Std.Tactic.BVDecide
open NetlistCheck.ReadRefinement
open Wormhole.ReadRefinement

variable {n : Netlist}

/-! ## Guards as formulas -/

theorem leOne_iff (v : Nat) : (v == 0 || v == 1) = decide (v ≤ 1) := by
  rcases v with _ | _ | v <;> simp

theorem guardFormula_eval (count : Nat) (e : Edge) :
    ∀ g : Guard, Formula.eval n e (guardFormula count g) =
      g.eval (fun s => match s with
        | .before i => n.eval e.inp e.cur i
        | .after i => rising n e.inp e.cur i
        | .nextCount => rising n e.inp e.cur count)
  | .accept => rfl
  | .eq s k => by cases s <;> rfl
  | .sameValue a b => by cases a <;> cases b <;> rfl
  | .leOne s => by
    cases s <;> simp only [guardFormula, Formula.eval, BoolExpr.eval, Atom.eval, sigOf, Sig.value,
      Guard.eval, Gate.eval, leOne_iff]
  | .neg a => by
    have := guardFormula_eval count e a
    simp only [Formula.eval] at this ⊢
    simp [guardFormula, this, Guard.eval]
  | .both a b => by
    have ha := guardFormula_eval count e a
    have hb := guardFormula_eval count e b
    simp only [Formula.eval] at ha hb ⊢
    simp [guardFormula, ha, hb, Guard.eval, Gate.eval]
  | .either a b => by
    have ha := guardFormula_eval count e a
    have hb := guardFormula_eval count e b
    simp only [Formula.eval] at ha hb ⊢
    simp [guardFormula, ha, hb, Guard.eval, Gate.eval]
  | .same a b => by
    have ha := guardFormula_eval count e a
    have hb := guardFormula_eval count e b
    simp only [Formula.eval] at ha hb ⊢
    simp [guardFormula, ha, hb, Guard.eval, Gate.eval]

theorem valuation_edge (m : ReadRefinement.Map) (e : Edge) :
    m.valuation n e.inp e.cur = fun s => match s with
      | .before i => n.eval e.inp e.cur i
      | .after i => rising n e.inp e.cur i
      | .nextCount => rising n e.inp e.cur m.count := by
  funext s
  cases s <;> rfl

theorem guard_eval (m : ReadRefinement.Map) (e : Edge) (g : Guard) :
    g.eval (m.valuation n e.inp e.cur) = Formula.eval n e (guardFormula m.count g) := by
  rw [valuation_edge, guardFormula_eval]

/-! ## Formulas over registers, shifted to the next edge -/

def Sig.shift : Sig → Sig
  | .now i => .next i
  | s => s

def Atom.shift : Atom → Atom
  | .bit s b => .bit s.shift b
  | .is s k => .is s.shift k
  | .same s t => .same s.shift t.shift
  | .ghost g => .ghostNext g
  | a => a

def Formula.shift : Formula → Formula
  | .literal a => .literal a.shift
  | .const b => .const b
  | .not f => .not (Formula.shift f)
  | .gate g f h => .gate g (Formula.shift f) (Formula.shift h)
  | .ite c f h => .ite (Formula.shift c) (Formula.shift f) (Formula.shift h)

/-- Only registers before the edge and ghost bits. -/
def Sig.isReg (n : Netlist) : Sig → Bool
  | .now i => n.isStateAt i
  | .next _ => false

def Atom.regsOnly (n : Netlist) : Atom → Bool
  | .bit s _ | .is s _ => s.isReg n
  | .same s t => s.isReg n && t.isReg n
  | .ghost _ => true
  | .ghostNext _ => false

def Formula.regsOnly (n : Netlist) : Formula → Bool
  | .literal a => a.regsOnly n
  | .const _ => true
  | .not f => Formula.regsOnly n f
  | .gate _ f h => Formula.regsOnly n f && Formula.regsOnly n h
  | .ite c f h => Formula.regsOnly n c && Formula.regsOnly n f && Formula.regsOnly n h

/-- A register value read before an edge is the register's leaf value. -/
theorem eval_state (hwf : n.wf = true) {inp cur : Nat → Nat} {i : Nat} (hs : n.isStateAt i = true) :
    n.eval inp cur i = (BitVec.ofNat (n.width i) (cur i)).toNat := by
  obtain ⟨k, s, hk, _, _, _⟩ := state_row hwf hs
  unfold Netlist.op? at hk
  cases hv : n.values[i]? with
  | none => simp [hv] at hk
  | some v =>
    rw [hv] at hk
    simp only [Option.map_some, Option.some.injEq] at hk
    rw [Netlist.eval, hv]
    rcases v with ⟨w, op⟩
    simp only at hk
    subst hk
    simp [Netlist.evalValue, Netlist.width, hv]

/-- Two consecutive edges: the registers before `e'` are those after `e`. -/
structure Follows (n : Netlist) (e e' : Edge) : Prop where
  regs : ∀ i, n.isStateAt i = true → e'.cur i = rising n e.inp e.cur i
  ghosts : e'.ghost = e.ghost'

theorem Sig.shift_value (hwf : n.wf = true) {e e' : Edge} (f : Follows n e e') {s : Sig}
    (h : s.isReg n = true) : s.shift.value n e = s.value n e' := by
  cases s with
  | now i =>
    simp only [Sig.isReg] at h
    simp only [Sig.shift, Sig.value, eval_state hwf h, f.regs i h, BitVec.toNat_ofNat,
      Nat.mod_eq_of_lt (rising_lt hwf h)]
  | next i => simp [Sig.isReg] at h

theorem Atom.shift_eval (hwf : n.wf = true) {e e' : Edge} (f : Follows n e e') {a : Atom}
    (h : a.regsOnly n = true) : a.shift.eval n e = a.eval n e' := by
  cases a with
  | bit s b =>
    simp [Atom.shift, Atom.eval, Sig.shift_value hwf f (by simpa [Atom.regsOnly] using h)]
  | is s k => simp [Atom.shift, Atom.eval, Sig.shift_value hwf f (by simpa [Atom.regsOnly] using h)]
  | same s t =>
    simp only [Atom.regsOnly, Bool.and_eq_true] at h
    simp [Atom.shift, Atom.eval, Sig.shift_value hwf f h.1, Sig.shift_value hwf f h.2]
  | ghost g => simp [Atom.shift, Atom.eval, f.ghosts]
  | ghostNext g => simp [Atom.regsOnly] at h

theorem Formula.shift_eval (hwf : n.wf = true) {e e' : Edge} (f : Follows n e e') :
    ∀ {φ : Formula}, Formula.regsOnly n φ = true →
      Formula.eval n e (Formula.shift φ) = Formula.eval n e' φ
  | .literal a, h => by
    simpa [Formula.shift, Formula.eval] using
      Atom.shift_eval hwf f (by simpa [Formula.regsOnly] using h)
  | .const _, _ => rfl
  | .not φ, h => by
    have := Formula.shift_eval hwf f (φ := φ) (by simpa [Formula.regsOnly] using h)
    simp only [Formula.eval] at this ⊢
    simp [Formula.shift, this]
  | .gate g φ ψ, h => by
    simp only [Formula.regsOnly, Bool.and_eq_true] at h
    have h1 := Formula.shift_eval hwf f (φ := φ) h.1
    have h2 := Formula.shift_eval hwf f (φ := ψ) h.2
    simp only [Formula.eval] at h1 h2 ⊢
    simp [Formula.shift, h1, h2]
  | .ite c φ ψ, h => by
    simp only [Formula.regsOnly, Bool.and_eq_true] at h
    have h0 := Formula.shift_eval hwf f (φ := c) h.1.1
    have h1 := Formula.shift_eval hwf f (φ := φ) h.1.2
    have h2 := Formula.shift_eval hwf f (φ := ψ) h.2
    simp only [Formula.eval] at h0 h1 h2 ⊢
    simp [Formula.shift, h0, h1, h2]

/-! ## Runs -/

/-- Input values per edge, and the leaf values before each edge. Each register
    before edge `t + 1` holds the value `rising` gives at edge `t`. This is the
    reading of a netlist whose registers share one clock input, without clock
    gates or synchronizer cells (`singleClock`). -/
structure Run (n : Netlist) where
  inp : Nat → Nat → Nat
  cur : Nat → Nat → Nat
  step : ∀ t i, n.isStateAt i = true → cur (t + 1) i = rising n (inp t) (cur t) i

/-- Every register is clocked by input value `clock`, and there are no clock
    gates or synchronizer stages. -/
def singleClock (n : Netlist) (clock : Nat) : Bool :=
  (match n.op? clock with | some (.input _) => true | _ => false) &&
  n.states.all (·.clock == clock) && n.syncStages.isEmpty &&
  n.values.all fun v => match v.op with | .gate .. => false | _ => true

def Run.edge (r : Run n) (ghost : Nat → Nat → Bool) (t : Nat) : Edge :=
  ⟨r.inp t, r.cur t, ghost t, ghost (t + 1)⟩

theorem Run.follows (r : Run n) (ghost : Nat → Nat → Bool) (t : Nat) :
    Follows n (r.edge ghost t) (r.edge ghost (t + 1)) :=
  ⟨fun i h => r.step t i h, rfl⟩

/-- An invariant established by a reset edge and kept by every edge whose
    inputs satisfy `env`. -/
theorem Run.invariant (hwf : n.wf = true) (r : Run n) {G : Nat} {obs : Observer}
    {ghost : Nat → Nat → Bool} (okObs : obs.ok n G = true)
    (steps : ∀ t, obs.steps n (r.edge ghost t)) {reset inv env : Formula}
    (okReset : Formula.ok n G reset = true) (okInv : Formula.ok n G (Formula.shift inv) = true)
    (okHyp : Formula.ok n G (.gate .and inv env) = true) (regs : Formula.regsOnly n inv = true)
    (init : (obligation n obs reset (Formula.shift inv)).Unsat)
    (step : (obligation n obs (.gate .and inv env) (Formula.shift inv)).Unsat)
    (start : Formula.eval n (r.edge ghost 0) reset = true)
    (envAt : ∀ t, 1 ≤ t → Formula.eval n (r.edge ghost t) env = true) :
    ∀ t, 1 ≤ t → Formula.eval n (r.edge ghost t) inv = true := by
  intro t ht
  induction t with
  | zero => omega
  | succ t ih =>
    rw [← Formula.shift_eval hwf (r.follows ghost t) regs]
    rcases Nat.eq_zero_or_pos t with rfl | pos
    · exact obligation_sound hwf okObs okReset okInv init _ (steps 0) start
    · apply obligation_sound hwf okObs okHyp okInv step _ (steps t)
      simp [Formula.eval, BoolExpr.eval, Gate.eval] at ih ⊢
      exact ⟨by simpa [Formula.eval] using ih pos, by simpa [Formula.eval] using envAt t pos⟩


/-! ## From accepted edges to a model run -/

theorem before_after (hwf : n.wf = true) (r : Run n) (m : ReadRefinement.Map) {t i : Nat}
    (hs : n.isStateAt i = true) :
    m.valuation n (r.inp (t + 1)) (r.cur (t + 1)) (.before i) =
      m.valuation n (r.inp t) (r.cur t) (.after i) := by
  simp only [ReadRefinement.Map.valuation, eval_state hwf hs, r.step t i hs, BitVec.toNat_ofNat,
    Nat.mod_eq_of_lt (rising_lt hwf hs)]

theorem occupied_link (hwf : n.wf = true) (r : Run n) (m : TransactionRefinement.Map)
    (hr : n.isStateAt m.transport.count = true) (hw : n.isStateAt m.writeCount = true) (t : Nat) :
    (m.anyOccupied false).eval (m.transport.valuation n (r.inp (t + 1)) (r.cur (t + 1))) =
      (m.anyOccupied true).eval (m.transport.valuation n (r.inp t) (r.cur t)) := by
  simp only [TransactionRefinement.Map.anyOccupied, TransactionRefinement.Map.occupied, Guard.eval,
    Bool.false_eq_true, if_false, if_true, before_after hwf r _ hr, before_after hwf r _ hw]

/-- The edges after the reset edge, as observations of the refinement map. -/
def Run.transactions (hwf : n.wf = true) (r : Run n) (m : TransactionRefinement.Map)
    (hr : n.isStateAt m.transport.count = true) (hw : n.isStateAt m.writeCount = true)
    (cleared : (m.anyOccupied true).eval (m.transport.valuation n (r.inp 0) (r.cur 0)) = false)
    (checked : ∀ t, 1 ≤ t → TransactionRefinement.edgeOK n m (r.inp t) (r.cur t) = true) :
    TransactionRefinement.Run n m where
  inputs t := r.inp (t + 1)
  current t := r.cur (t + 1)
  reset := by rw [occupied_link hwf r m hr hw 0]; exact cleared
  linked t := (occupied_link hwf r m hr hw (t + 1)).symm
  checked t := checked (t + 1) (by omega)

/-- The per-design facts that the SAT obligations establish, with the
    low-active reset input value `reset`, the invariant `inv` over registers
    and the endpoint assumption `env` over inputs. -/
structure Certificate (n : Netlist) (m : TransactionRefinement.Map) where
  reset : Nat
  inv : Formula
  env : Formula
  wf : n.wf = true
  readCount : n.isStateAt m.transport.count = true
  writeCount : n.isStateAt m.writeCount = true
  regs : Formula.regsOnly n inv = true
  okLow : Formula.ok n 0 (.literal (.is (.now reset) 0)) = true
  okShift : Formula.ok n 0 (Formula.shift inv) = true
  okHyp : Formula.ok n 0 (.gate .and inv env) = true
  okEdge : Formula.ok n 0 (.gate .and (.gate .and inv env) (.literal (.is (.now reset) 1))) = true
  okGuard : Formula.ok n 0 (guardFormula m.transport.count m.guard) = true
  okClear : Formula.ok n 0 (guardFormula m.transport.count (.neg (m.anyOccupied true))) = true
  init : (obligation n [] (.literal (.is (.now reset) 0)) (Formula.shift inv)).Unsat
  cleared : (obligation n [] (.literal (.is (.now reset) 0))
    (guardFormula m.transport.count (.neg (m.anyOccupied true)))).Unsat
  step : (obligation n [] (.gate .and inv env) (Formula.shift inv)).Unsat
  edge : (obligation n [] (.gate .and (.gate .and inv env) (.literal (.is (.now reset) 1)))
    (guardFormula m.transport.count m.guard)).Unsat

def noGhost : Nat → Nat → Bool := fun _ _ => false

/-- Reset low on the first edge, high on every later edge, and the endpoint
    assumption on every later edge. -/
structure Certificate.Admits {m : TransactionRefinement.Map} (c : Certificate n m) (r : Run n) :
    Prop where
  start : n.eval (r.inp 0) (r.cur 0) c.reset = 0
  high : ∀ t, 1 ≤ t → n.eval (r.inp t) (r.cur t) c.reset = 1
  env : ∀ t, 1 ≤ t → Formula.eval n (r.edge noGhost t) c.env = true

theorem Certificate.checked {m : TransactionRefinement.Map} (c : Certificate n m) {r : Run n}
    (a : c.Admits r) :
    ∀ t, 1 ≤ t → TransactionRefinement.edgeOK n m (r.inp t) (r.cur t) = true := by
  have steps : ∀ t, Observer.steps n (r.edge noGhost t) [] := fun _ _ h => by simp at h
  have inv := r.invariant c.wf (G := 0) (obs := []) rfl steps c.okLow c.okShift c.okHyp c.regs
    c.init c.step (by simpa [Formula.eval, Atom.eval, Sig.value, Run.edge] using a.start) a.env
  intro t ht
  have := obligation_sound c.wf rfl c.okEdge c.okGuard c.edge (r.edge noGhost t) (steps t) (by
    simp only [Formula.eval, BoolExpr.eval, Gate.eval, Bool.and_eq_true] at inv ⊢
    have := a.env t ht
    simp only [Formula.eval] at this
    refine ⟨⟨inv t ht, this⟩, ?_⟩
    simpa [Atom.eval, Sig.value, Run.edge] using a.high t ht)
  have g := guard_eval (n := n) m.transport (r.edge noGhost t) m.guard
  simp only [Run.edge] at g this
  rw [TransactionRefinement.edgeOK, g]
  exact this

theorem Certificate.cleared_at {m : TransactionRefinement.Map} (c : Certificate n m) {r : Run n}
    (a : c.Admits r) :
    (m.anyOccupied true).eval (m.transport.valuation n (r.inp 0) (r.cur 0)) = false := by
  have := obligation_sound c.wf (G := 0) (obs := []) rfl c.okLow c.okClear c.cleared
    (r.edge noGhost 0) (fun _ h => by simp at h)
    (by simpa [Formula.eval, Atom.eval, Sig.value, Run.edge] using a.start)
  have g := guard_eval (n := n) m.transport (r.edge noGhost 0) (.neg (m.anyOccupied true))
  simp only [Run.edge] at g this
  rw [← g] at this
  simpa [Guard.eval] using this

/-- The observations of an admitted run. -/
def Certificate.transactions {m : TransactionRefinement.Map} (c : Certificate n m) (r : Run n)
    (a : c.Admits r) : TransactionRefinement.Run n m :=
  r.transactions c.wf m c.readCount c.writeCount (c.cleared_at a) (c.checked a)

/-- Every admitted run of the netlist maps to a run of the transport model:
    the model starts empty, every model position steps by `Wormhole.Step`, and
    at the position of cycle `t` the model holds the circuit's context. -/
theorem Certificate.refines {m : TransactionRefinement.Map} (c : Certificate n m) {r : Run n}
    (a : c.Admits r) {cfg : Wormhole.Config} {p : Path} (valid : p.Valid cfg) :
    let cy := (c.transactions r a).cycles
    run valid cy 0 = Wormhole.St.empty ∧
      (∀ u, Wormhole.Step cfg (run valid cy u) (run valid cy (u + 1))) ∧
      (∀ t, Matches p (run valid cy (position valid cy t)) (cy.occupied t) (cy.token t)) := by
  intro cy
  refine ⟨run_init valid cy, run_step valid cy, fun t => ?_⟩
  rw [run_boundary]
  exact (boundary valid cy t).matching

end NetlistCheck.Symbolic
