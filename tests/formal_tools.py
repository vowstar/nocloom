#!/usr/bin/env python3
"""Check the pinned versions of the open formal tools.

Lean must be the version in formal/lean/lean-toolchain and CaDiCaL must be 2.1: Lean 4.24
checks the LRAT proofs of CaDiCaL 2.1 and rejects those of 3.0. A missing tool, a failing
--version or another version fails. The optional --ric3 argument checks that rIC3 is 1.5.2.
"""
import argparse
import re
import shutil
import subprocess
import sys
from pathlib import Path

LEAN_TOOLCHAIN = Path(__file__).resolve().parent.parent / "formal" / "lean" / "lean-toolchain"
PINS = {"lean": r"version {lean},", "cadical": r"^2\.1\.\d+$", "rIC3": r"\b1\.5\.2\b"}


def version(tool, path):
    """The version line of a pinned tool, or exit with FAIL."""
    if not path or shutil.which(path) is None:
        sys.exit(f"FAIL {tool} is not found: {path}")
    result = subprocess.run([path, "--version"], stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True)
    text = result.stdout.strip()
    lean = LEAN_TOOLCHAIN.read_text().strip().rsplit(":v", 1)[-1]
    if result.returncode or not re.search(PINS[tool].format(lean=re.escape(lean)), text, re.M):
        sys.exit(f"FAIL {tool} at {path} is {text!r}, not the pinned version")
    return text.splitlines()[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lean", default="lean")
    parser.add_argument("--cadical", required=True)
    parser.add_argument("--ric3")
    args = parser.parse_args()
    for tool, path in (("lean", args.lean), ("cadical", args.cadical)):
        print(f"PASS {tool}: {version(tool, path)}")
    if args.ric3 is None:
        print("NOT CHECKED rIC3: NOCLOOM_RIC3 is not set")
    else:
        print(f"PASS rIC3: {version('rIC3', args.ric3)}")


if __name__ == "__main__":
    main()
