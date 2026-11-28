"""Check ID admission, per-key order and reuse at the physical AXI port."""
import argparse
import json
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import sim_engine


def bench(mapping, body):
    declarations, connections = [], []
    for port in mapping["ports"]:
        name, width = port["name"], port["width"]
        alias = name.replace("nl_i_s_", "s_").replace("nl_t_t_", "t_")
        signal_type = "reg" if port["direction"] == "input" else "wire"
        initial = "=0" if signal_type == "reg" else ""
        declarations.append(f"{signal_type} [{width - 1}:0] {alias}{initial};")
        connections.append(f".{name}({alias})")
    return ("\x60timescale 1ns/1ps\nmodule tb;\n" + "\n".join(declarations)
            + f"\n{mapping['module']} dut(" + ",".join(connections) + ");\n" + body
            + "\nendmodule\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--case", type=Path, required=True)
    parser.add_argument("--bench", type=Path, required=True)
    sim_engine.add_arguments(parser)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="pool-", dir=args.work)).resolve()
    config = work / "input.yaml"
    config.write_text(json.dumps(runpy.run_path(str(args.case))["CASE"]["config"]))
    rtl = work / "rtl"
    subprocess.run([args.cli.resolve(), "generate", config, "--out-dir", rtl],
                   check=True, timeout=60)
    mapping = json.loads((rtl / "nocloom_id_pool.map.json").read_text())
    port = mapping["definition"]["target_ids"]["ports"]["t"]
    assert port == dict(width=1, policy="pooled", slots_per_direction=2), port
    (work / "tb.sv").write_text(bench(mapping, args.bench.read_text()))
    (work / "network.v").write_text(sim_engine.generated_rtl(rtl / "nocloom_id_pool.v"))
    result = sim_engine.Simulation(work, "network.v", engine=args.sim, config=args.sim_config,
                                   success=("CAPACITY_PASS",)).run()
    print(result.stdout, work, flush=True)
    return result.returncode


if __name__ == "__main__":
    sys.exit(main())
