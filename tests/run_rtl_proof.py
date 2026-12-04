#!/usr/bin/env python3
"""Rebuild and check the direct AXI4 port theorem on a freshly generated fixture."""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from formal_tools import version
from run_netlist_roundtrip import LEAN, run
from run_read_refinement import artifact, checked, clock_port, prepare_lean, tuple_term

ALLOWED = {"propext", "Classical.choice", "Quot.sound", "Lean.ofReduceBool", "Lean.trustCompiler"}
TOOLS = LEAN / "tools"
WAIT = 2  # endpoint waits of at most this many consecutive edges
WINDOW = 16  # the target window of the fixture is 0x10000 bytes, the rest is outside
DEPTH = 3  # requests each observer queue holds
ACCEPT = 17  # edges a source request may wait (16 has a counterexample)
BOUND = 26  # edges a queue head may wait for its pop (25 has a counterexample)
OBLIGATIONS = {"afterReset", "contextsClear", "invariantStep", "edgeAccepted",
               "specInit", "specStep", "specGoal"}
def abc():
    for name in ("yosys-abc", "abc"):
        if shutil.which(name):
            return shutil.which(name)
    raise RuntimeError("ABC (yosys-abc) is required for the invariant search")


def map_term(mapping):
    faces, tx = mapping["boundaries"], mapping["transactions"]
    rows = [str(mapping["context_count"])]
    for name in ("req/entry", "req/exit", "rsp/entry", "rsp/exit"):
        selector = "write" if name.startswith("req") else "source"
        rows.append(tuple_term([faces[name][key] for key in ("valid", "ready", "last", selector)]))
    payloads = ["[" + ", ".join(tuple_term(row) for row in tx[key]) + "]"
                for key in ("request_payload", "response_payload")]
    return f'⟨⟨{", ".join(rows)}⟩, {tx["write_count"]}, {", ".join(payloads)}⟩'


def clause_defs(name, clauses, chunk=400):
    """Lean definitions of an invariant in clause form, in chunks so that no
    list literal is deep enough to exhaust the elaborator's recursion limit."""
    def lit(c):
        cell = f".ghost {c[1]}" if c[0] == "g" else f".reg {c[0]} {c[1]}"
        return f"({cell}, {'true' if c[2] else 'false'})"
    parts, text = [], ""
    for k in range(0, max(len(clauses), 1), chunk):
        part = clauses[k:k + chunk]
        parts.append(f"{name}{k // chunk}")
        text += (f"def {parts[-1]} : List (List (Cell × Bool)) := [\n  " +
                 ",\n  ".join("[" + ", ".join(map(lit, c)) + "]" for c in part) + "]\n")
    return text + f"def {name} : List (List (Cell × Bool)) := {' ++ '.join(parts)}\n"


