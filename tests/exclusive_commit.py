"""Check exclusive accesses while a target delays or never accepts them."""

import argparse
from itertools import product
import json
from pathlib import Path
import subprocess
import tempfile

from exclusive_target_ids import configuration
from sim_engine import Simulation, generated_rtl


def network(compact, separate, expiry):
    cfg = configuration(4, True)
    cfg["initiators"].append(dict(cfg["initiators"][0], name="s1"))
    if compact:
        cfg["targets"][0]["capacity_split"] = {"reads": 2, "writes": 2}
    if expiry:
        cfg["targets"][0]["timeout"] = {"cycles": 32, "on_expiry": "error"}
    if separate:
        def path(entries, exits):
            return {
                "nodes": [{"name": name, "read_write": "separate"} for name in ("a", "b")],
                "links": [{"from": "a", "to": "b", "read_write": "separate"}],
                "entries": [{"endpoint": name, "node": "a"} for name in entries],
                "exits": [{"endpoint": name, "node": "b"} for name in exits],
            }

        cfg["topology"] = {
            "request": path(["s0", "s1"], ["t0"]),
            "response": path(["t0"], ["s0", "s1"]),
        }
    return cfg


def bench(mapping, expiry):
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
            .replace("EXPIRES", str(int(expiry))))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    for expiry, separate, compact in product((False, True), repeat=3):
        work = Path(tempfile.mkdtemp(prefix="run-", dir=args.work.resolve()))
        path = work / "config.yaml"
        path.write_text(json.dumps(network(compact, separate, expiry)) + "\n")
        rtl = work / "rtl"
        subprocess.run([args.cli, "generate", str(path), "--out-dir", str(rtl)],
                       check=True, timeout=120)
        mapping = json.loads(next(rtl.glob("*.map.json")).read_text())
        (work / "network.v").write_text(generated_rtl(rtl / (mapping["module"] + ".v")))
        (work / "tb.sv").write_text(bench(mapping, expiry))
        result = Simulation(work, "network.v", compile_timeout=300, run_timeout=120).run()
        assert result.returncode == 0 and "NOCLOOM_PASS" in result.stdout, result.stdout[-3000:]


if __name__ == "__main__":
    main()
