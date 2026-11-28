"""Exercise every pipelined Wishbone target capacity with checked bus transfers."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile

from target_id_pool import bench
import sim_engine


def run(args, label, configuration, body):
    work = Path(tempfile.mkdtemp(prefix=label + "-", dir=args.work)).resolve()
    config = work / "input.yaml"
    config.write_text(json.dumps(configuration))
    rtl = work / "rtl"
    subprocess.run([args.cli.resolve(), "generate", config, "--out-dir", rtl],
                   check=True, timeout=60)
    mapping = json.loads((rtl / "nocloom_wb_capacity.map.json").read_text())
    sv = Path(__file__).parent / "sv"
    (work / "tb.sv").write_text(bench(mapping, body))
    (work / "network.v").write_text(sim_engine.generated_rtl(rtl / "nocloom_wb_capacity.v")
                                   + (sv / "nlv_wishbone_check.sv").read_text())
    result = sim_engine.Simulation(work, "network.v", engine=args.sim, config=args.sim_config,
                                   success=("CAPACITY_PASS",)).run()
    print(result.stdout, work, flush=True)
    return result.returncode


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--case", type=Path, required=True)
    parser.add_argument("--bench", type=Path, required=True)
    parser.add_argument("--blocked-bench", type=Path, required=True)
    parser.add_argument("--capacity", type=int, choices=range(1, 17), nargs="+",
                        default=range(1, 17))
    sim_engine.add_arguments(parser)
    args = parser.parse_args()
    scenarios = runpy.run_path(str(args.case))
    configuration = scenarios["configuration"]
    args.work.mkdir(parents=True, exist_ok=True)
    body = args.bench.read_text()
    shapes = [(cap, 32, False) for cap in args.capacity]
    if 3 in args.capacity:
        shapes.extend(((3, 64, False), (3, 64, True)))
    runs = []
    for cap, width, word in shapes:
        label = f"capacity-{cap}" if width == 32 else f"capacity-{cap}-{width}-{int(word)}"
        params = f"localparam CAP={cap}, DATA_W={width}, WORD_ADDR={int(word)};\n"
        runs.append((label, configuration(cap, width, word), params + body))
    blocked = args.blocked_bench.read_text()
    for cap, width in ((8, 32), (4, 64)):
        label = "blocked" if width == 32 else f"blocked-{cap}-{width}"
        params = f"localparam CAP={cap}, DATA_W={width};\n"
        runs.append((label, scenarios["blocked_configuration"](cap, width), params + blocked))
    with ThreadPoolExecutor(max_workers=4) as pool:
        return int(any(list(pool.map(lambda case: run(args, *case), runs))))


if __name__ == "__main__":
    sys.exit(main())
