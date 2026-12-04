import NetlistCheck.Symbolic

/-! Whole-netlist obligations for one sampled edge, restricted to the cone of the goal. -/

namespace NetlistCheck.Symbolic

open Std.Tactic.BVDecide

/-- The values that constrain a formula over this edge: its roots and, for a
    register after the edge, the register's next and reset values, closed
    under operands. Values come in operand-before-user order, so one pass from
    the last value down closes the set. -/
def cone (n : Netlist) (roots : List Nat) : Array Bool := Id.run do
  let mut keep := Array.replicate n.values.size false
  for i in roots do
    keep := keep.setIfInBounds i true
  for j in [0:n.values.size] do
    let i := n.values.size - 1 - j
    if keep[i]?.getD false then
      match n.values[i]? with
      | some v =>
        for a in v.op.operands do
          keep := keep.setIfInBounds a true
      | none => pure ()
  return keep

def Sig.roots (n : Netlist) : Sig → List Nat
  | .now i => [i]
  | .next i =>
    match n.op? i with
    | some (.state k) =>
      match n.states[k]? with
      | some s => i :: s.next :: (s.reset.map (·.1)).toList
      | none => [i]
    | _ => [i]

def Atom.roots (n : Netlist) : Atom → List Nat
  | .bit s _ | .is s _ => s.roots n
  | .same s t => s.roots n ++ t.roots n
  | .ghost _ | .ghostNext _ => []

def Formula.roots (n : Netlist) : Formula → List Nat
  | .literal a => a.roots n
  | .const _ => []
  | .not f => Formula.roots n f
  | .gate _ f h => Formula.roots n f ++ Formula.roots n h
  | .ite c f h => Formula.roots n c ++ Formula.roots n f ++ Formula.roots n h

/-- The constraints of the values and registers that `keep` marks, and of the
    observer. Leaving a constraint out only weakens the system, so every
    choice of `keep` is sound. -/
def system (n : Netlist) (obs : Observer) (keep : Array Bool) : BVLogicalExpr :=
  .gate .and
    (conj ((List.range n.values.size).map fun i =>
      if keep[i]?.getD false then
        match n.values[i]? with
        | some v => valueEq n i v
        | none => .const true
      else .const true))
    (.gate .and
      (conj (n.states.toList.map fun s =>
        if keep[s.output]?.getD false then nextEq n s else .const true))
      (conj (obs.map fun (g, f) => ghostEq n g f)))

/-- `system ∧ hyp ∧ ¬goal`, with the system cut to the cone of the formulas. -/
def obligation (n : Netlist) (obs : Observer) (hyp goal : Formula) : BVLogicalExpr :=
  let keep := cone n (Formula.roots n hyp ++ Formula.roots n goal ++
    obs.flatMap fun (_, f) => Formula.roots n f)
  .gate .and (system n obs keep)
    (.gate .and (Formula.compile n hyp) (.not (Formula.compile n goal)))

def Observer.ok (n : Netlist) (ghosts : Nat) (obs : Observer) : Bool :=
  obs.all fun (g, f) => g < ghosts && Formula.ok n ghosts f

section Proofs

variable {n : Netlist} {G : Nat} {e : Edge}

theorem system_holds (hwf : n.wf = true) {obs : Observer} (ok : obs.ok n G = true)
    (steps : obs.steps n e) (keep : Array Bool) :
    (system n obs keep).eval (assignment n G e) = true := by
  simp only [system, BVLogicalExpr.eval_gate, Gate.eval, Bool.and_eq_true]
  refine ⟨conj_eval ?_, conj_eval ?_, conj_eval ?_⟩
  · intro x hx
    obtain ⟨i, _, rfl⟩ := List.mem_map.mp hx
    split
    · split
      · rename_i v hv
        exact valueEq_holds hwf hv
      · simp
    · simp
  · intro x hx
    obtain ⟨s, hs, rfl⟩ := List.mem_map.mp hx
    split
    · exact nextEq_holds hwf hs
    · simp
  · intro x hx
    obtain ⟨p, hp, rfl⟩ := List.mem_map.mp hx
    have hok := List.all_eq_true.mp ok p hp
    simp only [Bool.and_eq_true, decide_eq_true_eq] at hok
    exact ghostEq_holds hwf hok.1 hok.2 (steps p hp)

/-- The bridge from an unsatisfiable obligation to every clock edge. -/
theorem obligation_sound (hwf : n.wf = true) {obs : Observer} {hyp goal : Formula}
    (okObs : obs.ok n G = true) (okHyp : Formula.ok n G hyp = true)
    (okGoal : Formula.ok n G goal = true) (unsat : (obligation n obs hyp goal).Unsat)
    (e : Edge) (steps : obs.steps n e) (h : Formula.eval n e hyp = true) :
    Formula.eval n e goal = true := by
  have := unsat (assignment n G e)
  simp only [obligation, BVLogicalExpr.eval_gate, BVLogicalExpr.eval_not, Gate.eval,
    system_holds (G := G) hwf okObs steps, Formula.compile_eval hwf okHyp,
    Formula.compile_eval hwf okGoal, h, Bool.true_and] at this
  simpa using this

end Proofs

end NetlistCheck.Symbolic

namespace NetlistCheck.Symbolic
open Std.Tactic.BVDecide
open NetlistCheck.ReadRefinement

/-- A refinement guard as an edge formula. Its signals before the edge are
    values, its signals after the edge are registers. -/
def sigOf (count : Nat) : Signal → Sig
  | .before i => .now i
  | .after i => .next i
  | .nextCount => .next count

def guardFormula (count : Nat) : Guard → Formula
  | .accept => .const true
  | .eq s k => .literal (.is (sigOf count s) k)
  | .sameValue a b => .literal (.same (sigOf count a) (sigOf count b))
  | .leOne s => .gate .or (.literal (.is (sigOf count s) 0)) (.literal (.is (sigOf count s) 1))
  | .neg a => .not (guardFormula count a)
  | .both a b => .gate .and (guardFormula count a) (guardFormula count b)
  | .either a b => .gate .or (guardFormula count a) (guardFormula count b)
  | .same a b => .gate .beq (guardFormula count a) (guardFormula count b)

end NetlistCheck.Symbolic
