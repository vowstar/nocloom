"""Prove the generated atomic ALU RTL matches IHI 0022 Table A6.6 in Lean 4.

Emits the actual Verilog-2001 module for nocloom_atomic_alu, translates every
wire declaration and continuous assignment into Lean 4 BitVec definitions, and
proves equivalence to an independent Table A6.6 specification using bv_decide.

bv_decide needs CaDiCaL version 2. CaDiCaL 3 adds new variables to its proofs
(bounded variable addition), and the checker of Lean 4.24.0 rejects such a proof.
"""

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ALLOWED_AXIOMS = frozenset({
    "propext",
    "Classical.choice",
    "Quot.sound",
    "Lean.ofReduceBool",
    "Lean.trustCompiler",
})


def sat_solver(lean_bin):
    """Return (path, None) for a CaDiCaL 2 that Lean 4.24.0 can check, or (None, reason)."""
    named = os.environ.get("NOCLOOM_SAT_SOLVER")
    if named:
        candidates = [named]
    else:
        candidates = [str(Path(os.path.realpath(lean_bin)).parent / "cadical")]
        on_path = shutil.which("cadical")
        if on_path and on_path not in candidates:
            candidates.append(on_path)
    seen = []
    for path in candidates:
        if not os.access(path, os.X_OK):
            seen.append(f"{path}: not an executable file")
            continue
        try:
            probe = subprocess.run([path, "--version"], stdout=subprocess.PIPE,
                                   stderr=subprocess.DEVNULL, text=True, timeout=60)
        except (OSError, subprocess.TimeoutExpired) as error:
            seen.append(f"{path}: {error}")
            continue
        version = probe.stdout.strip()
        if probe.returncode == 0 and re.fullmatch(r"2\.\d+\.\d+\w*", version):
            return str(Path(path).resolve()), None
        seen.append(f"{path}: version {version or 'unknown'}")
    if named:
        return None, f"NOCLOOM_SAT_SOLVER is not CaDiCaL 2 ({'; '.join(seen)})"
    return None, f"no CaDiCaL 2 found ({'; '.join(seen)}); set NOCLOOM_SAT_SOLVER"


