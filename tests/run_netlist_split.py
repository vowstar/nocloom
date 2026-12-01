#!/usr/bin/env python3
"""Check component cuts of generated netlists and reject boundary faults."""
import argparse
import json
import shutil
import sys
import tempfile
import time
from pathlib import Path

from run_netlist_roundtrip import LEAN, run
from run_read_refinement import artifact, checked, check_axioms
from sim_engine import copy_file, copy_tree

sys.path.insert(0, str(LEAN / "tools"))
from split_netlist import format_cut, partition, read_netlist


def checked_cut(lean, netlist, cut):
    return run(["lake", "env", "lean", "--run", "NetlistCheck/SplitMain.lean", netlist, cut], lean)


def reject(lean, folder, netlist, labels, rows, name):
    path = folder / f"{name}.cut"
    path.write_text(format_cut(labels, rows))
    result = checked_cut(lean, netlist, path)
    if result.returncode != 1 or result.stdout.strip() != "FAIL component boundaries":
        raise RuntimeError(f"Expected rejection of {name}: {result.stdout}")


def fixture(cli, work, lean, definition, faults):
    folder = work / definition.stem
    checked([cli, "generate", definition, "--netlist", "--out-dir", folder])
    netlist = artifact(folder, "netlist.txt")
    mapping = json.loads(artifact(folder, "map.json").read_text())
    text = netlist.read_text()
    labels, rows, registers, named = partition(text, mapping)
    cut = folder / "accepted.cut"
    cut.write_text(format_cut(labels, rows))
    result = checked_cut(lean, netlist, cut)
    if result.returncode or not result.stdout.startswith("PASS ") or named == 0:
        raise RuntimeError(f"Cut failed for {definition.stem}: {result.stdout}")
    print(f"{definition.stem}: {result.stdout.strip()}, {named}/{registers} mapped registers")
    if faults:
        _, ops, _, states, _ = read_netlist(text)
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
        loop_labels, loop_rows, _, _ = partition(loop, mapping)
        reject(lean, folder, loop_path, loop_labels, loop_rows, "combinational-cycle")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("definitions", type=Path, nargs="+")
    args = parser.parse_args()
    for tool in ("lean", "lake"):
        if shutil.which(tool) is None:
            sys.exit(f"FAIL {tool} is not on PATH")
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="split-", dir=args.work.resolve()))
    lean = work / "lean"
    lean.mkdir()
    copy_tree(LEAN / "NetlistCheck", lean / "NetlistCheck")
    (lean / "GenericNoC").mkdir()
    copy_file(LEAN / "GenericNoC/QueueComposition.lean", lean / "GenericNoC", stat=True)
    for name in ("lakefile.lean", "lake-manifest.json", "lean-toolchain"):
        copy_file(LEAN / name, lean / name, stat=True)
    start = time.monotonic()
    pinned = (lean / "lean-toolchain").read_text().strip().rsplit(":v", 1)[-1]
    if f"version {pinned}," not in checked(["lean", "--version"], lean):
        raise RuntimeError(f"Expected Lean {pinned}")
    checked(["lake", "build", "+NetlistCheck.Split", "+NetlistCheck.NetlistText",
             "+GenericNoC.QueueComposition"], lean)
    probe = lean / "CutAxioms.lean"
    names = {"NetlistCheck.Split." + name for name in
             ("cut_sound", "compose_values", "compose_updates", "compose_edge")}
    names.add("GenericNoC.QueueComposition.Chain.sound")
    probe.write_text("import NetlistCheck.Split\nimport GenericNoC.QueueComposition\n" +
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
    for i, definition in enumerate(args.definitions):
        fixture(args.cli.resolve(), work, lean, definition.resolve(), faults=i == 0)
    print(f"PASS component cuts ({time.monotonic() - start:.1f} s) in {work}")


if __name__ == "__main__":
    main()
