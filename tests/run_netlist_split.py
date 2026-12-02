#!/usr/bin/env python3
"""Split generated netlists by lowering step and check one step on its fragment alone.

For every definition: generate with --verify-manifest and without it (every file but the
bundle, the netlist and the manifest keeps its bytes), compare each manifest field with the
netlist (split_netlist.check_manifest), cut the netlist by the manifest's lowering steps (no
register outside a step) and check the cut with Lean's Cut.check. The first definition also
runs netlist_check on its Verilog and netlist, the boundary faults of the cut, and proves on
the fragment of one switch output (its arbiter and multiplexer) that at most one input is
ready, with two controls: a stale fragment against a changed netlist, and a ready that
ignores the selection. Last, it compares the manifests of the other round-trip designs, of
divided, enabled and gated clock domains and of separate paths that join with their netlists.
Lean, lake and CaDiCaL 2.1 are required. Writes only under --work.
"""
import argparse
import itertools
import json
import os
import re
import shutil
import sys
import tempfile
import time
from pathlib import Path

from formal_tools import version
from run_netlist_roundtrip import ALLOWED_AXIOMS, LEAN, designs, run
from run_read_refinement import artifact, checked, check_axioms
from sim_engine import copy_file, copy_tree

sys.path.insert(0, str(LEAN / "tools"))
from split_netlist import format_cut, fragment, partition, read_netlist

# The reflected SAT certificate and native_decide run compiled code.
REFLECTION_AXIOMS = ALLOWED_AXIOMS | {"Lean.ofReduceBool", "Lean.trustCompiler"}


def checked_cut(lean, netlist, cut):
    return run([lean / ".lake/build/bin/netlist_split", netlist, cut], lean)


def reject(lean, folder, netlist, labels, rows, name):
    path = folder / f"{name}.cut"
    path.write_text(format_cut(labels, rows))
    result = checked_cut(lean, netlist, path)
    if result.returncode != 1 or result.stdout.strip() != "FAIL component boundaries":
        raise RuntimeError(f"Expected rejection of {name}: {result.stdout}")


def same_outputs(plain, full):
    """Every file of the plain run, but the bundle, has the bytes of the manifest run."""
    names = {p.name for p in plain.iterdir()} - {next(plain.glob("*.bundle.json")).name}
    extra = {p.name for p in full.iterdir()} - names
    if not all(n.endswith((".bundle.json", ".netlist.txt", ".verify_manifest.json")) for n in extra):
        raise RuntimeError(f"Unexpected files with --verify-manifest: {sorted(extra)}")
    for name in sorted(names):
        if (plain / name).read_bytes() != (full / name).read_bytes():
            raise RuntimeError(f"{name} changes with --verify-manifest")


def boundary_faults(lean, folder, netlist, text, manifest, labels, rows):
    _, ops, _, states, _, _, _ = read_netlist(text)
    state = next(i for i in states if len(rows[i]) > 1)
    wire = next(i for i, row in enumerate(rows) if len(row) > 1 and ops[i] != "state")
    for name, i in (("missing-register-import", state), ("missing-wire-import", wire)):
        broken = rows.copy()
        broken[i] = broken[i][:-1]
        reject(lean, folder, netlist, labels, broken, name)
    broken = rows.copy()
    broken[state] = [len(labels), *rows[state][1:]]
    reject(lean, folder, netlist, labels, broken, "missing-owner")
    broken = rows.copy()
    broken[wire] = [*rows[wire], wire]
    reject(lean, folder, netlist, labels, broken, "spurious-wire-import")
    lines = text.splitlines()
    values = [i for i, line in enumerate(lines) if line.startswith("value ")]
    bit_not = ops.index("bit_not")
    row = values[bit_not]
    lines[row] = lines[row].rsplit(" ", 1)[0] + f" {bit_not}"
    loop = "\n".join(lines) + "\n"
    loop_path = folder / "cycle.netlist.txt"
    loop_path.write_text(loop)
    loop_labels, loop_rows, _ = partition(loop, manifest)
    reject(lean, folder, loop_path, loop_labels, loop_rows, "combinational-cycle")
    glue = json.loads(json.dumps(manifest))
    glue["parts"][glue["origins"][state]]["kind"] = "glue"
    try:
        partition(text, glue)
    except ValueError as error:
        if "belongs to no lowering step" not in str(error):
            raise
    else:
        raise RuntimeError("Expected rejection of a register outside every step")


