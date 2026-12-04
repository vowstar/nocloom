#!/usr/bin/env python3
"""Prove read completion order and source-local ID delivery on a generated network."""
import argparse
import json
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from formal_tools import version
from rtl_mutants import append_state, append_value, set_driver, set_value_line
from run_read_refinement import artifact, checked, prepare_lean
from run_rtl_proof import ALLOWED, TOOLS, axioms, clause_defs, lean_check, obligations

sys.path.insert(0, str(TOOLS))
from read_id_certificate import clauses
from read_id_model import ReadCircuit, face, id_storage, search_model
from split_netlist import check_manifest


def term(value):
    if isinstance(value, dict):
        return "{ " + ", ".join(f"{k} := {term(v)}" for k, v in value.items()) + " }"
    if isinstance(value, list):
        return "[" + ", ".join(map(term, value)) + "]"
    return str(value).lower() if isinstance(value, bool) else str(value)


def id_path(path):
    if path == "address":
        return ".address"
    if path[0] == "saved":
        return f"(.saved {path[1]})"
    return f"(.mux {path[1]} {id_path(path[2])} {id_path(path[3])})"


def proof(c, f, storage, base, ghosts, inv):
    regs, writes, out = storage
    clock, = {s[2] for s in c.states}
    # Check the identity of every endpoint signal by name on the parsed netlist.
    bindings = ", ".join(f'("{name}", {v})' for name, v in c.ports_by_name.items())
    return f'''import NetlistCheck.Check
import NetlistCheck.PortRead
import NetlistCheck.Obligation
open NetlistCheck NetlistCheck.Symbolic
set_option maxRecDepth 10000
set_option maxHeartbeats 0
def rtl := include_str "design.v"
def text := include_str "design.netlist.txt"
def design : Netlist := (parseNetlist text).toOption.get!
def ports : List (String × Nat) := [{bindings}]
def portBindings := ports.all fun (name, v) => signalValue design name == some v
def face : PortReadFace := {term(f)}
def ids : ReadIdStorage := ⟨{term(regs)}, [{", ".join(map(id_path, writes))}], {id_path(out)}, {base}⟩
def obs := face.pipe.observer ++ (face.more ++ ids.observer face.pipe)
{clause_defs("readClauses", inv)}
def invariant := andF (clauseFormula readClauses) (ids.relation face.pipe)
def initial := andF (lowF face.rst) (ghostsClearF {ghosts})
def hypothesis := andF invariant (andF (highF face.rst) face.env)
set_option Elab.async false in
#unsat_obligation readInit := obligation design obs initial (Formula.shift invariant)
set_option Elab.async false in
#unsat_obligation readStep := obligation design obs hypothesis (Formula.shift invariant)
set_option Elab.async false in
#unsat_obligation readGoal := obligation design obs hypothesis face.pipe.goal

theorem checkedRead : check rtl text = true ∧ portBindings = true ∧
    singleClock design {clock} = true ∧ ∀ r : Run design,
      Started r obs face.rst face.env → face.Spec r := by
  have wf : design.wf = true := by native_decide
  have ok : obs.ok design {ghosts} = true := by native_decide
  have cert : PartProof design obs {ghosts} face.rst invariant face.env face.pipe.goal :=
    {{ ready := by native_decide
      regs := by native_decide
      wf := wf
      init := obligation_sound wf ok (by native_decide) (by native_decide) readInit
      step := obligation_sound wf ok (by native_decide) (by native_decide) readStep
      safe := obligation_sound wf ok (by native_decide) (by native_decide) readGoal }}
  exact ⟨by native_decide, by native_decide, by native_decide,
    fun r s => face.pipe.spec r cert (by native_decide) s⟩
#print axioms checkedRead
'''


def search(c, ports, storage, work, ric3, expected, fault=None):
    start = time.monotonic()
    model, cert = work / "order.aig", work / "order.cert.aag"
    base, ghosts = search_model(c, ports, storage, model, fault=fault)
    res = subprocess.run([ric3, "-e", "ic3", model, cert], capture_output=True, text=True, cwd=work)
    (work / "ric3.log").write_text(res.stdout + res.stderr)
    status, code = ("UNSAT", 20) if expected else ("SAT", 10)
    if res.returncode != code or status not in res.stdout.splitlines() or not cert.is_file():
        raise RuntimeError(f"expected {status} with a certificate in {work}: {res.stdout[-600:]}")
    print(f"{status} {work.name} in {time.monotonic()-start:.2f} s", flush=True)
    if expected:
        # The source ARID payload latches were tied to zero in the order search.
        unused = range(3, ports["target"]["base"])
        inv = clauses(cert, c, ghosts, unused)
        return base, ghosts, inv


