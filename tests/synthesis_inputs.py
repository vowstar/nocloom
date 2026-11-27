"""Check the synthesis inputs of generated networks with Yosys.

The bundle lists the synthesis sources. Yosys keeps the hierarchy of the synchronizer, clock gate
and link parity keep modules and the registers of the preserve list. The check then names each
register cell <register>_reg[<bit>] and requires that every register of the preserve list keeps
all of its bits, that every synchronizer stage is a cell, and that every cell list of the CDC
constraints names a cell of the netlist. The preserve list must hold every gray pointer of the map
and every single register that the CDC constraints name.
"""

import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile
import time

KEPT_MODULES = ("nocloom_synchronizer", "nocloom_clock_gate", "_nocloom_parity_keep")
STORAGE = ("$_DFF", "$_SDFF", "$_DLATCH", "$_ALDFF", "$_SR_")
START = time.monotonic()

# Two switches and one link in each direction. Link parity puts parity keep buffers on the links.
PARITY_NETWORK = """schema_version: 10
name: parity_keep
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains:
  - {name: main, clock_port: clk_main, reset_port: reset_n, test_port: test,
     parity_error_port: parity_error}
initiators: [{name: cpu, clock_domain: main, protocol: apb4, data_width: 32}]
targets:
  - {name: regs, clock_domain: main, protocol: apb4, data_width: 32, attributes: amba,
     mappings: [{base: "0x0", size: "0x1000"}]}
transport: {link_parity: {header: true, payload: true}}
topology:
  request:
    nodes: [{name: a}, {name: b}]
    links: [{from: a, to: b}]
    entries: [{endpoint: cpu, node: a}]
    exits: [{endpoint: regs, node: b}]
  response:
    nodes: [{name: a}, {name: b}]
    links: [{from: a, to: b}]
    entries: [{endpoint: regs, node: a}]
    exits: [{endpoint: cpu, node: b}]
connectivity: all
output: {backend: verilog, language: verilog_2001}
"""


def step(name):
    """Name the next check and the seconds so far on standard output, so a slow run shows where."""
    print(f"step {name} at {time.monotonic() - START:.1f} s", flush=True)


def generate(cli, definition, out, *flags):
    """Generate one network and return its bundle, its files by role and its map."""
    run = subprocess.run([cli, "generate", str(definition), "--out-dir", str(out), *flags],
                         capture_output=True, text=True, timeout=120, check=False,
                         stdin=subprocess.DEVNULL)
    assert run.returncode == 0, run.stderr
    path, = out.glob("*.bundle.json")
    bundle = json.loads(path.read_text())
    roles = {}
    for entry in bundle["files"]:
        roles.setdefault(entry["role"], []).append(out / entry["path"])
    for name in bundle["synthesis_sources"]:
        assert (out / name).is_file(), name
    return {"top": bundle["top"], "directory": out, "sources": bundle["synthesis_sources"],
            "roles": roles, "map": json.loads(roles["interface_map"][0].read_text())}


def preserve_list(path):
    """The synchronizer instances and the register names of the preserve list."""
    instances, registers = [], []
    for line in path.read_text().splitlines():
        words = line.split()
        if len(words) == 2 and words[0] == "instance":
            instances.append(words[1])
        elif len(words) == 2 and words[0] == "register" and words[1].endswith("_reg*"):
            registers.append(words[1][:-len("_reg*")])
        else:
            assert not words or words[0].startswith("#"), f"unknown preserve entry: {line}"
    return instances, registers


def synthesize(yosys, design, registers, work):
    """Map to generic gates with the wrapper hierarchy and the listed registers kept."""
    work.mkdir()
    sources = " ".join(f'"{design["directory"] / name}"' for name in design["sources"])
    lines = [f"read_verilog -defer {sources}", f"hierarchy -check -top {design['top']}",
             "setattr -set keep_hierarchy 1 " + " ".join(f"t:*{m}*" for m in KEPT_MODULES),
             "proc"]
    lines += [f"setattr -set keep 1 w:{name} %ci:+[Q] c:* %i" for name in registers]
    lines += ["flatten", f"synth -top {design['top']}", f'write_json "{work / "netlist.json"}"']
    (work / "synth.ys").write_text("\n".join(lines) + "\n")
    # Yosys 0.67 waits on a terminal stdin in yosys-abc, so no Yosys call inherits stdin.
    subprocess.run([yosys, "-q", str(work / "synth.ys")], check=True, timeout=600,
                   stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL)
    return json.loads((work / "netlist.json").read_text())