def parse_alu_verilog(text):
    """Parse NocLoom's combinational SSA Verilog-2001 subset strictly."""
    inputs = {}
    outputs = {}
    wires = {}
    assigns = []
    in_ports = False

    for lineno, raw in enumerate(text.splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("//") or line.startswith("`"):
            continue
        if line.startswith("module "):
            in_ports = True
            continue
        if line == ");":
            in_ports = False
            continue
        if line == "endmodule":
            continue
        if in_ports:
            m = re.fullmatch(r"(input|output)\s+wire\s+(?:\[(\d+):0\]\s+)?(\w+),?", line)
            if not m:
                raise ValueError(f"Line {lineno}: unexpected port decl: {line}")
            direction, hi, name = m.groups()
            width = int(hi) + 1 if hi is not None else 1
            if direction == "input":
                inputs[name] = width
            else:
                outputs[name] = width
            continue
        m = re.fullmatch(r"wire\s+(?:\[(\d+):0\]\s+)?(\w+);", line)
        if m:
            hi, name = m.groups()
            wires[name] = int(hi) + 1 if hi is not None else 1
            continue
        m = re.fullmatch(r"assign\s+(\w+)\s*=\s*(.+);", line)
        if m:
            assigns.append((m.group(1), m.group(2).strip(), lineno))
            continue
        raise ValueError(f"Line {lineno}: unsupported Verilog construct: {line}")

    return inputs, outputs, wires, assigns


def translate_atom(expr):
    """Translate a Verilog identifier, bit-slice, or sized decimal literal."""
    m = re.fullmatch(r"(\d+)'d(\d+)", expr)
    if m:
        return f"BitVec.ofNat {m.group(1)} {m.group(2)}"
    m = re.fullmatch(r"(\w+)\[(\d+):(\d+)\]", expr)
    if m:
        name, hi, lo = m.group(1), int(m.group(2)), int(m.group(3))
        return f"(BitVec.extractLsb' {lo} {hi - lo + 1} {name})"
    if re.fullmatch(r"\w+", expr):
        return expr
    raise ValueError(f"Unsupported atom: {expr}")


def translate_rhs(rhs, lineno):
    """Translate one RHS expression from NocLoom's SSA Verilog subset to Lean BitVec."""
    m = re.fullmatch(r"\(~(\w+)\)", rhs)
    if m:
        return f"(~~~{m.group(1)})"
    m = re.fullmatch(r"\((\w+)\s+\?\s+(\w+)\s+:\s+(\w+)\)", rhs)
    if m:
        return f"(if {m.group(1)} == 1#1 then {m.group(2)} else {m.group(3)})"
    m = re.fullmatch(r"\((\w+)\s+([&|^<=-]|==)\s+(\w+)\)", rhs)
    if m:
        a, op, b = m.groups()
        if op == "&":
            return f"({a} &&& {b})"
        if op == "|":
            return f"({a} ||| {b})"
        if op == "^":
            return f"({a} ^^^ {b})"
        if op == "-":
            return f"({a} - {b})"
        if op == "<":
            return f"(if BitVec.ult {a} {b} then 1#1 else 0#1)"
        if op == "==":
            return f"(if {a} == {b} then 1#1 else 0#1)"
        raise ValueError(f"Line {lineno}: unsupported binary op {op}")
    m = re.fullmatch(r"\{([^,{}]+),\s*([^,{}]+)\}", rhs)
    if m:
        return f"({translate_atom(m.group(1).strip())} ++ {translate_atom(m.group(2).strip())})"
    return translate_atom(rhs)


def generate_lean_proof(verilog_text):
    """Emit a self-contained Lean 4 file proving rtlAlu == specAlu via bv_decide."""
    inputs, outputs, wires, assigns = parse_alu_verilog(verilog_text)
    expected_in = {
        "nl_clk": 1, "nl_reset_n": 1, "nl_op4": 4, "nl_be": 1, "nl_op_size": 3,
        "nl_old_lo": 64, "nl_old_hi": 64, "nl_arg_lo0": 64, "nl_arg_lo1": 64,
        "nl_arg_hi0": 64, "nl_arg_hi1": 64,
    }
    expected_out = {"nl_result_lo": 64, "nl_result_hi": 64, "nl_do_write": 1}
    if inputs != expected_in:
        raise ValueError(f"Input mismatch: got {inputs}, expected {expected_in}")
    if outputs != expected_out:
        raise ValueError(f"Output mismatch: got {outputs}, expected {expected_out}")

    widths = {**inputs, **outputs, **wires}
    body_lines = [
        "  let nl_clk : BitVec 1 := 0#1",
        "  let nl_reset_n : BitVec 1 := 1#1",
    ]
    for lhs, rhs, lineno in assigns:
        w = widths[lhs]
        lean_rhs = translate_rhs(rhs, lineno)
        body_lines.append(f"  let {lhs} : BitVec {w} := {lean_rhs}")
    body_lines.append("  nl_result_lo ++ nl_result_hi ++ nl_do_write")
    rtl_body = "\n".join(body_lines)

    return f"""import Std.Tactic.BVDecide

set_option maxRecDepth 4096
set_option linter.unusedVariables false

namespace NocLoomAtomicAlu

-- Direct 1-to-1 translation of generated nocloom_atomic_alu Verilog-2001.
-- Packs (nl_result_lo, nl_result_hi, nl_do_write) as a 129-bit vector.
def rtlAlu (nl_op4 : BitVec 4) (nl_be : BitVec 1) (nl_op_size : BitVec 3)
    (nl_old_lo nl_old_hi nl_arg_lo0 nl_arg_lo1 nl_arg_hi0 nl_arg_hi1 : BitVec 64)
    : BitVec 129 :=
{rtl_body}

-- Independent ARM IHI 0022 Table A6.6 / A6.4 specification on exact operand widths.
def bswap16 (x : BitVec 16) : BitVec 16 :=
  (BitVec.extractLsb' 0 8 x) ++ (BitVec.extractLsb' 8 8 x)

def bswap32 (x : BitVec 32) : BitVec 32 :=
  (BitVec.extractLsb' 0 8 x) ++ (BitVec.extractLsb' 8 8 x) ++
  (BitVec.extractLsb' 16 8 x) ++ (BitVec.extractLsb' 24 8 x)

def bswap64 (x : BitVec 64) : BitVec 64 :=
  (BitVec.extractLsb' 0 8 x) ++ (BitVec.extractLsb' 8 8 x) ++
  (BitVec.extractLsb' 16 8 x) ++ (BitVec.extractLsb' 24 8 x) ++
  (BitVec.extractLsb' 32 8 x) ++ (BitVec.extractLsb' 40 8 x) ++
  (BitVec.extractLsb' 48 8 x) ++ (BitVec.extractLsb' 56 8 x)

-- Internal AtomicOp encoding (src/core/atomic.hpp) vs ARM IHI 0022 Table A6.6 / A6.9:
--   1=Add (000), 2=Set (011), 3=Clr (001), 4=Eor (010),
--   5=Umin (111), 6=Umax (110), 7=Smin (101), 8=Smax (100),
--   9=Swap, 10=CompareLow, 11=CompareHigh.
def arithOp {{w : Nat}} (op4 : BitVec 4) (a b : BitVec w) : BitVec w :=
  if op4 == 1#4 then a + b
  else if op4 == 5#4 then if BitVec.ult b a then b else a
  else if op4 == 6#4 then if BitVec.ult a b then b else a
  else if op4 == 7#4 then if BitVec.slt b a then b else a
  else if op4 == 8#4 then if BitVec.slt a b then b else a
  else 0#w

def bitOrSwap {{w : Nat}} (op4 : BitVec 4) (a b : BitVec w) : BitVec w :=
  if op4 == 2#4 then a ||| b
  else if op4 == 3#4 then a &&& (~~~b)
  else if op4 == 4#4 then a ^^^ b
  else if op4 == 9#4 then b
  else 0#w

def specArith (op4 : BitVec 4) (be : BitVec 1) (sz : BitVec 3) (old_lo arg_lo : BitVec 64) : BitVec 64 :=
  if sz == 0#3 then
    let a := BitVec.extractLsb' 0 8 old_lo
    let b := BitVec.extractLsb' 0 8 arg_lo
    0#56 ++ arithOp op4 a b
  else if sz == 1#3 then
    let a0 := BitVec.extractLsb' 0 16 old_lo
    let b0 := BitVec.extractLsb' 0 16 arg_lo
    let a := if be == 1#1 then bswap16 a0 else a0
    let b := if be == 1#1 then bswap16 b0 else b0
    let r := arithOp op4 a b
    0#48 ++ (if be == 1#1 then bswap16 r else r)
  else if sz == 2#3 then
    let a0 := BitVec.extractLsb' 0 32 old_lo
    let b0 := BitVec.extractLsb' 0 32 arg_lo
    let a := if be == 1#1 then bswap32 a0 else a0
    let b := if be == 1#1 then bswap32 b0 else b0
    let r := arithOp op4 a b
    0#32 ++ (if be == 1#1 then bswap32 r else r)
  else
    let a := if be == 1#1 then bswap64 old_lo else old_lo
    let b := if be == 1#1 then bswap64 arg_lo else arg_lo
    let r := arithOp op4 a b
    if be == 1#1 then bswap64 r else r

def specBitOrSwap (op4 : BitVec 4) (sz : BitVec 3) (old_lo arg_lo : BitVec 64) : BitVec 64 :=
  if sz == 0#3 then
    0#56 ++ bitOrSwap op4 (BitVec.extractLsb' 0 8 old_lo) (BitVec.extractLsb' 0 8 arg_lo)
  else if sz == 1#3 then
    0#48 ++ bitOrSwap op4 (BitVec.extractLsb' 0 16 old_lo) (BitVec.extractLsb' 0 16 arg_lo)
  else if sz == 2#3 then
    0#32 ++ bitOrSwap op4 (BitVec.extractLsb' 0 32 old_lo) (BitVec.extractLsb' 0 32 arg_lo)
  else
    bitOrSwap op4 old_lo arg_lo

def specCmpMatch (sz : BitVec 3) (old_lo old_hi cmp_lo cmp_hi : BitVec 64) : BitVec 1 :=
  let eq :=
    if sz == 0#3 then BitVec.extractLsb' 0 8 old_lo == BitVec.extractLsb' 0 8 cmp_lo
    else if sz == 1#3 then BitVec.extractLsb' 0 16 old_lo == BitVec.extractLsb' 0 16 cmp_lo
    else if sz == 2#3 then BitVec.extractLsb' 0 32 old_lo == BitVec.extractLsb' 0 32 cmp_lo
    else if sz == 3#3 then old_lo == cmp_lo
    else old_lo == cmp_lo && old_hi == cmp_hi
  if eq then 1#1 else 0#1

-- Prove every Table A6.6 operation for all operand values, sizes, and endiannesses.
theorem alu_add_correct (be : BitVec 1) (sz : BitVec 3)
    (old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 : BitVec 64)
    (hsz : sz == 0#3 || sz == 1#3 || sz == 2#3 || sz == 3#3) :
    rtlAlu 1#4 be sz old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 =
      (specArith 1#4 be sz old_lo arg_lo0) ++ 0#64 ++ 1#1 := by
  unfold rtlAlu specArith arithOp bswap16 bswap32 bswap64
  bv_decide

theorem alu_set_correct (be : BitVec 1) (sz : BitVec 3)
    (old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 : BitVec 64)
    (hsz : sz == 0#3 || sz == 1#3 || sz == 2#3 || sz == 3#3) :
    rtlAlu 2#4 be sz old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 =
      (specBitOrSwap 2#4 sz old_lo arg_lo0) ++ 0#64 ++ 1#1 := by
  unfold rtlAlu specBitOrSwap bitOrSwap
  bv_decide

theorem alu_clr_correct (be : BitVec 1) (sz : BitVec 3)
    (old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 : BitVec 64)
    (hsz : sz == 0#3 || sz == 1#3 || sz == 2#3 || sz == 3#3) :
    rtlAlu 3#4 be sz old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 =
      (specBitOrSwap 3#4 sz old_lo arg_lo0) ++ 0#64 ++ 1#1 := by
  unfold rtlAlu specBitOrSwap bitOrSwap
  bv_decide

theorem alu_eor_correct (be : BitVec 1) (sz : BitVec 3)
    (old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 : BitVec 64)
    (hsz : sz == 0#3 || sz == 1#3 || sz == 2#3 || sz == 3#3) :
    rtlAlu 4#4 be sz old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 =
      (specBitOrSwap 4#4 sz old_lo arg_lo0) ++ 0#64 ++ 1#1 := by
  unfold rtlAlu specBitOrSwap bitOrSwap
  bv_decide

theorem alu_umin_correct (be : BitVec 1) (sz : BitVec 3)
    (old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 : BitVec 64)
    (hsz : sz == 0#3 || sz == 1#3 || sz == 2#3 || sz == 3#3) :
    rtlAlu 5#4 be sz old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 =
      (specArith 5#4 be sz old_lo arg_lo0) ++ 0#64 ++ 1#1 := by
  unfold rtlAlu specArith arithOp bswap16 bswap32 bswap64
  bv_decide

theorem alu_umax_correct (be : BitVec 1) (sz : BitVec 3)
    (old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 : BitVec 64)
    (hsz : sz == 0#3 || sz == 1#3 || sz == 2#3 || sz == 3#3) :
    rtlAlu 6#4 be sz old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 =
      (specArith 6#4 be sz old_lo arg_lo0) ++ 0#64 ++ 1#1 := by
  unfold rtlAlu specArith arithOp bswap16 bswap32 bswap64
  bv_decide

theorem alu_smin_correct (be : BitVec 1) (sz : BitVec 3)
    (old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 : BitVec 64)
    (hsz : sz == 0#3 || sz == 1#3 || sz == 2#3 || sz == 3#3) :
    rtlAlu 7#4 be sz old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 =
      (specArith 7#4 be sz old_lo arg_lo0) ++ 0#64 ++ 1#1 := by
  unfold rtlAlu specArith arithOp bswap16 bswap32 bswap64
  bv_decide

theorem alu_smax_correct (be : BitVec 1) (sz : BitVec 3)
    (old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 : BitVec 64)
    (hsz : sz == 0#3 || sz == 1#3 || sz == 2#3 || sz == 3#3) :
    rtlAlu 8#4 be sz old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 =
      (specArith 8#4 be sz old_lo arg_lo0) ++ 0#64 ++ 1#1 := by
  unfold rtlAlu specArith arithOp bswap16 bswap32 bswap64
  bv_decide

theorem alu_swap_correct (be : BitVec 1) (sz : BitVec 3)
    (old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 : BitVec 64)
    (hsz : sz == 0#3 || sz == 1#3 || sz == 2#3 || sz == 3#3) :
    rtlAlu 9#4 be sz old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 =
      (specBitOrSwap 9#4 sz old_lo arg_lo0) ++ 0#64 ++ 1#1 := by
  unfold rtlAlu specBitOrSwap bitOrSwap
  bv_decide

theorem alu_compare_low_correct (be : BitVec 1) (sz : BitVec 3)
    (old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 : BitVec 64)
    (hsz : sz == 0#3 || sz == 1#3 || sz == 2#3 || sz == 3#3 || sz == 4#3) :
    rtlAlu 10#4 be sz old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 =
      arg_hi0 ++ arg_hi1 ++ (specCmpMatch sz old_lo old_hi arg_lo0 arg_lo1) := by
  unfold rtlAlu specCmpMatch
  bv_decide

theorem alu_compare_high_correct (be : BitVec 1) (sz : BitVec 3)
    (old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 : BitVec 64)
    (hsz : sz == 0#3 || sz == 1#3 || sz == 2#3 || sz == 3#3 || sz == 4#3) :
    rtlAlu 11#4 be sz old_lo old_hi arg_lo0 arg_lo1 arg_hi0 arg_hi1 =
      arg_lo0 ++ arg_lo1 ++ (specCmpMatch sz old_lo old_hi arg_hi0 arg_hi1) := by
  unfold rtlAlu specCmpMatch
  bv_decide

#print axioms alu_add_correct
#print axioms alu_clr_correct
#print axioms alu_eor_correct
#print axioms alu_set_correct
#print axioms alu_smax_correct
#print axioms alu_smin_correct
#print axioms alu_umax_correct
#print axioms alu_umin_correct
#print axioms alu_swap_correct
#print axioms alu_compare_low_correct
#print axioms alu_compare_high_correct

end NocLoomAtomicAlu
"""


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--fixture", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()

    lean_bin = shutil.which("lean")
    if lean_bin is None:
        print("FAIL: lean is not on PATH")
        return 1
    # The tools first, so that a missing one leaves no work directory.
    solver, reason = sat_solver(lean_bin)
    if solver is None:
        print(f"FAIL: {reason}")
        return 1

    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="lean-alu-", dir=args.work)).resolve()
    subprocess.run([str(args.fixture.resolve()), str(work), "alu"], check=True, timeout=60)
    verilog_text = (work / "network.v").read_text(encoding="utf-8")
    lean_src = generate_lean_proof(verilog_text)
    lean_path = work / "AtomicAluProof.lean"
    lean_path.write_text(lean_src, encoding="utf-8")

    # Lean takes the solver from this option. Without it Lean would take any cadical next to
    # lean or on PATH, and a distribution can install CaDiCaL 3 there.
    print(f"SAT solver: {solver}")
    proc = subprocess.run(
        [lean_bin, "-D", f"sat.solver={solver}", str(lean_path)],
        cwd=work,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        timeout=300,
    )
    print(proc.stdout)
    if proc.returncode != 0:
        print(f"FAIL: lean exited with {proc.returncode} (work: {work})")
        return 1

    expected_theorems = {
        "NocLoomAtomicAlu.alu_add_correct",
        "NocLoomAtomicAlu.alu_clr_correct",
        "NocLoomAtomicAlu.alu_eor_correct",
        "NocLoomAtomicAlu.alu_set_correct",
        "NocLoomAtomicAlu.alu_smax_correct",
        "NocLoomAtomicAlu.alu_smin_correct",
        "NocLoomAtomicAlu.alu_umax_correct",
        "NocLoomAtomicAlu.alu_umin_correct",
        "NocLoomAtomicAlu.alu_swap_correct",
        "NocLoomAtomicAlu.alu_compare_low_correct",
        "NocLoomAtomicAlu.alu_compare_high_correct",
    }
    seen = set()
    for match in re.finditer(r"'([^']+)' depends on axioms: \[([^\]]*)\]", proc.stdout):
        thm = match.group(1)
        axioms = {a.strip() for a in match.group(2).split(",") if a.strip()}
        extra = axioms - ALLOWED_AXIOMS
        if extra:
            print(f"FAIL: {thm} depends on unexpected axioms: {sorted(extra)}")
            return 1
        seen.add(thm)
    for match in re.finditer(r"'([^']+)' does not depend on any axioms", proc.stdout):
        seen.add(match.group(1))
    missing = expected_theorems - seen
    if missing:
        print(f"FAIL: missing axiom check output for {sorted(missing)}")
        return 1

    print(f"ATOMIC_ALU_LEAN_PASS ({len(expected_theorems)} theorems proven via bv_decide)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