EXCLUSIVE = """import NetlistCheck.Fragment
import NetlistCheck.Obligation
open NetlistCheck NetlistCheck.Symbolic

def frag : Fragment :=
  match parseFragment (include_str "{fragment}") with | .ok f => f | .error _ => default
def net : Netlist :=
  match parseNetlist (include_str "{netlist}") with | .ok n => n | .error _ => default
def goal : Formula := {goal}

#unsat_obligation exclusive_ready := obligationFrag frag [] (.const true) goal

theorem exclusive (e : Edge) : Formula.eval net e goal = true :=
  fragment_sound (G := 0) (fs := [.const true, goal]) (by native_decide) (by native_decide)
    (by simp) (by simp) exclusive_ready e (by simp [Observer.steps]) rfl

#print axioms exclusive
"""


def exclusive(lean, folder, netlist, frag, readies, name):
    """Prove in <name>.lean that at most one of the readies is high, from the fragment alone."""
    high = lambda i: f"(.literal (.is (.now {i}) 1))"
    goal = "(.const true)"
    for a, b in itertools.combinations(readies, 2):
        goal = f"(.gate .and {goal} (.not (.gate .and {high(a)} {high(b)})))"
    source = folder / f"{name}.lean"
    source.write_text(EXCLUSIVE.format(fragment=frag.name, netlist=netlist.name, goal=goal))
    return run(["lake", "env", "lean", source], lean)


def fragment_proof(lean, folder, netlist, text, manifest):
    switch = next(c["name"].rsplit("/in/", 1)[0] for c in manifest["channels"]
                  if "/in/" in c["name"] and c["name"].startswith("switch/")
                  and sum(d["name"].startswith(c["name"].rsplit("/in/", 1)[0] + "/in/")
                          for d in manifest["channels"]) > 1)
    steps = {switch + ":arbiter", switch + ":multiplexer"}
    parts = {i for i, p in enumerate(manifest["parts"]) if p["step"] in steps}
    values = [i for i, part in enumerate(manifest["origins"]) if part in parts]
    readies = [c["ready"] for c in manifest["channels"] if c["name"].startswith(switch + "/in/")]
    frag = folder / "exclusive.frag"
    frag.write_text(fragment(text, values))
    # The goal reads only values before the edge (no Sig.next), so it holds whatever the clocks
    # and clock gates of the netlist are. A goal over registers after the edge would need one
    # ungated clock (Symbolic.lean).
    _, ops, deps, _, _, _, _ = read_netlist(text)
    proved = exclusive(lean, folder, netlist, frag, readies, "exclusive")
    if proved.returncode or not re.search(r"OBLIGATION exclusive_ready ", proved.stdout):
        raise RuntimeError(f"Exclusive readies failed: {proved.stdout}")
    found = re.search(r"'exclusive' depends on axioms: \[([^\]]*)\]", proved.stdout)
    if not found or {a.strip() for a in found.group(1).split(",")} - REFLECTION_AXIOMS:
        raise RuntimeError(f"Unexpected axioms of exclusive: {proved.stdout}")
    print(f"{switch}: {len(readies)} readies exclusive on {len(values)} fragment values")
    # A ready that ignores the selection: the candidate's ready is the output's ready.
    rows = text.splitlines()
    numbered = [i for i, line in enumerate(rows) if line.startswith("value ")]
    alias, zero = deps[readies[0]]
    if ops[readies[0]] != "bit_or" or ops[alias] != "bit_and":
        raise RuntimeError("Expected a ready of AND(selected, ready) OR 0")
    _, sink = deps[alias]
    rows[numbered[readies[0]]] = f"value 1 bit_or {sink} {zero}"
    changed = folder / "unselected.netlist.txt"
    changed.write_text("\n".join(rows) + "\n")
    stale = exclusive(lean, folder, changed, frag, readies, "stale")
    if stale.returncode == 0 or "native_decide" not in stale.stdout:
        raise RuntimeError(f"Expected a stale fragment to be rejected: {stale.stdout}")
    fresh = folder / "unselected.frag"
    fresh.write_text(fragment(changed.read_text(), values))
    sat = exclusive(lean, folder, changed, fresh, readies, "unselected")
    if sat.returncode == 0 or "obligation exclusive_ready is satisfiable" not in sat.stdout:
        raise RuntimeError(f"Expected a satisfiable obligation: {sat.stdout}")


