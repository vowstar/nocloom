"""Log bank target on the APB network: the bench, then one run per fault.

The fixture builds a network from a YAML definition with one target serving the error logger's
register bank. The unmodified netlist must pass; each designated fault of the fault build
(selection zero passes too) must fail on a check that names it.

  python3 tests/verif/log_bank_target.py --fixture FIXTURE --bench sv/nlv_log_bank_tb.sv
          --work DIR [--sim ENGINE] [--sim-config JSON]

Exit code: 0 every run met its expectation, 1 a run did not, 2 infrastructure error.
"""

import argparse
import json
import subprocess
import sys
import tempfile
import traceback
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent))
sys.dont_write_bytecode = True

import sim_engine  # noqa: E402
from nlverif import faults as fl  # noqa: E402

KEY = "burst_service/log_csr/"


def replace(at, **with_):
    return dict(component="network", op="replace", at={"binding": KEY + at}, **{"with": with_})


def definition(sources, data_target, pipes):
    source_names = [f"m{k}" for k in range(sources)]
    names = source_names + (["data"] if data_target else [])
    text = ["schema_version: 10", "name: log_bank", "address_width: 32",
            "reset_ports: [{name: reset_n}]", "test_ports: [{name: test}]",
            "clock_domains: [{name: main, clock_port: clk, reset_port: reset_n, test_port: test}]",
            "initiators:"]
    for name in names:
        default = ", default_target: log_csr" if name in source_names else ""
        text.append(f"  - {{name: {name}, clock_domain: main, protocol: apb4, data_width: 32{default}}}")
    text += ["targets:",
             "  - {name: log_csr, clock_domain: main, protocol: apb4, data_width: 32, "
             "address_width: 20, attributes: amba, mappings: [{base: '0x100000', size: '0x100000'}]}"]
    if data_target:
        text.append("  - {name: ram, clock_domain: main, protocol: apb4, data_width: 32, "
                    "address_width: 16, attributes: amba, mappings: [{base: '0x0', size: '0x1000'}]}")
    if pipes:
        nodes = ", ".join(["{name: q}"] + [f"{{name: l{k}}}" for k in range(sources)])
        links = ", ".join(f"{{from: l{k}, to: q, pipeline: {{slice: forward}}}}" for k in range(sources))
        text += ["topology:", "  request:", f"    nodes: [{nodes}]", f"    links: [{links}]",
                 "    entries:"]
        text += [f"      - {{endpoint: m{k}, node: l{k}}}" for k in range(sources)]
        text += ["    exits:", "      - {endpoint: log_csr, node: q}", "  response:",
                 "    nodes: [{name: p}]", "    links: []", "    entries:",
                 "      - {endpoint: log_csr, node: p}", "    exits:"]
        text += [f"      - {{endpoint: m{k}, node: p}}" for k in range(sources)]
    text.append("connectivity:")
    text += [f"  {n}: [log_csr]" for n in source_names]
    if data_target:
        text.append("  data: [ram]")
    text.append("output: {backend: verilog, language: verilog_2001}")
    return "\n".join(text) + "\n"


# Each configuration: its network, bench define and the faults with the checks that may name them.
CONFIGS = [
    dict(label="single", define="SINGLE", yaml=definition(1, True, False), faults=[
        # The frame of a write leaves a cycle late. A read is its header alone and leaves its face
        # with it.
        dict(id="serial_late", expect=("write_beats",),
             **replace("bus.serving", op="BitAnd", args=[
                 {"self": True},
                 {"op": "BitOr", "args": [
                     {"delay": {"self": True}},
                     {"op": "BitNot", "args": [{"select": {"binding": KEY + "offer_write"}}]}]}])),
        # The header of a read leaves a cycle after its word has left the face: the frame is lost.
        dict(id="header_late", expect=("timeout",),
             **replace("bus.serving", op="BitAnd", args=[{"self": True},
                                                         {"delay": {"self": True}}])),
        # The window receives the bank's acknowledgement one cycle late.
        dict(id="answer_late", expect=("read_beats", "write_beats"),
             **replace("bank/response.offer", delay={"self": True})),
        # A write ends at its header.
        dict(id="write_short", expect=("timeout", "write_stored", "write_beats"),
             **replace("bus.at_last", select={"binding": KEY + "bus.at_header"})),
        # A frame leaves for an address outside every bank.
        dict(id="outside_inside", expect=("outside_beats", "outside_error"),
             **replace("bus.inside", const=1)),
        # An address outside every bank answers without an error.
        dict(id="outside_no_error", expect=("outside_error",),
             **replace("bus.failed", select={"binding": KEY + "bus.missed"})),
        dict(id="read_bytes_low", expect=("read_value",),
             **replace("bus.read_word", op="BitAnd", args=[{"self": True}, {"const": 0xff}])),
        dict(id="miss_at_bank", expect=("miss_beats", "miss_error"),
             **replace("bus.miss", const=0)),
    ]),
    dict(label="two_sources", define="TWO", yaml=definition(2, False, True), faults=[
        # Every answer goes to the second source, whoever asked.
        dict(id="owner_fixed", expect=("timeout", "owner_data"), **replace("bus.source", const=1)),
    ]),
]


