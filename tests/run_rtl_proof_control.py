#!/usr/bin/env python3
"""Replay the wrong forwarded read address on a generated direct AXI4 pair."""
import argparse
import json
import tempfile
from pathlib import Path

from run_read_refinement import artifact, checked, clock_port, prepare_lean
from run_rtl_proof import ACCEPT, BOUND, DEPTH, WAIT, WINDOW, generate, search, spec_search


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="control-", dir=args.work.resolve()))
    gen = generate(args.cli.resolve(), work / "fixture", 32, False)
    netlist = artifact(gen, "netlist.txt").read_text()
    rtl = artifact(gen, "v").read_text()
    mapping = json.loads(artifact(gen, "refinement.json").read_text())
    src, tgt = f"nl_i_{mapping['initiator']}_", f"nl_t_{mapping['target']}_"
    port = tgt + "araddr"
    rows = [line.split() for line in netlist.splitlines()]
    ports = [r[-1] for r in rows if r[:1] == ["port"]]
    values = [r[1:] for r in rows if r[:1] == ["value"]]
    pid = ports.index(port)
    (driver,) = (r[2] for r in rows if r[:2] == ["driver", str(pid)])
    zero = values.index([values[int(driver)][0], "constant", "0"])
    if int(driver) == zero:
        raise ValueError(f"{port} already drives zero")
    old = f"assign {port} = nl_internal_v{driver};"
    if rtl.count(old) != 1:
        raise ValueError(f"expected one assignment to {port}")
    (work / "design.v").write_text(rtl.replace(old, f"assign {port} = nl_internal_v{zero};"))
    (work / "original.txt").write_text(netlist)
    faulty = work / "design.netlist.txt"
    faulty.write_text(netlist.replace(f"driver {pid} {driver}\n", f"driver {pid} {zero}\n"))

    clauses, _, result = search(faulty, mapping, src, work, "base")
    if clauses is None:
        raise RuntimeError(f"unexpected refinement failure: {result}")
    _, result, _ = spec_search(faulty, work / "base.refinement.json", src, tgt, clauses, 2, work)
    if "forward_ar" not in result.partition(": ")[2].split():
        raise RuntimeError(f"missing wrong-address counterexample: {result}")

    trace = json.loads((work / "spec.trace.json").read_text())["inputs"]
    frames = [[f"({p}, {v})" for p, v in edge] for edge in trace]
    inputs = ",\n".join("[" + ", ".join(frame) + "]" for frame in frames)
    reset = clock_port(netlist, mapping["reset"])
    shape = f"{DEPTH} {WAIT} {ACCEPT} {BOUND}"
    probe = work / "Replay.lean"
    probe.write_text(f"""import NetlistCheck.SymbolicReplay
open NetlistCheck NetlistCheck.Symbolic
def text := include_str "design.netlist.txt"
def design := (parseNetlist text).toOption.get!
def names : AxiNames := ⟨"{reset}", "{src}", "{tgt}"⟩
example : check (include_str "design.v") (include_str "original.txt") = false := by native_decide
example : check (include_str "design.v") text = true := by native_decide
def inputs : List (List (Nat × Nat)) := [{inputs}]
def edges := replay design (pairObserver design names {WINDOW} {shape})
  (pairGhosts design names {shape})
  (andF (pairEnv design names {shape} 2)
    (andF (singleBeat design "{src}") (.literal (.is (.now {mapping['reset']}) 1))))
  (pairGoalNames.zip (pairGoalList design names {WINDOW} {shape})) inputs
example : (edges.length == inputs.length + 1 && edges.all (·.system) &&
  (edges.drop 1).all (·.assumed) &&
  edges.getLast?.any (fun e => e.failed.contains "forward_ar")) = true := by native_decide
""")
    lean = prepare_lean(work, require_sby=False)
    checked(["lake", "build", "+NetlistCheck.SymbolicReplay"], lean)
    checked(["lake", "env", "lean", probe], lean)
    print(f"PASS wrong read address, forward_ar fails after reset on a {len(trace)}-edge trace")


if __name__ == "__main__":
    main()