def register_names(module, wanted):
    """Name each storage cell after the register bit it drives. A wanted name wins."""
    by_bit = {}
    for name, net in module["netnames"].items():
        if net.get("hide_name") or net.get("upto"):
            continue
        rank = (name not in wanted, name in module["ports"], name)
        for index, bit in enumerate(net["bits"]):
            if isinstance(bit, int) and (bit not in by_bit or rank < by_bit[bit][0]):
                suffix = f"[{index + net.get('offset', 0)}]" if len(net["bits"]) > 1 else ""
                by_bit[bit] = (rank, name, f"{name}_reg{suffix}")
    renames, registers = {}, {}
    for old, cell in sorted(module["cells"].items()):
        bit = cell["connections"].get("Q", [None])[0]
        if cell["type"].startswith(STORAGE) and bit in by_bit:
            _, register, new = by_bit[bit]
            assert new not in renames.values(), f"two cells take the name {new}"
            renames[old] = new
            registers.setdefault(register, []).append(new)
    return renames, registers


def cell_names(netlist, top, wanted):
    """Names of the top cells and of the cells of kept instances, and the cells of each register."""
    modules = netlist["modules"]
    renames, registers = register_names(modules[top], wanted)
    names = set()
    for name, cell in modules[top]["cells"].items():
        names.add(renames.get(name, name))
        if cell["type"] in modules:
            inner = register_names(modules[cell["type"]], set())[0]
            names.update(f"{name}/{inner.get(c, c)}" for c in modules[cell["type"]]["cells"])
    return names, registers, renames


def matches(pattern, names):
    expression = re.compile(".*".join(map(re.escape, pattern.split("*"))))
    return [name for name in names if expression.fullmatch(name)]


def check_parity_keep(cli, yosys, work):
    """Synthesis keeps every link parity keep buffer as an instance."""
    definition = work / "parity.yaml"
    definition.write_text(PARITY_NETWORK)
    design = generate(cli, definition, work / "parity")
    assert "_nocloom_parity_keep.v" in design["sources"], design["sources"]
    rtl = (design["directory"] / f"{design['top']}.v").read_text()
    instances = len(re.findall(r"^\s*_nocloom_parity_keep\b", rtl, re.M))
    assert instances > 0
    top = synthesize(yosys, design, [], work / "parity-synthesis")["modules"][design["top"]]
    kept = [cell for cell in top["cells"].values() if "_nocloom_parity_keep" in cell["type"]]
    assert len(kept) == instances, (len(kept), instances)


def check_crossings(cli, yosys, example, work):
    """Preserved registers, synchronizer stages and the cells of the CDC constraints."""
    design = generate(cli, example, work / "crossing", "--cdc-constraints")
    instances, preserved = preserve_list(design["roles"]["cdc_preserve_list"][0])
    assert instances and preserved
    cdc = design["map"]["network"]["cdc"]
    rtl = {record["value"]: record["rtl"] for record in cdc["registers"] if "rtl" in record}
    pointers = {rtl[obligation["source"]] for cut in cdc["cuts"]
                for obligation in cut["obligations"] if obligation["kind"] == "gray_count_skew"}
    assert pointers and not pointers - set(preserved), sorted(pointers - set(preserved))
    netlist = synthesize(yosys, design, preserved, work / "synthesis")
    top = netlist["modules"][design["top"]]
    names, registers, renames = cell_names(netlist, design["top"], set(preserved))
    for name in preserved:
        assert len(registers.get(name, [])) == len(top["netnames"][name]["bits"]), name
        assert len(matches(name + "_reg*", names)) == len(top["netnames"][name]["bits"]), name
    listed = {cell for name in preserved for cell in registers[name]}
    kept = {renames.get(name) for name, cell in top["cells"].items()
            if cell.get("attributes", {}).get("keep")}
    assert kept == listed, (sorted(kept - listed)[:3], sorted(listed - kept)[:3])
    for instance in instances:
        assert instance in names and f"{instance}/stage_reg[0]" in names, instance
    for record in design["map"]["network"].get("cdc", {}).get("registers", []):
        if "synchronizer" in record:
            stage = record["synchronizer"]["stage"]
            for instance in record["synchronizer"]["instances"]:
                assert f"{instance}/stage_reg[{stage}]" in names, (instance, stage)
    sdc = design["roles"]["cdc_constraints"][0].read_text()
    lists = re.findall(r"-from \[get_cells \{([^}]+)\}\]", sdc)
    assert lists
    single = {patterns[:-len("_reg*")] for patterns in lists
              if " " not in patterns and patterns.endswith("_reg*")}
    assert single and not single - set(preserved), sorted(single - set(preserved))
    for patterns in lists:
        assert any(matches(pattern, names) for pattern in patterns.split()), patterns[:80]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True)
    parser.add_argument("--source", required=True)
    parser.add_argument("--yosys", required=True)
    parser.add_argument("--work", required=True)
    args = parser.parse_args()
    root = Path(args.work).resolve()
    root.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="nocloom-synthesis-inputs-", dir=root))
    step("parity keep buffers")
    check_parity_keep(args.cli, args.yosys, work)
    step("crossings")
    check_crossings(args.cli, args.yosys, Path(args.source) / "examples/apb_domains.yaml", work)
    step("done")


if __name__ == "__main__":
    main()