def wrong_polarity(inv, c):
    """Flip one physical latch interpretation whose clause is tight at reset."""
    for clause in inv:
        satisfied = [(v, bit) for v, bit, pos in clause
                     if (bool((c.init[v] >> bit) & 1) if v != "g" else False) == pos]
        if len(satisfied) == 1 and satisfied[0][0] != "g":
            target = satisfied[0]
            return [[[v, b, not pos if (v, b) == target else pos] for v, b, pos in row]
                    for row in inv]
    raise ValueError("no reset-sensitive physical latch in certificate")


def replay_fault(c, sources, folder, lean, fault):
    """Replay the rIC3 witness on the netlist and check its actual AXI transfers."""
    lines = (folder / "order.cert.aag").read_text().splitlines()
    if lines[:2] != ["1", "b0"] or lines[-1] != "." or set(lines[2]) - {"0", "x"}:
        raise ValueError("invalid safety counterexample")
    rows = []
    for word in lines[3:-1]:
        if len(word) != len(c.aig.inputs) or set(word) - {"0", "1", "x"}:
            raise ValueError("invalid counterexample input frame")
        bits = dict(zip(c.aig.inputs, word))
        frame = []
        for p, literals in c.port_bits.items():
            value = sum((bits[lit] == "1") << i for i, lit in enumerate(literals))
            if c.ports[p][2] == "reset_n":
                value = 1  # The search begins in the state after the reset edge.
            if value:
                frame.append(f"({p}, {value})")
        rows.append("[" + ", ".join(frame) + "]")
    f = face(c, sources)
    check = ('last.failed.contains "wrong_id"' if fault == "wrong_rid" else
             '(count "ar" == 1 && count "r" == 2 && last.failed.contains "r")')
    path = folder / "Replay.lean"
    path.write_text(f'''import NetlistCheck.PortRead
import NetlistCheck.SymbolicReplay
open NetlistCheck NetlistCheck.Symbolic
set_option maxRecDepth 10000
def design := (parseNetlist (include_str "design.netlist.txt")).toOption.get!
def face : PortReadFace := {term(face(c, sources, named=True))}
def p := face.pipe
def inputs : List (List (Nat × Nat)) := [{", ".join(rows)}]
def absent (p : Formula) : Formula := .not p
def idEvents (name : String) (fire : Formula) (v : Nat) :=
  (List.range (2 ^ (design.width v))).map fun k =>
    (name ++ toString k, absent (andF fire (.literal (.is (.now v) k))))
def goals := [("ar", absent p.pushF), ("r", absent p.popF), ("port", p.goal),
  ("wrong_id", impF (andF p.loadF (ghostF 0))
      (sameF (bitsOf (p.queue.width 0) (p.outField 0)) (p.head 0)))] ++
  idEvents "ARID=" p.pushF (p.inField 0) ++ idEvents "RID=" p.popF (p.outField 0)
def edges := replay design face.observer {f["flag"]+1}
  (andF (highF face.rst) face.env) goals inputs
def count (event : String) := (edges.filter fun e => e.failed.contains event).length
example : (edges.length == inputs.length + 1 && edges.all (·.system) &&
    (edges.drop 1).all (·.assumed) && edges.getLast?.any (fun last =>
      last.failed.contains "port" && {check})) = true := by native_decide
#eval edges.map fun e => (e.edge, e.failed)
''')
    result = checked(["lake", "env", "lean", path], lean)
    (folder / "replay.log").write_text(result)
    print(f"{fault} Lean replay {result.strip()}", flush=True)


