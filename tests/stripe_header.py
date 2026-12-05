#!/usr/bin/env python3
"""Compile and execute generated C headers for striped regions in C11 and C++20,
and confirm CLI IP-XACT rejection writes no files.
"""
import argparse
import shutil
import subprocess
import tempfile
from pathlib import Path


def make_yaml(name: str, addr_width: int, base: int, size: int, stripe_bytes: int, members: int) -> str:
    local_width = max(12, addr_width - (members.bit_length() - 1))
    lines = [
        "schema_version: 10",
        f"name: {name}",
        f"address_width: {addr_width}",
        "clock_domains:",
        "  - name: main",
        "    clock_port: aclk",
        "    reset_port: aresetn",
        "    gated: false",
        "reset_ports:",
        "  - name: aresetn",
        "initiators:",
        "  - name: cpu",
        "    clock_domain: main",
        "    protocol: axi4",
        "    data_width: 64",
        f"    address_width: {addr_width}",
        "    id_width: 4",
        "    len_width: 8",
        "    max_outstanding: 4",
        "targets:",
    ]
    for h in range(members):
        lines += [
            f"  - name: m{h}",
            "    clock_domain: main",
            "    protocol: axi4",
            "    data_width: 64",
            f"    address_width: {local_width}",
            "    id_width: 8",
            "    len_width: 8",
            "    attributes: amba",
        ]
    lines += [
        "address_stripes:",
        "  - name: dram",
        f"    base: '0x{base:x}'",
        f"    size: '0x{size:x}'",
        f"    stripe_bytes: {stripe_bytes}",
        "    members:",
    ]
    for h in range(members):
        lines += [
            f"      - target: m{h}",
            f"        local_address: '0x{h * 0x1000:x}'",
        ]
    lines += [
        "connectivity: all",
        "output: {backend: verilog, language: verilog_2001}",
    ]
    return "\n".join(lines) + "\n"


def check_case(cli: str, cc: str, cxx: str, work: Path, tag: str,
               addr_width: int, base: int, size: int, stripe_bytes: int, members: int) -> None:
    case_dir = work / tag
    case_dir.mkdir(parents=True, exist_ok=True)
    yaml_path = case_dir / f"{tag}.yaml"
    yaml_path.write_text(make_yaml(tag, addr_width, base, size, stripe_bytes, members), encoding="utf-8")

    out_dir = case_dir / "out"
    res = subprocess.run(
        [cli, "generate", str(yaml_path), "--out-dir", str(out_dir),
         "--address-table", "--c-header"],
        capture_output=True, text=True, check=False,
    )
    if res.returncode != 0:
        raise AssertionError(f"generate failed ({tag}):\n{res.stdout}\n{res.stderr}")

    prefix = f"NOCLOOM_{tag.upper()}_CPU_DRAM"
    header = f"nocloom_{tag}.cpu.addresses.h"
    driver = f"""#include "{header}"
#include <stdio.h>
#include <stdlib.h>

int main(void) {{
  unsigned long long base = (unsigned long long){prefix}_BASE;
  unsigned long long size = (unsigned long long){prefix}_SIZE;
  unsigned long long g = (unsigned long long){prefix}_STRIPE_BYTES;
  unsigned long long n = (unsigned long long){prefix}_MEMBERS;
  if (base != {base}ULL || size != {size}ULL || g != {stripe_bytes}ULL || n != {members}ULL) {{
    fprintf(stderr, "scalar mismatch\\n");
    return 1;
  }}
  unsigned long long stride = g * n;
  unsigned long long rounds = size / stride;
  unsigned long long r_samples[4];
  r_samples[0] = 0ULL;
  r_samples[1] = 1ULL;
  r_samples[2] = rounds / 2ULL;
  r_samples[3] = rounds - 1ULL;
  for (int ri = 0; ri < 4; ++ri) {{
    unsigned long long r = r_samples[ri];
    for (unsigned long long h = 0ULL; h < n; ++h) {{
      unsigned long long offs[3];
      offs[0] = 0ULL;
      offs[1] = g / 2ULL;
      offs[2] = g - 1ULL;
      for (int oi = 0; oi < 3; ++oi) {{
        unsigned long long o = offs[oi];
        unsigned long long addr = base + r * stride + h * g + o;
        unsigned long long want_local = r * g + o;
        unsigned long long got_m = {prefix}_MEMBER(addr);
        unsigned long long got_l = {prefix}_LOCAL(addr);
        unsigned long long got_g = {prefix}_GLOBAL(got_m, got_l);
        if (got_m != h || got_l != want_local || got_g != addr) {{
          fprintf(stderr, "mismatch at addr=0x%llx: m=%llu l=0x%llx g=0x%llx\\n",
                  addr, got_m, got_l, got_g);
          return 2;
        }}
      }}
    }}
  }}
  return 0;
}}
"""
    c_src = case_dir / "check.c"
    cpp_src = case_dir / "check.cpp"
    c_bin = case_dir / "check_c"
    cpp_bin = case_dir / "check_cpp"
    c_src.write_text(driver, encoding="utf-8")
    cpp_src.write_text(driver, encoding="utf-8")

    for compiler, std, src, binary in [
        (cc, "-std=c11", c_src, c_bin),
        (cxx, "-std=c++20", cpp_src, cpp_bin),
    ]:
        comp = subprocess.run(
            [compiler, std, "-Wall", "-Wextra", "-Wpedantic", "-Werror",
             f"-I{out_dir}", str(src), "-o", str(binary)],
            capture_output=True, text=True, check=False,
        )
        if comp.returncode != 0:
            raise AssertionError(f"compile failed ({compiler} {std}):\n{comp.stderr}")
        run = subprocess.run([str(binary)], capture_output=True, text=True, check=False)
        if run.returncode != 0:
            raise AssertionError(f"run failed ({compiler} {std}):\n{run.stderr}")