def proof_source(instance, mapping, clauses, spec, reset_name, source, target, size):
    routes = tuple_term(mapping["request"] + mapping["response"])
    rst, clock = mapping["reset"], mapping["clock"]
    k, accept, bound = spec["k"], spec["accept"], spec["bound"]
    obligation = lambda name, hyp, goal, limit="": (
        f"set_option Elab.async false in\n{limit}#unsat_obligation {name} :=\n"
        f"  obligation {hyp} {goal}\n")
    # The specification obligations and their certificate evaluate more than
    # the default heartbeat limit allows. The test's own time limit bounds them.
    unlimited = "set_option maxHeartbeats 0 in\n"
    observer = f"design (pairObserver design names {WINDOW} {DEPTH} {k} {accept} {bound})"
    return f"""import NetlistCheck.Check
import NetlistCheck.SymbolicPairs
import NetlistCheck.Obligation
{instance}

open NetlistCheck NetlistCheck.Symbolic NetlistCheck.ReadRefinement Wormhole.ReadRefinement

def netlistText : String := include_str "design.netlist.txt"
def verilogText : String := include_str "design.v"
def design : Netlist := match parseNetlist netlistText with | .ok n => n | .error _ => default
theorem verilogChecked : check verilogText netlistText = true := by native_decide
def path : Path := {routes}
theorem pathValid : path.Valid Generated.Transactions.config := by constructor <;> decide
def txMap : TransactionRefinement.Map := {map_term(mapping)}
{clause_defs("clauses", clauses)}
def inv : Formula := clauseFormula clauses
def env : Formula := singleBeat design "{source}"
def low : Formula := .literal (.is (.now {rst}) 0)
def high : Formula := .literal (.is (.now {rst}) 1)
def names : AxiNames := ⟨"{reset_name}", "{source}", "{target}"⟩

{obligation("afterReset", "design []", "low (Formula.shift inv)")}
{obligation("contextsClear", "design []",
            "low (guardFormula txMap.transport.count (.neg (txMap.anyOccupied true)))")}
{obligation("invariantStep", "design []", "(.gate .and inv env) (Formula.shift inv)")}
{obligation("edgeAccepted", "design []",
            "(.gate .and (.gate .and inv env) high) "
            "(guardFormula txMap.transport.count txMap.guard)")}
def certificate : Certificate design txMap where
  reset := {rst}
  inv := inv
  env := env
  wf := by native_decide
  readCount := by native_decide
  writeCount := by native_decide
  regs := by native_decide
  okLow := by native_decide
  okShift := by native_decide
  okHyp := by native_decide
  okEdge := by native_decide
  okGuard := by native_decide
  okClear := by native_decide
  init := afterReset
  cleared := contextsClear
  step := invariantStep
  edge := edgeAccepted

theorem resetPort : inputValue design "{reset_name}" = some {rst} := by native_decide
theorem sourcePorts : singleBeatOk design "{source}" = true := by native_decide
theorem oneClock : singleClock design {clock} = true := by native_decide

{clause_defs("specClauses", spec["clauses"])}
def specInv : Formula := clauseFormula specClauses
def specHyp : Formula :=
  PairHyp design certificate names specInv {DEPTH} {k} {accept} {bound} {size}

{obligation("specInit", observer,
            f"(PairLow design certificate names {DEPTH} {k} {accept} {bound}) "
            "(Formula.shift specInv)", unlimited)}
{obligation("specStep", observer, "specHyp (Formula.shift specInv)", unlimited)}
{obligation("specGoal", observer,
            f"specHyp (pairGoal design names {WINDOW} {DEPTH} {k} {accept} {bound})", unlimited)}
{unlimited}def specCertificate : AxiPairCertificate design txMap certificate names where
  depth := {DEPTH}
  k := {k}
  accept := {accept}
  bound := {bound}
  window := {WINDOW}
  size := {size}
  depthPos := by decide
  kPos := by decide
  acceptPos := by decide
  boundPos := by decide
  inv := specInv
  names := by native_decide
  caches := by native_decide
  sameReset := by native_decide
  ready := by native_decide
  okObs := by native_decide
  regs := by native_decide
  safeInv := by native_decide
  safeEnv := by native_decide
  okLow := by native_decide
  okShift := by native_decide
  okHyp := by native_decide
  okGoal := by native_decide
  init := specInit
  step := specStep
  goal := specGoal

/-- The netlist text read back from `design.netlist.txt`, checked against
    `design.v`, refines the transport model on every admitted run. -/
theorem rtlRefines : check verilogText netlistText = true ∧
    ∃ N, parseNetlist netlistText = .ok N ∧ N.wf = true ∧ singleClock N {clock} = true ∧
      ∀ r : Run N, Admitted N "{reset_name}" "{source}" r → Refines N txMap pathValid r := by
  obtain ⟨_, N, _, _, hN, hwf, _⟩ := check_sound verilogChecked
  have hd : design = N := by simp [design, hN]
  subst hd
  exact ⟨verilogChecked, _, hN, hwf, oneClock, fun r adm =>
    certificate.rtl resetPort rfl sourcePorts pathValid r adm⟩

/-- On every run that meets the reset, source, answer and wait assumptions,
    the ports of the design checked against `design.v` meet `AxiPairs`. -/
theorem rtlSpec : check verilogText netlistText = true ∧
    ∃ N, parseNetlist netlistText = .ok N ∧ N.wf = true ∧ singleClock N {clock} = true ∧
      ∀ r : Run N, Admitted N "{reset_name}" "{source}" r → AxiSources r names {size} →
        AxiTargets r names → AxiWaits r names {k} →
        AxiPairs r names {WINDOW} {accept} {DEPTH * (bound + 1)} := by
  obtain ⟨_, N, _, _, hN, hwf, _⟩ := check_sound verilogChecked
  have hd : design = N := by simp [design, hN]
  subst hd
  exact ⟨verilogChecked, _, hN, hwf, oneClock, fun r adm src tgt waits =>
    specCertificate.holds r resetPort rfl sourcePorts adm src tgt waits⟩

#print axioms rtlRefines
#print axioms rtlSpec
"""


