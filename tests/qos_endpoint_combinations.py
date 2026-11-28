"""Check scheduled bursts through a saturated crossing and AXI endpoint adapters."""

import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile

from cross_hardware_sim import simulate
from sim_engine import generated_rtl


def definition(mode):
    path = Path(__file__).with_name("qos_inherited_level_cdc.yaml")
    design = json.loads(path.read_text())
    design["clock_gating"] = True
    for domain in design["clock_domains"]:
        domain["gated"] = True
    design["clock_crossings"] = [dict(from_domain="main", to_domain="b", depth=2)]
    sources = design["initiators"]
    sources[1]["qos"] = {"axqos_map": [1, 7]}
    sources[2]["clock_domain"] = "b"
    target = design["targets"][0]
    target.update(clock_domain="b", axqos_levels=list(range(8)))
    if mode == "wide":
        target.update(data_width=64, max_outstanding=1)
    else:
        sources[0]["access"] = "write_only"
        sources[1]["access"] = "read_only"
        design["targets"].append(dict(target, name="t1", access=mode,
                                      mappings=[dict(base="0x10000", size="0x10000")]))
        design["topology"]["request"]["exits"].append(dict(endpoint="t1", node="B"))
        design["topology"]["response"]["entries"].append(dict(endpoint="t1", node="R"))
    return design


def connections(mapping):
    """Connect only ports that exist for each endpoint's access mode."""
    ports = []
    fixed = dict(arburst="2'd1", awburst="2'd1", arcache="4'd3", awcache="4'd3",
                 arlock="1'b0", awlock="1'b0", arprot="3'd0", awprot="3'd0",
                 arsize="3'd2", awsize="3'd2", wstrb="4'hf", arqos="1'b1", awqos="1'b1")
    for port in mapping["ports"]:
        name = port["name"]
        match = re.fullmatch(r"nl_([it])_[st](\d)_(\w+)", name)
        if match:
            kind, index, signal = match.groups()
            if kind == "i" and signal in fixed:
                net = fixed[signal]
            else:
                net = f"{kind}_{signal}[{index}]"
        else:
            net = "test_mode" if name == "test" else name
        ports.append(f".{name}({net})")
    return ",\n ".join(ports)


def observation(bindings, name):
    return "dut.nl_internal_v" + str(bindings["network"][name]["index"])


def change_assignment(rtl, port, value):
    changed, hits = re.subn(rf"(?m)^( *assign {port} = )[^;]+;", rf"\g<1>{value};", rtl)
    assert hits == 1, (port, hits)
    return changed


def run_case(cli, fixture, root, mode, cap, faults):
    root.mkdir()
    cfg = definition(mode)
    cfg["targets"][0]["max_outstanding"] = cap
    marker = mode == "wide" and cap > 1
    if marker:
        cfg["initiators"][1]["qos"] = {
            "shaper": {"bytes_per_1024_cycles": 64, "burst_bytes": 16},
            "marker": {"under_level": 7, "over_level": 1, "threshold_percent": 25},
        }
    config = root / "design.yaml"
    config.write_text(json.dumps(cfg))
    gen = root / "gen"
    subprocess.run([cli, "generate", str(config), "--out-dir", str(gen)], check=True)
    subprocess.run([fixture, "inherited_level_network", str(root / "observed"), "--list-bindings",
                    "--param", f"config={config}"], check=True)
    mapping = json.loads(next(gen.glob("*.map.json")).read_text())
    bindings = json.loads((root / "observed/bindings.json").read_text())
    rtl_path = gen / f"nocloom_{cfg['name']}.v"
    assert rtl_path.read_bytes() == (root / "observed/network.v").read_bytes()
    rtl = generated_rtl(rtl_path)
    assert "nocloom_clock_gate " in rtl
    cut = "cut/req/req_node0>req_node1"
    template = Path(__file__).with_name("qos_endpoint_combinations_tb.sv").read_text()
    replacements = {
        "PORTS": connections(mapping), "WIDTH": cfg["targets"][0]["data_width"],
        "MODE": ("wide", "read_only", "write_only").index(mode),
        "MARKER": int(marker),
        "COUNT": observation(bindings, "fifo_levels/" + cut + "/count"),
        "FORWARD": observation(bindings, "inherited_level/" + cut + "/forward"),
    }
    for key, value in replacements.items():
        template = template.replace(f"@{key}@", str(value))
    variants = [("gated", rtl, (), None), ("ungated", rtl, ("+ungated",), None)]
    if faults and mode == "wide":
        variants.append(("lost_level", change_assignment(rtl, "nl_t_t0_awqos", "4'd0"),
                         (), "QOS_TARGET_AW"))
        send = observation(bindings, "inherited_level/" + cut + "/send").removeprefix("dut.")
        changed, hits = re.subn(rf"(?m)^( +{send} <= )[^;]+;", r"\g<1>0;", rtl)
        assert hits == 2, send
        variants.append(("lost_inherited_level", changed, (), "QOS_WAITING_INHERITED_LEVEL"))
    if marker:
        drain = "= 28'd64;"
        assert rtl.count(drain) == 1
        variants.append(("no_budget_recovery", rtl.replace(drain, "= 28'd0;"),
                         (), "QOS_WAITING_INHERITED_LEVEL"))
    if mode != "wide":
        port, check = (("nl_i_s0_bresp", "QOS_SOURCE_B") if mode == "read_only"
                       else ("nl_i_s1_rresp", "QOS_SOURCE_R"))
        variants.append(("wrong_refusal", change_assignment(rtl, port, "2'b00"), (), check))
    measurements = []
    for name, text, opts, failure in variants:
        work = root / name
        work.mkdir()
        (work / "network.v").write_text(text)
        (work / "tb.sv").write_text(template)
        code = simulate(work, work / "compiled", opts)
        log = (work / "simulation.log").read_text()
        if failure:
            assert code != 0 and f"ASSERT_FAIL:{failure}" in log, log[-3000:]
        else:
            assert code == 0 and "CHECK_PASS qos_endpoint_combinations" in log, log[-3000:]
            measurements.append([line for line in log.splitlines() if line.startswith("CYCLES ")])
    assert measurements[0] and measurements[0] == measurements[1], measurements


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True)
    parser.add_argument("--fixture", required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix="qos-endpoints-", dir=args.work))
    for mode, capacity in [("wide", 1), ("wide", 4), ("read_only", 2), ("write_only", 2)]:
        run_case(args.cli, args.fixture, root / f"{mode}-{capacity}", mode, capacity, capacity == 1)


if __name__ == "__main__":
    main()
