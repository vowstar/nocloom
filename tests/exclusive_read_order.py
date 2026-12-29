"""Check an exclusive write whose initiator sends an exclusive read before the write data."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import tempfile

from exclusive_commit import network
from sim_engine import Simulation, generated_rtl


def bench(mapping):
    declarations = []
    init = []
    for port in mapping["ports"]:
        drive = port["direction"] == "input"
        name = port["name"]
        declarations.append(f"  {'reg' if drive else 'wire'} [{port['width']-1}:0] {name};")
        if drive:
            init.append(f"    {name} = 0;")
    template = Path(__file__).with_suffix(".sv").read_text()
    prefix, driver, suffix = template.split("// SOURCE")
    drivers = "".join(driver.replace("SRC", f"s{i}") for i in range(2))
    return ((prefix + drivers + suffix).replace("PORTS", "\n".join(declarations))
            .replace("DUT", mapping["module"]).replace("INIT", "\n".join(init)))


def run(cli, base, separate, compact, words):
    cfg = network(compact, separate, False)
    cfg["targets"][0]["data_width"] = 32 * words
    work = Path(tempfile.mkdtemp(prefix="run-", dir=base))
    path = work / "config.yaml"
    path.write_text(json.dumps(cfg) + "\n")
    rtl = work / "rtl"
    subprocess.run([cli, "generate", str(path), "--out-dir", str(rtl)],
                   check=True, timeout=120)
    mapping = json.loads(next(rtl.glob("*.map.json")).read_text())
    (work / "network.v").write_text(generated_rtl(rtl / (mapping["module"] + ".v")))
    (work / "tb.sv").write_text(bench(mapping))
    result = Simulation(work, "network.v", compile_timeout=300, run_timeout=120).run()
    assert result.returncode == 0 and "NOCLOOM_PASS" in result.stdout, (
        separate, compact, words, result.stdout[-3000:])


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    # A target of two transport words keeps the first write word until the second arrives.
    cases = ((False, True, 1), (True, True, 2), (False, False, 1), (True, False, 2))
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for done in [pool.submit(run, args.cli, args.work.resolve(), *case) for case in cases]:
            done.result()


if __name__ == "__main__":
    main()
