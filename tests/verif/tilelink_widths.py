"""Exercise 32-bit and 64-bit TileLink peers through generated networks."""

import argparse
import json
from pathlib import Path
import re
import runpy
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import sim_engine


HERE = Path(__file__).parent
CHANNELS = """a_opcode a_param a_size a_source a_address a_mask a_data a_corrupt a_valid a_ready
              d_opcode d_param d_size d_source d_data d_corrupt d_denied d_valid d_ready""".split()


def bench(mapping, body, protocols, source, target, maximum):
    declarations, connections = [], []
    for port in mapping["ports"]:
        name, width = port["name"], port["width"]
        alias = name.replace("nl_i_s_", "s_").replace("nl_t_t_", "t_")
        connections.append(f".{name}({alias})")
        driven = port["direction"] == "input"
        declarations.append(f"{'reg' if driven else 'wire'} [{width - 1}:0] {alias}"
                            + ("=0;" if driven else ";"))
    top = f"nocloom_tl_widths dut({', '.join(connections)});"
    checkers = []
    for name, width, ids, protocol in zip("st", (source, target), (3, 2), protocols):
        pins = ", ".join(f".{ch}({name}_{ch})" for ch in CHANNELS)
        uh = int(protocol == "tl_uh")
        checkers.append(f'nlv_tl_checker #(.NAME("{name}"), .DATA_W({width}), .SOURCE_W({ids}), '
                        f'.UH({uh}), .SIZE_W({4 if uh else 2})) check_{name} '
                        f"(.clk({'target_clock' if name == 't' else 'clk_main'}), "
                        f".rst_n(reset_n), .allow_reject(1'b0), {pins});")
    params = (f"localparam S_BYTES={source // 8}, T_BYTES={target // 8}, "
              f"UH={int(protocols[0] == 'tl_uh')}, "
              f"LONG={int(maximum == 4096)};")
    far = any(port["name"] == "clk_far" for port in mapping["ports"])
    clock = ["always #7 clk_far = !clk_far;", "wire target_clock = clk_far;"] if far else [
        "wire target_clock = clk_main;"]
    return "\n".join([chr(96) + "timescale 1ns/1ps", "module tb;", *declarations, top, params,
                      *clock, *checkers, body, "endmodule"])


def run(args, case, body, root, source, target, capacity, maximum=64, far=False, initiator=None):
    protocols = (initiator or args.protocol, args.protocol)
    path = root / ("_".join(map(str, (source, target, capacity, maximum, *protocols)))
                   + ("_far" if far else ""))
    path.mkdir()
    inp = path / "input.yaml"
    inp.write_text(json.dumps(case["config"](protocols, args.network, source, target, capacity,
                                             maximum, far)))
    out = path / "generated"
    with (path / "generate.log").open("w") as log:
        subprocess.run([args.cli, "generate", inp, "--out-dir", out], check=True,
                       stdout=log, stderr=subprocess.STDOUT, timeout=60)
    mapping = json.loads((out / "nocloom_tl_widths.map.json").read_text())
    tb = bench(mapping, body, protocols, source, target, maximum)
    rtl = sim_engine.generated_rtl(out / "nocloom_tl_widths.v")
    rtl += (HERE / "sv/nlv_tl_checker.sv").read_text()
    variants = [("baseline", "", "", "")]
    if (source == target == 64 and maximum == 64
            and (capacity == 1 or args.protocol == "tl_ul")):
        variants += [(f["id"], f["port"], f["corruption"], f["expect"][0])
                     for f in case["CASE"]["faults"]]
    for name, port, corruption, expected in variants:
        work = path / name
        work.mkdir()
        changed = rtl
        if port:
            changed, hits = re.subn(rf"^(assign {port} = )([^;]+);$",
                                    rf"\1(\2 {corruption});", rtl, flags=re.M)
            if hits != 1:
                raise ValueError(f"expected one driver of {port}, found {hits}")
        (work / "tb.sv").write_text(tb)
        (work / "network.v").write_text(changed)
        sim = sim_engine.Simulation(work, "network.v", engine=args.sim, config=args.sim_config,
                                    compile_timeout=90, run_timeout=15, success=("TL_WIDTH_PASS",))
        result = sim.run()
        (work / "result.log").write_text(result.stdout)
        if expected:
            passed = result.returncode != 0 and f"CHECK_FAIL {expected}" in result.stdout
        else:
            passed = result.returncode == 0 and "TL_WIDTH_PASS" in result.stdout
        print(f"{path.name} {name} {'PASS' if passed else 'FAIL'} {work}", flush=True)
        if not passed:
            raise RuntimeError(result.stdout)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--case", type=Path, required=True)
    parser.add_argument("--bench", type=Path, required=True)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--protocol", choices=("tl_ul", "tl_uh"), required=True)
    parser.add_argument("--network", type=int, choices=(32, 64), required=True)
    sim_engine.add_arguments(parser)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix="run-", dir=args.work)).resolve()
    case = runpy.run_path(str(args.case))
    body = args.bench.read_text()
    for source, target in ((64, 64), (32, 64), (64, 32), (32, 32)):
        run(args, case, body, root, source, target, 1)
    run(args, case, body, root, 64, 64, 2)
    run(args, case, body, root, 32, 64, 2)
    run(args, case, body, root, 32, 64, 2, far=True)
    if args.protocol == "tl_uh":
        run(args, case, body, root, 32, 64, 2, initiator="tl_ul")
    if args.protocol == "tl_uh":
        run(args, case, body, root, 64, 64, 1, maximum=4096)


if __name__ == "__main__":
    main()