def fixture(cli, work, lean, definition, first):
    folder = work / definition.stem
    checked([cli, "generate", definition, "--verify-manifest", "--out-dir", folder])
    checked([cli, "generate", definition, "--out-dir", work / f"{definition.stem}.plain"])
    same_outputs(work / f"{definition.stem}.plain", folder)
    netlist = artifact(folder, "netlist.txt")
    manifest = json.loads(artifact(folder, "verify_manifest.json").read_text())
    text = netlist.read_text()
    labels, rows, registers = partition(text, manifest)
    cut = folder / "accepted.cut"
    cut.write_text(format_cut(labels, rows))
    result = checked_cut(lean, netlist, cut)
    if result.returncode or not result.stdout.startswith("PASS "):
        raise RuntimeError(f"Cut failed for {definition.stem}: {result.stdout}")
    print(f"{definition.stem}: {result.stdout.strip()}, {registers} registers in steps")
    if first:
        # The fragment proof reads this netlist; the netlist check ties it to the Verilog text.
        verilog = folder / (manifest["module"] + ".v")
        printed = run([lean / ".lake/build/bin/netlist_check", verilog, netlist], lean)
        if printed.returncode or "PASS" not in printed.stdout:
            raise RuntimeError(f"Netlist check failed for {verilog.name}: {printed.stdout}")
        boundary_faults(lean, folder, netlist, text, manifest, labels, rows)
        fragment_proof(lean, folder, netlist, text, manifest)


# Separate read and write paths that join on a shared link: the read path enters the link.
MIXED_PATHS = {
    "schema_version": 10, "name": "rw_mix", "address_width": 32,
    "reset_ports": [{"name": "reset_n"}], "test_ports": [{"name": "test"}],
    "clock_domains": [{"name": "main", "clock_port": "clk", "reset_port": "reset_n",
                       "test_port": "test"}],
    "initiators": [{"name": "cpu", "clock_domain": "main", "protocol": "axi4", "data_width": 32,
                    "id_width": 4, "len_width": 8, "max_outstanding": 4}],
    "targets": [{"name": "ram", "clock_domain": "main", "protocol": "axi4", "data_width": 32,
                 "id_width": 4, "len_width": 8, "max_outstanding": 4, "attributes": "amba",
                 "mappings": [{"base": "0x0", "size": "0x10000"}]}],
    "topology": {
        "request": {"nodes": [{"name": "n0", "clock_domain": "main", "read_write": "separate"},
                              {"name": "n1", "clock_domain": "main", "read_write": "shared"}],
                    "links": [{"from": "n0", "to": "n1", "read_write": "shared"}],
                    "entries": [{"endpoint": "cpu", "node": "n0"}],
                    "exits": [{"endpoint": "ram", "node": "n1"}]},
        "response": {"nodes": [{"name": "n1", "clock_domain": "main", "read_write": "shared"},
                               {"name": "n0", "clock_domain": "main", "read_write": "separate"}],
                     "links": [{"from": "n1", "to": "n0", "read_write": "separate"}],
                     "entries": [{"endpoint": "ram", "node": "n1"}],
                     "exits": [{"endpoint": "cpu", "node": "n0"}]}},
    "connectivity": "all", "output": {"backend": "verilog", "language": "verilog_2001"}}


