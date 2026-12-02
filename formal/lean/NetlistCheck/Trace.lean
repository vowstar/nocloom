import NetlistCheck.Netlist
import NetlistCheck.Split

/-!
# Cycle evaluation of a netlist

The evaluator of `netlist_trace` (`TraceMain.lean`), which a differential test
runs against a simulator. It adds no new meaning for the combinational part:
`TraceSound.lean` proves that its array is `Netlist.eval` (`evalAll_eq`) and
that a register whose clock rises takes `Split.update` of `Netlist.eval`
(`next_eq`), the update that `Split.compose_edge` and the refinement checks
use.

What this file adds is the sequential reading that `Verilog.lean` states in
its table of registers and cells, written as functions:

| Event | Reading |
| --- | --- |
| A set of clock inputs rises | A clock input rises when it is in the set. A clock gate output rises when its clock rises and `enable` or `test` was 1 before the edge. Every register whose clock rises takes `Split.update` of the values before the edge, all at once |
| Asynchronous reset | While the reset value of a register is 0, the register holds its reset value (`clear`, repeated until nothing changes) |
| Synchronous reset | Only at a rising clock edge, inside `Split.update` |

Values are read while every clock input is low, so a clock gate output is 0
in every valuation here.
-/

namespace NetlistCheck
namespace Trace
open Netlist

/-- Push the value of the next index, reading earlier values from `acc`. -/
def evalStep (N : Netlist) (inp leaf : Nat → Nat) (acc : Array Nat) (v : Value) : Array Nat :=
  acc.push (N.evalValue inp leaf (fun a => if h : a < acc.size then acc[a] else 0) acc.size v)

/-- Every value of the netlist, in index order, in one pass. -/
def evalAll (N : Netlist) (inp leaf : Nat → Nat) : Array Nat :=
  N.values.foldl (evalStep N inp leaf) #[]

/-- Read an array as a function, 0 past the end. -/
def at! (a : Array Nat) (i : Nat) : Nat := a[i]?.getD 0

/-! ## Clock edges and resets -/

/-- Whether clock value `i` rises when the clock inputs in `rise` rise, with
`val` the values before the edge. -/
def clockRises (N : Netlist) (val : Nat → Nat) (rise : Nat → Bool) (i : Nat) : Bool :=
  match N.values[i]? with
  | some ⟨_, .input p⟩ => rise p
  | some ⟨_, .gate c e t⟩ =>
    if _h : c < i then clockRises N val rise c && (val e ||| val t) % 2 == 1 else false
  | _ => false
termination_by i

/-- The register of value `i`, if it is one. -/
def stateAt (N : Netlist) (i : Nat) : Option State :=
  match N.op? i with
  | some (.state k) => N.states[k]?
  | _ => none

/-- Register contents after an edge: a register whose clock rises takes
`Split.update` of the values before the edge, every other value keeps its
entry. -/
def next (N : Netlist) (val : Nat → Nat) (rise : Nat → Bool) (regs : Array Nat) : Array Nat :=
  Array.ofFn (n := N.values.size) fun i =>
    match stateAt N i with
    | some s => if clockRises N val rise s.clock then Split.update val s else at! regs i
    | none => at! regs i

/-- Clear every register whose reset value is 0 to its reset value. -/
def clear (N : Netlist) (val : Nat → Nat) (regs : Array Nat) : Array Nat :=
  Array.ofFn (n := N.values.size) fun i =>
    match stateAt N i with
    | some ⟨_, _, _, some (r, init)⟩ => if val r = 0 then init else at! regs i
    | _ => at! regs i

/-- Repeat `clear` on fresh values until nothing changes. Returns the
registers and their values, or `none` when `fuel` runs out. -/
def settle (N : Netlist) (inp : Nat → Nat) : Nat → Array Nat → Option (Array Nat × Array Nat)
  | 0, _ => none
  | fuel + 1, regs =>
    let val := evalAll N inp (at! regs)
    let regs' := clear N (at! val) regs
    if regs' == regs then some (regs, val) else settle N inp fuel regs'

end Trace
end NetlistCheck
