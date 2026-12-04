import NetlistCheck.SymbolicPairs

/-!
# Replaying a counterexample

The invariant search runs on a model that `tools/netlist_aig.py` builds from
the netlist. When it reports a counterexample, `replay` runs the same input
trace through the Lean definitions: the netlist values, the register updates,
the observer bits, and the compiled formulas of the obligations. Edge 0 holds
reset low with every input 0 for this replay, which puts every register at
its reset value. The trace follows from edge 1. Each edge reports whether the
netlist constraints of `system` hold, whether the assumptions hold, and which
named parts of the goal fail. This checks that the model the search used and
the formulas Lean proves agree on that trace. It is a test aid. No theorem
depends on it.
-/

namespace NetlistCheck.Symbolic

open Std.Tactic.BVDecide

/-- Every netlist value in index order, each computed once. State values take
    `leaf`. -/
def evalAll (n : Netlist) (inp leaf : Nat → Nat) : Array Nat :=
  (List.range n.values.size).foldl (fun acc i =>
    match n.values[i]? with
    | some v => acc.push (n.evalValue inp leaf (fun a => acc.getD a 0) i v)
    | none => acc.push 0) #[]

/-- Register values after the edge, as `rising` gives them. -/
def nextAll (n : Netlist) (now : Array Nat) (cur : Nat → Nat) : Array Nat :=
  (List.range n.values.size).toArray.map fun i =>
    match n.op? i with
    | some (.state k) =>
      match n.states[k]? with
      | some reg =>
        match reg.reset with
        | some (r, init) => if now.getD r 0 == 0 then init else now.getD reg.next 0
        | none => now.getD reg.next 0
      | none => cur i
    | _ => cur i

/-- The obligation variables of one edge (`Sig.var`, `ghostVar`, `ghostNextVar`). -/
def frameAssignment (n : Netlist) (ghosts : Nat) (now next : Array Nat)
    (ghost ghost' : Array Bool) : BVExpr.Assignment :=
  tree (fun k =>
    match k % 4 with
    | 0 => ⟨BitVec.ofNat (n.width (k / 4)) (now.getD (k / 4) 0)⟩
    | 1 => ⟨BitVec.ofNat (n.width (k / 4)) (next.getD (k / 4) 0)⟩
    | 2 => ⟨BitVec.ofBool (ghost.getD (k / 4) false)⟩
    | _ => ⟨BitVec.ofBool (ghost'.getD (k / 4) false)⟩) 0 (4 * (n.values.size + ghosts))

/-- What one replayed edge shows. -/
structure ReplayEdge where
  edge : Nat
  system : Bool
  assumed : Bool
  failed : List String
  deriving Repr

/-- Run a reset edge and then `inputs` (one list of port values per edge) from
    zero registers and the cleared observer, and report every edge. -/
def replay (n : Netlist) (obs : Observer) (ghosts : Nat) (hyp : Formula)
    (goals : List (String × Formula)) (inputs : List (List (Nat × Nat))) :
    List ReplayEdge := Id.run do
  let lookup (l : List (Nat × Nat)) (i : Nat) : Nat := (l.lookup i).getD 0
  let updates := obs.map fun (g, f) => (g, Formula.compile n f)
  let constraints := system n obs (Array.replicate n.values.size true)
  let assumed := Formula.compile n hyp
  let parts := goals.map fun (name, f) => (name, Formula.compile n f)
  let mut cur : Array Nat := Array.replicate n.values.size 0
  let mut ghost : Array Bool := Array.replicate ghosts false
  let mut out : List ReplayEdge := []
  let edges := [] :: inputs
  for (inp, t) in edges.zip (List.range edges.length) do
    let leaf := fun i => cur.getD i 0
    let now := evalAll n (lookup inp) leaf
    let next := nextAll n now leaf
    let before := frameAssignment n ghosts now next ghost (Array.replicate ghosts false)
    let ghost' := updates.foldl (fun acc (g, f) => acc.set! g (f.eval before))
      (Array.replicate ghosts false)
    let asg := frameAssignment n ghosts now next ghost ghost'
    out := out ++ [⟨t, constraints.eval asg, assumed.eval asg,
      parts.filterMap fun (name, f) => if f.eval asg then none else some name⟩]
    cur := next
    ghost := ghost'
  return out

/-- The names `tools/netlist_aig.py` gives the parts of `pairGoalList`, in order. -/
def pairGoalNames : List String :=
  ["accept_ar", "accept_aw", "accept_w"] ++
  (["fwdAr", "openR", "fwdAw", "openW", "data"].map ("open_" ++ ·)) ++
  (["fwdAr", "openR", "retR", "tgtR", "fwdAw", "openW", "retB", "tgtAw", "tgtW", "data", "kind",
    "wSent"].map ("fits_" ++ ·)) ++
  ["hold_tgt_ar", "hold_tgt_aw", "hold_tgt_w", "hold_src_r", "hold_src_b",
   "forward_ar", "forward_aw", "forward_w", "answer_r", "answer_b"]

end NetlistCheck.Symbolic
