import NetlistCheck.NetlistText
import NetlistCheck.Split

namespace NetlistCheck.Split

def parseCut (text : String) : Except String Cut := do
  let count :: rows := (text.splitOn "\n").filter (fun row => !row.isEmpty && !row.startsWith "#")
    | throw "expected a component count"
  let mut cut := { components := ← natOf count, owner := #[], imports := #[] }
  for row in rows do
    let owner :: deps := row.splitOn " " | throw "expected a value owner"
    cut := { cut with owner := cut.owner.push (← natOf owner),
                      imports := cut.imports.push (← deps.mapM natOf) }
  return cut

end NetlistCheck.Split

open NetlistCheck NetlistCheck.Split

def main (args : List String) : IO UInt32 := do
  let [netlist, cut] := args | throw (IO.userError "expected netlist and cut paths")
  let .ok n := parseNetlist (← IO.FS.readFile netlist)
    | throw (IO.userError "invalid netlist")
  let .ok c := parseCut (← IO.FS.readFile cut)
    | throw (IO.userError "invalid cut")
  if !c.check n then
    IO.eprintln "FAIL component boundaries"
    return 1
  IO.println s!"PASS {n.values.size} values, {n.states.size} registers, {c.components} components"
  return 0
