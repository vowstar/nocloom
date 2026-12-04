#!/usr/bin/env python3
"""Search each direct AXI4 fault and check the proof or counterexample in Lean."""
import argparse
import json
import re
import shutil
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path

from formal_tools import version
from rtl_mutants import mutants
from run_read_refinement import artifact, checked, clock_port, prepare_lean
from run_rtl_proof import (ACCEPT, ALLOWED, BOUND, DEPTH, TOOLS, WAIT, WINDOW, accepted, axioms,
                           generate, map_term, prove, search, spec_search)

# Payload reset values are invisible before VALID.
EQUIVALENT = {"wdata_reg_reset_value", "arid_reg_reset_value"}
# Both request lengths are zero, addresses aligned, transfers full width,
# WLAST asserted, and ARREADY can stall for at most two consecutive edges.
PREMISES = {"tgt_arlen_from_awlen", "tgt_arlen_const_0", "tgt_araddr_low2_zero",
            "tgt_arsize_const_full", "tgt_wlast_const_1", "tgt_araddr_corrupt_after_3_stalls"}
WITHIN_BOUND = {"accept_slow_ar"}


def replay_source(mapping, trace, kind, reset_name, source, target, size):
    """A Lean file that replays a counterexample trace through the Lean
    formulas (NetlistCheck.Symbolic.replay). `kind` is "spec" for the port
    specification or "refinement" for the refinement guard."""
    rst = mapping["reset"]
    shape = f"{DEPTH} {WAIT} {ACCEPT} {BOUND}"
    pairs = lambda rows: "[" + ", ".join(f"({p}, {v})" for p, v in rows) + "]"
    inputs = ",\n  ".join(pairs(edge) for edge in trace["inputs"])
    high = f"(.literal (.is (.now {rst}) 1))"
    if kind == "spec":
        check = (f"replay design (pairObserver design names {WINDOW} {shape})\n"
                 f"  (pairGhosts design names {shape})\n"
                 f"  (andF (pairEnv design names {shape} {size}) "
                 f"(andF (singleBeat design \"{source}\") {high}))\n"
                 f"  (pairGoalNames.zip (pairGoalList design names {WINDOW} {shape})) inputs")
    else:
        check = (f"replay design [] 0 (andF (singleBeat design \"{source}\") {high})\n"
                 f"  [(\"refinement_guard\", guardFormula txMap.transport.count txMap.guard)] "
                 "inputs")
    return f"""import NetlistCheck.Check
import NetlistCheck.SymbolicReplay

open NetlistCheck NetlistCheck.Symbolic

def netlistText : String := include_str "design.netlist.txt"
def design : Netlist := match parseNetlist netlistText with | .ok n => n | .error _ => default
example : check (include_str "design.v") netlistText = true := by native_decide
def names : AxiNames := ⟨"{reset_name}", "{source}", "{target}"⟩
def txMap : TransactionRefinement.Map := {map_term(mapping)}
def inputs : List (List (Nat × Nat)) := [
  {inputs}]

#eval ({check}).map
  fun e => s!"EDGE {{e.edge}} system={{e.system}} assumed={{e.assumed}} failed={{e.failed}}"
"""


def lean_replay(work, lean, mapping, names, stem, kind, python_failed):
    """Replay `<stem>.cex` in Lean from a reset edge. The Lean formulas must
    accept the netlist constraints on every edge and the assumptions after
    the reset edge, and break the same parts on the last edge as the search
    model."""
    trace = json.loads((work / f"{stem}.trace.json").read_text())
    (work / f"{stem}.replay.lean").write_text(replay_source(mapping, trace, kind, *names))
    out = checked(["lake", "env", "lean", str(work / f"{stem}.replay.lean")], lean)
    edges = re.findall(r"EDGE (\d+) system=(\w+) assumed=(\w+) failed=\[([^\]]*)\]", out)
    if len(edges) != len(trace["inputs"]) + 1 or any(e[1] != "true" for e in edges) or \
            any(e[2] != "true" for e in edges[1:]):
        raise RuntimeError(f"Lean replay of {work / stem} does not hold the netlist constraints "
                           f"or the assumptions: {out[-1500:]}")
    lean_failed = {x.strip().strip('"') for x in edges[-1][3].split(",") if x.strip()}
    if lean_failed != set(python_failed) or not lean_failed:
        raise RuntimeError(f"Lean replay of {work / stem} breaks {sorted(lean_failed)}, the "
                           f"search model breaks {sorted(python_failed)}")
    return sorted(lean_failed)