def pdr(model, work, limit):
    """Search an inductive invariant with `pdr`. Returns True when proved,
    False on a counterexample (written to `<model>.cex`), and raises when
    neither was found."""
    out = run([abc(), "-c", f"read_aiger {model.name}; pdr -d -T {limit}; "
               f"write_cex -n {model.stem}.cex"], cwd=work).stdout
    if "Property proved" in out:
        return True
    if "was asserted" in out:
        return False
    tail = out.strip().splitlines()[-1] if out.strip() else "no output"
    raise RuntimeError(f"pdr on {model} ended with neither proof nor counterexample: {tail}")


def search(netlist, mapping, source, work, name):
    """The refinement invariant. Returns clauses, or None on a counterexample."""
    model = work / f"{name}.aig"
    with open(work / f"{name}.refinement.json", "w") as f:
        json.dump(mapping, f)
    command = [sys.executable, TOOLS / "netlist_aig.py", netlist, work / f"{name}.refinement.json",
               source, model]
    checked(command)
    start = time.monotonic()
    if not pdr(model, work, 1200):
        names = checked(command + ["--explain", work / f"{name}.cex", "--trace",
                                   work / f"{name}.trace.json"]).split()
        return None, time.monotonic() - start, f"counterexample: {' '.join(names)}"
    elapsed = time.monotonic() - start
    out_json = work / f"{name}.clauses.json"
    checked([sys.executable, TOOLS / "netlist_aig.py", netlist, "--clauses",
             work / f"{name}_inv.pla", out_json])
    return json.loads(out_json.read_text()), elapsed, "proved"


def spec_search(netlist, refinement, source, target, safety, size, work):
    """The invariant of the port specification for ACCEPT and BOUND. A short
    bounded check runs first since most faults fail within a few edges.
    Returns (clauses or None on a counterexample, verdict, seconds)."""
    start = time.monotonic()
    (work / "spec.safety.json").write_text(json.dumps(safety))
    model = work / "spec.aig"
    spec = [sys.executable, TOOLS / "netlist_aig.py", netlist, refinement, source, model,
            "--spec", target, str(WAIT), str(BOUND), str(ACCEPT), str(WINDOW), str(size),
            str(DEPTH), work / "spec.safety.json"]
    ghosts = int(checked(spec).split()[-1])

    def broken(engine):
        """The parts of the specification that the counterexample breaks."""
        names = checked(spec + ["--explain", work / "spec.cex", "--trace",
                                work / "spec.trace.json"]).split()
        return f"counterexample ({engine}): {' '.join(names)}"
    bmc = run([abc(), "-c", f"read_aiger {model.name}; bmc3 -F 24 -T 120; write_cex -n spec.cex"],
              cwd=work).stdout
    if "was asserted" in bmc:
        return None, broken("bmc3"), time.monotonic() - start
    if not pdr(model, work, 2400):
        return None, broken("pdr"), time.monotonic() - start
    out_json = work / "spec.clauses.json"
    checked([sys.executable, TOOLS / "netlist_aig.py", netlist, "--clauses", work / "spec_inv.pla",
             out_json, "--ghosts", str(ghosts)])
    return json.loads(out_json.read_text()), "proved", time.monotonic() - start


def lean_check(work, lean, sat, source_text):
    (work / "Proof.lean").write_text(source_text)
    env = dict(os.environ, NOCLOOM_SAT_SOLVER=sat, NOCLOOM_SAT_DIR=str(work))
    start = time.monotonic()
    command = ["lake", "env", "lean", str(work / "Proof.lean")]
    log = work / "lean.log"
    with log.open("w") as stream, subprocess.Popen(
            command, cwd=lean, env=env, stdout=stream, stderr=subprocess.STDOUT) as proc:
        _, status, usage = os.wait4(proc.pid, 0)
        proc.returncode = os.waitstatus_to_exitcode(status)
    result = subprocess.CompletedProcess(command, proc.returncode, log.read_text())
    return result, time.monotonic() - start, usage.ru_maxrss


def obligations(output):
    return re.findall(r"OBLIGATION (\w+) variables=(\d+) clauses=(\d+) certificate=(\d+) "
                      r"bitblast_ms=(\d+) solver_ms=(\d+)", output)


def axioms(output, name):
    found = re.search(rf"'{name}' depends on axioms: \[([^\]]*)\]", output)
    if not found:
        raise RuntimeError(f"No axioms printed for {name}")
    return {a.strip() for a in found.group(1).split(",")}


def generate(cli, work, width, synchronous):
    base = Path(__file__).with_name("formal") / "axi4_read_refinement.yaml"
    config = base.read_text().replace("data_width: 32", f"data_width: {width}")
    config = config.replace("transport_word_bytes: 4", f"transport_word_bytes: {width // 8}")
    if synchronous:
        config = config.replace("language: verilog_2001",
                                "language: verilog_2001, register_reset: synchronous")
    work.mkdir(parents=True)
    (work / "config.yaml").write_text(config)
    gen = work / "generated"
    checked([cli, "generate", work / "config.yaml", "--out-dir", gen, "--refinement"])
    return gen