def manifests(cli, work):
    """Compare the manifest with the netlist of every round-trip design, the divided, enabled and
    gated clock domains of the clocked graph tests, separate paths that join, and pipes of a
    marker source."""
    sys.path.insert(0, str(Path(__file__).resolve().parent / "verif"))
    from verif.cases.graph_clocked import divided_config, gated_config
    from clock_parent_chain import definition as chain
    folder = work / "manifests"
    examples = Path(__file__).resolve().parent.parent / "examples"
    cases = [case for case in designs(folder) if case[1].parent != examples]
    divided = chain((2, 2), False)
    divided = divided[0] if isinstance(divided, tuple) else divided
    divided["topology"]["request"]["links"][1]["pipeline"] = {"slice": "full"}
    for name, config in (("divided", divided_config()["dut"]["config"]),
                         ("gated", gated_config()["dut"]["config"]),
                         ("divided_chain_pipe", divided), ("mixed_paths", MIXED_PATHS)):
        path = folder / "definitions" / f"{name}.yaml"
        path.write_text(json.dumps(config, indent=1))
        cases.append((name, path))
    # A marker source with an issue pipe, and with a packets pipe: fields after the fragment.
    qos = (examples / "axi4_qos_profiles.yaml").read_text()
    marker = qos.index("}\n", qos.index("  - {name: s1,"))
    for name, pipes in (("marker_issue", "{issue: true}"),
                        ("marker_packets", "{packets: {slice: forward}}")):
        path = folder / "definitions" / f"{name}.yaml"
        path.write_text(qos[:marker] + f", pipes: {pipes}" + qos[marker:])
        cases.append((name, path))
    for name, path in cases:
        out = folder / name
        checked([cli, "generate", path, "--verify-manifest", "--out-dir", out])
        partition(artifact(out, "netlist.txt").read_text(),
                  json.loads(artifact(out, "verify_manifest.json").read_text()))
    print(f"PASS {len(cases)} manifests of the round-trip and clock designs")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--cadical", required=True)
    parser.add_argument("definitions", type=Path, nargs="+")
    args = parser.parse_args()
    if shutil.which("lake") is None:
        sys.exit("FAIL lake is not on PATH")
    solver = version("cadical", args.cadical)
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="split-", dir=args.work.resolve()))
    lean = work / "lean"
    lean.mkdir()
    for name in ("GenericNoC", "NetlistCheck"):
        copy_tree(LEAN / name, lean / name)
    for name in ("lakefile.lean", "lake-manifest.json", "lean-toolchain", "GenericNoC.lean"):
        copy_file(LEAN / name, lean / name, stat=True)
    start = time.monotonic()
    version("lean", "lean")
    checked(["lake", "build", "netlist_split", "netlist_check", "+NetlistCheck.Fragment",
             "+NetlistCheck.Obligation",
             "+GenericNoC.QueueComposition"], lean)
    probe = lean / "CutAxioms.lean"
    names = {"NetlistCheck.Split." + name for name in
             ("cut_sound", "compose_values", "compose_updates", "compose_edge")}
    names |= {"NetlistCheck.Symbolic.fragment_sound", "GenericNoC.QueueComposition.Chain.sound"}
    probe.write_text("import NetlistCheck.Split\nimport NetlistCheck.Fragment\n"
                     "import GenericNoC.QueueComposition\n" +
                     "".join(f"#print axioms {name}\n" for name in sorted(names)) + """
open GenericNoC.QueueComposition

example : Edge 2 [2, 1] [1, 3] (some 3) (some 2) :=
  (Chain.connect (up := 1) (down := 1) (wire := some 1)
    (show Edge 1 [1] [3] (some 3) (some 1) from ⟨by decide, by decide, rfl⟩)
    (Chain.connect (up := 1) (down := 0) (wire := some 2)
      (show Edge 1 [2] [1] (some 1) (some 2) from ⟨by decide, by decide, rfl⟩)
      (Chain.direct (some 2)))).sound

example : ¬ Edge 2 [2, 1] [1, 3] (some 3) (some 1) := by simp [Edge]
example : ¬ Edge 1 [2, 1] [1, 3] (some 3) (some 2) := by simp [Edge]
""")
    check_axioms(checked(["lake", "env", "lean", probe], lean), names)
    definitions = list(dict.fromkeys(p.resolve() for d in args.definitions
                                     for p in (sorted(d.glob("*.yaml")) if d.is_dir() else [d])))
    os.environ["NOCLOOM_SAT_SOLVER"] = str(Path(shutil.which(args.cadical)).resolve())
    os.environ["NOCLOOM_SAT_DIR"] = str(work)
    for i, definition in enumerate(definitions):
        fixture(args.cli.resolve(), work, lean, definition, first=i == 0)
    manifests(args.cli.resolve(), work)
    print(f"PASS {len(definitions)} lowering step cuts, CaDiCaL {solver} "
          f"({time.monotonic() - start:.1f} s) in {work}")


if __name__ == "__main__":
    main()