def offsets(artifacts):
    """The bank's size, the offsets of its words and the bits of its fields, from the map."""
    network = json.loads(next(artifacts.glob("*.map.json")).read_text())
    bank = network["definition"]["log_registers"]["log_csr"]
    fields = {r["name"]: r for r in bank["registers"]}
    words = dict(ID="layout", STATE="record_held", ADDRESS="record_address_low",
                 EXTENT="record_bytes")
    bits = dict(LAYOUT="layout", ALARM_ENABLE="alarm_enable", WAIT_WHEN_FULL="wait_when_full")
    # The two rw bits share the word of the status bits.
    assert all(fields[name]["offset"] == fields["record_held"]["offset"]
               for name in ("alarm_enable", "wait_when_full"))
    lines = [f"`define BANK_BYTES {bank['bank_bytes']}\n"]
    lines += [f"`define OFFSET_{k} {fields[v]['offset']}\n" for k, v in words.items()]
    lines += [f"`define {k}_lsb {fields[v]['lsb']}\n" for k, v in bits.items()]
    return "".join(lines)


def run(work, args):
    results = dict(schema=1, case="log_bank_target", runs=[], work=str(work))
    good = True
    for config in CONFIGS:
        root = work / config["label"]
        gen = root / "gen"
        root.mkdir()
        (root / "network.yaml").write_text(config["yaml"])
        spec = root / "faults.spec.json"
        spec.write_text(json.dumps(dict(faults=[{k: v for k, v in f.items() if k != "expect"}
                                                for f in config["faults"]])) + "\n")
        subprocess.run([args.fixture, "log_bank_network", str(gen), "--param",
                        f"config={root / 'network.yaml'}", "--param", "log_bank=log_csr",
                        "--param", f"artifacts={root / 'artifacts'}",
                        "--faults", str(spec)], check=True)
        bench = (f"`define {config['define']}\n" + offsets(root / "artifacts")
                 + Path(args.bench).read_text())
        cells = (gen / "cells.v").read_text() if (gen / "cells.v").exists() else ""
        plain = root / "plain"
        plain.mkdir()
        (plain / "tb.sv").write_text(bench)
        (plain / "dut.v").write_text((gen / "network.v").read_text() + cells)
        faulted = root / "faulted"
        faulted.mkdir()
        (faulted / "tb.sv").write_text(bench)
        components = json.loads((gen / "ports.json").read_text())
        (faulted / "dut.v").write_text(
            (gen / "faulted.v").read_text() + cells
            + fl.wrapper(components, json.loads((gen / "faults.json").read_text())))

        def compile_(where):
            return sim_engine.Simulation(where, "dut.v", engine=args.sim, config=args.sim_config,
                                       compile_timeout=300, run_timeout=120)

        def judge(sim, name, options, expect):
            result = sim.run(options)
            failed = sorted({line.split()[1] for line in result.stdout.splitlines()
                             if line.startswith("CHECK_FAIL ")})
            if expect is None:
                ok = result.returncode == 0 and not failed
            else:
                ok = result.returncode != 0 and bool(set(failed) & set(expect))
            results["runs"].append(dict(run=name, ok=ok, failed=failed[:12],
                                        exit=result.returncode))
            print(f"{name}: {'OK' if ok else 'BAD'} failed={failed[:6]}")
            return ok

        label = config["label"]
        good &= judge(compile_(plain), f"{label}/baseline", (), None)
        sim = compile_(faulted)
        results["engine"] = sim.engine
        good &= judge(sim, f"{label}/fault_build_selection_0", ("+NLV_FAULT=0",), None)
        for k, fault in enumerate(config["faults"], 1):
            good &= judge(sim, f"{label}/{fault['id']}", (f"+NLV_FAULT={k}",), fault["expect"])
    results["exit"] = 0 if good else 1
    return results


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--fixture", required=True)
    p.add_argument("--bench", required=True)
    p.add_argument("--work", required=True)
    sim_engine.add_arguments(p)
    args = p.parse_args()
    top = Path(args.work).resolve()
    top.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="run-", dir=top))
    try:
        results = run(work, args)
    except Exception:  # generation, compilation or simulation
        results = dict(schema=1, case="log_bank_target", exit=2, error=traceback.format_exc())
        print(results["error"])
    (top / "results.json").write_text(json.dumps(results, indent=1, default=str) + "\n")
    print("LOG_BANK_TARGET", "PASS" if results["exit"] == 0 else "FAIL")
    return results["exit"]


if __name__ == "__main__":
    sys.exit(main())