def judge(case, root, names, instance, lean, sat):
    name, mapping, rtl, netlist = case
    reset, src, tgt, size = names
    start = time.monotonic()
    work = root / name
    work.mkdir()
    (work / "design.v").write_text(rtl)
    path = work / "design.netlist.txt"
    path.write_text(netlist)
    safety, base_s, base_result = search(path, mapping, src, work, "base")
    spec, spec_result, spec_s = spec_search(path, work / "base.refinement.json", src, tgt,
                                            safety or [], size, work)
    traces = {}
    for clauses, stem, kind, result in ((safety, "base", "refinement", base_result),
                                        (spec, "spec", "spec", spec_result)):
        if clauses is None:
            traces[kind] = lean_replay(work, lean, mapping, names, stem, kind,
                                       result.partition(": ")[2].split())
    if traces:
        verdict = "counterexample"
    else:
        params = {"k": WAIT, "accept": ACCEPT, "bound": BOUND, "clauses": spec}
        result, _, _ = prove(work, lean, sat, mapping, rtl, netlist, instance, safety, params, names)
        if not accepted(result) or any(axioms(result.stdout, t) - ALLOWED
                                       for t in ("rtlSpec", "rtlRefines")):
            raise RuntimeError(f"{name}: incomplete proof in {work}/lean.log")
        verdict = "proved"
    expected = name in EQUIVALENT | PREMISES | WITHIN_BOUND
    if (verdict == "proved") != expected:
        raise RuntimeError(f"{name}: unexpected {verdict}, replays {traces}")
    row = {"name": name, "verdict": verdict, "refinement": base_result, "spec": spec_result,
           "replayed": traces, "search_s": round(base_s + spec_s, 2),
           "wall_s": round(time.monotonic() - start, 2)}
    print(json.dumps(row), flush=True)
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--width", type=int, choices=(32, 64), required=True)
    parser.add_argument("--cadical", required=True)
    parser.add_argument("--jobs", type=int, choices=range(1, 9), default=2)
    args = parser.parse_args()
    version("cadical", args.cadical)
    sat = str(Path(shutil.which(args.cadical)).resolve())
    start = time.monotonic()
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="mutants-", dir=args.work.resolve()))
    gen = generate(args.cli.resolve(), work / "fixture", args.width, args.width == 64)
    mapping = json.loads(artifact(gen, "refinement.json").read_text())
    rtl = artifact(gen, "v").read_text()
    netlist = artifact(gen, "netlist.txt").read_text()
    names = (clock_port(netlist, mapping["reset"]), f"nl_i_{mapping['initiator']}_",
             f"nl_t_{mapping['target']}_", (args.width // 8).bit_length() - 1)
    path = work / "Transactions.lean"
    checked([sys.executable, TOOLS / "gen_instance.py", artifact(gen, "dependency.json"),
             "Transactions", path, "--kernel"])
    instance = path.read_text()
    cases = list(mutants(mapping, rtl, netlist))
    labels = {case[0] for case in cases}
    if len(cases) != 85 or len(labels) != 85 or not (EQUIVALENT | PREMISES | WITHIN_BOUND) <= labels:
        raise ValueError("incomplete direct AXI4 fault list")
    lean = prepare_lean(work, require_sby=False)
    checked(["lake", "build", "+NetlistCheck.Obligation", "+NetlistCheck.SymbolicReplay"], lean)
    # Start the full proof cases first. Each worker owns a separate certificate directory.
    cases.sort(key=lambda case: case[0] not in EQUIVALENT | PREMISES | WITHIN_BOUND)
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        futures = [pool.submit(judge, case, work, names, instance, lean, sat) for case in cases]
        rows = [future.result() for future in as_completed(futures)]
    rows.sort(key=lambda row: row["name"])
    (work / "results.json").write_text(json.dumps(rows, indent=2) + "\n")
    print(f"PASS {args.width}-bit: {len(rows)} cases in {time.monotonic() - start:.2f} s")


if __name__ == "__main__":
    main()
