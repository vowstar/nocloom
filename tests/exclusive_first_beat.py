"""Check an exclusive write whose first beat enters a network monitor port before its address."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import tempfile

from exclusive_commit import network
from sim_engine import Simulation, generated_rtl


def bench(mapping, words):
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
            .replace("DUT", mapping["module"]).replace("INIT", "\n".join(init))
            .replace("WORDS", str(words)))


def monitored(compact, words):
    # One reservation entry: an exclusive read of another owner takes it.
    cfg = network(compact, True, False)
    for initiator in cfg["initiators"]:
        initiator.pop("user_flags")
        initiator.pop("user_width")
    cfg["transport"].pop("user_flags")
    target = cfg["targets"][0]
    target.pop("exclusive_owner_flags")
    target["exclusive"] = "network"
    target["exclusive_monitor"] = {"reservations": 1}
    target["data_width"] = 32 * words
    if words == 1:
        # A write of two target beats keeps its last word on the way to the port. Pipes
        # take that word, so a later read of the same initiator can reach the port.
        request = cfg["topology"]["request"]
        for place in request["entries"] + request["links"]:
            place["pipeline"] = {"slice": "full"}
    return cfg


def run(cli, base, compact, words):
    work = Path(tempfile.mkdtemp(prefix="run-", dir=base))
    path = work / "config.yaml"
    path.write_text(json.dumps(monitored(compact, words)) + "\n")
    rtl = work / "rtl"
    subprocess.run([cli, "generate", str(path), "--out-dir", str(rtl)],
                   check=True, timeout=120)
    mapping = json.loads(next(rtl.glob("*.map.json")).read_text())
    (work / "network.v").write_text(generated_rtl(rtl / (mapping["module"] + ".v")))
    (work / "tb.sv").write_text(bench(mapping, words))
    result = Simulation(work, "network.v", compile_timeout=300, run_timeout=120).run()
    assert result.returncode == 0 and "NOCLOOM_PASS" in result.stdout, (
        compact, words, result.stdout[-3000:])


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    cases = ((True, 1), (True, 2), (False, 1), (False, 2))
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for done in [pool.submit(run, args.cli, args.work.resolve(), *case) for case in cases]:
            done.result()


if __name__ == "__main__":
    main()