def controls(work, manifest, c, f, rtl, netlist, lean, ric3, sources):
    port = c.ports_by_name
    out = port["nl_i_s0_rid"]
    w, op, (sel, yes, no) = c.values[out]
    if op != "select":
        raise ValueError("expected the mux of the saved and staged IDs")
    mutations = {"wrong_rid": set_value_line(rtl, netlist, out, w, f"select {sel} {no} {yes}",
                            f"(nl_internal_v{sel} ? nl_internal_v{no} : nl_internal_v{yes})")}
    # Repeat a genuine final transfer on the following edge.
    pipe = f["pipe"]
    valid, ready, last = pipe["outValid"], pipe["outReady"], pipe["popAlso"][0]
    def combine(r, n, op, a, b):
        symbol = {"bit_and": "&", "bit_or": "|"}[op]
        return append_value(r, n, 1, f"{op} {a} {b}", f"(nl_internal_v{a} {symbol} nl_internal_v{b})")
    r, n, fire = combine(rtl, netlist, "bit_and", valid, ready)
    r, n, final = combine(r, n, "bit_and", fire, last)
    clock, = {state[2] for state in c.states}
    r, n, repeat = append_state(r, n, 1, final, 0, clock, c.reset)
    for suffix, value in (("rvalid", valid), ("rlast", last)):
        r, n, driver = combine(r, n, "bit_or", value, repeat)
        r, n = set_driver(r, n, "nl_i_s0_" + suffix, driver)
    mutations["duplicate_response"] = r, n
    for name, (r, n) in mutations.items():
        folder = work / name
        folder.mkdir()
        (folder / "design.v").write_text(r)
        path = folder / "design.netlist.txt"
        path.write_text(n)
        test = folder / "Binding.lean"
        test.write_text('import NetlistCheck.Check\nopen NetlistCheck\n'
                        'example : check (include_str "design.v") (include_str "design.netlist.txt")'
                        ' = true := by native_decide\n')
        checked(["lake", "env", "lean", test], lean)
        faulty = ReadCircuit(path, manifest)
        # Re-read the actual drivers at the affected output ports.
        for p, v in faulty.drivers:
            faulty.ports_by_name[faulty.ports[p][2]] = v
        pf = face(faulty, sources)
        search(faulty, pf, id_storage(faulty, pf["pipe"]), folder, ric3, False, fault=name)
        replay_fault(faulty, sources, folder, lean, name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--sources", type=int, choices=(1, 2), required=True)
    parser.add_argument("--cadical", required=True)
    parser.add_argument("--ric3", required=True)
    args = parser.parse_args()
    for tool, path in (("rIC3", args.ric3), ("cadical", args.cadical)):
        print(tool, version(tool, path), flush=True)
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="read-", dir=args.work.resolve()))
    config = (Path(__file__).with_name("formal") / "axi4_read_refinement.yaml").read_text()
    if args.sources == 2:
        src, = (line for line in config.splitlines() if "{name: s0," in line)
        config = config.replace(src, src + "\n" + src.replace("name: s0,", "name: s1,"))
    (work / "config.yaml").write_text(config)
    gen = work / "generated"
    checked([args.cli.resolve(), "generate", work / "config.yaml", "--out-dir", gen, "--verify-manifest"])
    netlist = artifact(gen, "netlist.txt").read_text()
    rtl = artifact(gen, "v").read_text()
    path = work / "design.netlist.txt"
    path.write_text(netlist)
    (work / "design.v").write_text(rtl)
    manifest = json.loads(artifact(gen, "verify_manifest.json").read_text())
    check_manifest(netlist, manifest)
    c = ReadCircuit(path, manifest)
    f = face(c, args.sources)
    storage = id_storage(c, f["pipe"])
    count = manifest["signals"]["burst_service/t0/r.count"]
    owner = manifest["parts"][manifest["origins"][count]]
    if owner["step"] != "target/t0:component/burst_service/t0" or count not in owner["registers"]:
        raise ValueError("target read count is not a burst-service register")
    # Each index refers to the actual AIG latch order, including reset complementation.
    latch_map = [[i, v, b, reset] for i, (v, b, reset) in enumerate(c.latch_bits)]
    (work / "latch-map.json").write_text(json.dumps({"count": count, "latches": latch_map}) + "\n")
    base, ghosts, inv = search(c, f, storage, work, args.ric3, True)
    named = face(c, args.sources, named=True)
    print(f"local ID registers {storage[0]}, outlet count {manifest['signals']['burst_service/t0/r.count']}, "
          f"{len(inv)} invariant clauses", flush=True)
    lean = prepare_lean(work, require_sby=False)
    checked(["lake", "build", "+NetlistCheck.PortRead", "+NetlistCheck.Obligation",
             "+NetlistCheck.SymbolicReplay"], lean)
    sat = str(Path(shutil.which(args.cadical)).resolve())
    result, secs, rss = lean_check(work, lean, sat, proof(c, named, storage, base, ghosts, inv))
    if result.returncode or "warning:" in result.stdout or axioms(result.stdout, "checkedRead") - ALLOWED:
        raise RuntimeError(result.stdout[-3500:])
    if {r[0] for r in obligations(result.stdout)} != {"readInit", "readStep", "readGoal"}:
        raise RuntimeError("missing Lean read obligation")
    print(f"PASS {args.sources}x1 Lean {secs:.2f} s, peak {rss} KiB\n{result.stdout}", flush=True)
    if args.sources == 1:
        fault = work / "polarity"
        fault.mkdir()
        (fault / "design.netlist.txt").write_text(netlist)
        (fault / "design.v").write_text(rtl)
        text = proof(c, named, storage, base, ghosts, wrong_polarity(inv, c))
        result, _, _ = lean_check(fault, lean, sat, text.split("set_option Elab.async false in\n"
                                   "#unsat_obligation readStep")[0])
        if not result.returncode or "obligation readInit is satisfiable" not in result.stdout:
            raise RuntimeError("incorrect latch polarity did not refute the initial obligation")
        controls(work, manifest, c, f, rtl, netlist, lean, args.ric3, args.sources)
        print("PASS rejected incorrect latch polarity, wrong RID and duplicate final response")


if __name__ == "__main__":
    main()