def prove(work, lean, sat, mapping, rtl_text, netlist_text, instance, clauses, spec, names):
    work.mkdir(parents=True, exist_ok=True)
    (work / "design.v").write_text(rtl_text)
    (work / "design.netlist.txt").write_text(netlist_text)
    source = proof_source(instance, mapping, clauses, spec, *names)
    return lean_check(work, lean, sat, source)


def accepted(result):
    return result.returncode == 0 and not re.search(r"\bwarning:", result.stdout, re.I) and \
        {r[0] for r in obligations(result.stdout)} == OBLIGATIONS


def fixture(cli, work, lean, sat, width, synchronous):
    gen = generate(cli, work, width, synchronous)
    mapping = json.loads(artifact(gen, "refinement.json").read_text())
    netlist_path, rtl_path = artifact(gen, "netlist.txt"), artifact(gen, "v")
    netlist_text, rtl_text = netlist_path.read_text(), rtl_path.read_text()
    source = f"nl_i_{mapping['initiator']}_"
    target = f"nl_t_{mapping['target']}_"
    size = (width // 8).bit_length() - 1
    names = (clock_port(netlist_text, mapping["reset"]), source, target, size)
    instance_path = work / "Transactions.lean"
    checked([sys.executable, TOOLS / "gen_instance.py", artifact(gen, "dependency.json"),
             "Transactions", instance_path, "--kernel"])
    instance = instance_path.read_text()
    spec = {"k": WAIT, "accept": ACCEPT, "bound": BOUND, "clauses": []}
    clauses, search_s, _ = search(netlist_path, mapping, source, work, "base")
    if clauses is None:
        raise RuntimeError("The invariant search found a counterexample on the generated design")
    spec_clauses, verdict, spec_s = spec_search(
        netlist_path, work / "base.refinement.json", source, target, clauses, size, work)
    if spec_clauses is None:
        raise RuntimeError(f"The port specification fails on the generated design: {verdict}")
    accept, bound = ACCEPT, BOUND
    spec["clauses"] = spec_clauses
    result, lean_s, peak = prove(work / "base", lean, sat, mapping, rtl_text, netlist_text,
                                 instance, clauses, spec, names)
    if not accepted(result):
        raise RuntimeError(result.stdout[-4000:])
    used = axioms(result.stdout, "rtlRefines") | axioms(result.stdout, "rtlSpec")
    if used - ALLOWED or "Lean.ofReduceBool" not in used:
        raise RuntimeError(f"Unexpected axioms {sorted(used)}")
    counts = {tag: sum(line.startswith(tag + " ") for line in netlist_text.splitlines())
              for tag in ("value", "state", "port")}
    summary = {"netlist_counts": counts, "design": f"axi{width}{'_sync' if synchronous else ''}",
               "clauses": len(clauses), "spec_clauses": len(spec_clauses), "wait": WAIT,
               "accept": accept, "open": bound, "depth": DEPTH,
               "answer": DEPTH * (bound + 1), "search_s": round(search_s, 2),
               "spec_search_s": round(spec_s, 2), "lean_s": round(lean_s, 2), "peak_kb": peak,
               "obligations": obligations(result.stdout), "axioms": sorted(used)}
    print(f"PASS {width}-bit design: {len(clauses)} + {len(spec_clauses)} invariant clauses, "
          f"at most {accept} consecutive stalled request edges, answer within {DEPTH * (bound + 1)} for waits up to {WAIT}, "
          f"search {search_s + spec_s:.1f} s, Lean {lean_s:.1f} s", flush=True)
    for name, text in (("verilog", rtl_text), ("netlist", netlist_text)):
        summary[name + "_sha256"] = hashlib.sha256(text.encode()).hexdigest()
    (work / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps(summary, sort_keys=True), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--width", type=int, required=True, choices=(32, 64))
    parser.add_argument("--cadical", required=True)
    args = parser.parse_args()
    print("CaDiCaL", version("cadical", args.cadical), flush=True)
    abc()
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="check-", dir=args.work.resolve()))
    lean = prepare_lean(work, require_sby=False)
    checked(["lake", "build", "+NetlistCheck.SymbolicPairs", "+NetlistCheck.Obligation"], lean)
    fixture(args.cli.resolve(), work / "design", lean, str(Path(shutil.which(args.cadical)).resolve()),
            args.width, args.width != 32)


if __name__ == "__main__":
    main()