def check_ipxact_reject(cli: str, work: Path) -> None:
    case_dir = work / "ipxact"
    case_dir.mkdir(parents=True, exist_ok=True)
    yaml_path = case_dir / "stripe.yaml"
    yaml_path.write_text(make_yaml("stripe_ipx", 32, 0x80000000, 0x100000, 256, 4), encoding="utf-8")

    v = subprocess.run([cli, "validate", str(yaml_path), "--ipxact"],
                       capture_output=True, text=True, check=False)
    if v.returncode == 0 or "NCL_IPXACT_STRIPE" not in (v.stdout + v.stderr):
        raise AssertionError(f"expected NCL_IPXACT_STRIPE from validate --ipxact: {v.returncode} {v.stdout} {v.stderr}")

    out_dir = case_dir / "never_written"
    g = subprocess.run([cli, "generate", str(yaml_path), "--out-dir", str(out_dir), "--ipxact"],
                       capture_output=True, text=True, check=False)
    if g.returncode == 0 or "NCL_IPXACT_STRIPE" not in (g.stdout + g.stderr):
        raise AssertionError(f"expected NCL_IPXACT_STRIPE from generate --ipxact: {g.returncode} {g.stdout} {g.stderr}")
    if out_dir.exists() and any(out_dir.rglob("*")):
        raise AssertionError(f"generate --ipxact wrote files before rejecting: {list(out_dir.rglob('*'))}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True)
    parser.add_argument("--work", required=True)
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--c-compiler", required=True)
    args = parser.parse_args()
    work = Path(args.work).resolve()
    work.mkdir(parents=True, exist_ok=True)
    run_dir = Path(tempfile.mkdtemp(prefix="hdr_", dir=work))
    check_case(args.cli, args.c_compiler, args.compiler, run_dir,
               "stripe32", 32, 0x80000000, 0x1000000, 256, 4)
    check_case(args.cli, args.c_compiler, args.compiler, run_dir,
               "stripe48", 48, 0x200000000000, 0x100000000, 64, 8)
    check_ipxact_reject(args.cli, run_dir)
    assert not run_dir.is_symlink()
    assert run_dir.resolve() != work and run_dir.resolve().is_relative_to(work)
    shutil.rmtree(run_dir)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
