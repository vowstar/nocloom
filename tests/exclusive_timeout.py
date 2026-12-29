"""Check exclusive reads and writes on both sides of a target timeout."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile

from exclusive_commit import network
from sim_engine import Simulation, generated_rtl


def configuration(monitor):
    cfg = network(compact=monitor == "shared", separate=False, expiry=True)
    target = cfg["targets"][0]
    if monitor != "shared":
        target["id_width"] = 4
    if monitor == "network":
        target["exclusive"] = "network"
        target.pop("exclusive_owner_flags")
    return cfg


def bench(mapping, monitor):
    declarations = []
    init = []
    for port in mapping["ports"]:
        drive = port["direction"] == "input"
        name = port["name"]
        declarations.append(f"  {'reg' if drive else 'wire'} [{port['width'] - 1}:0] {name};")
        if drive:
            init.append(f"    {name} = 0;")
    template = Path(__file__).with_suffix(".sv").read_text()
    return (template.replace("PORTS", "\n".join(declarations))
            .replace("INIT", "\n".join(init)).replace("DUT", mapping["module"])
            .replace("USE_TARGET", str(int(monitor != "network")))
            .replace("SHARED_ID", str(int(monitor == "shared"))))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--monitor", choices=("network", "shared", "wide"), required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="run-", dir=args.work.resolve()))
    path = work / "config.yaml"
    path.write_text(json.dumps(configuration(args.monitor)))
    rtl = work / "rtl"
    subprocess.run([args.cli, "generate", str(path), "--out-dir", str(rtl)], check=True, timeout=120)
    mapping = json.loads(next(rtl.glob("*.map.json")).read_text())
    if args.monitor != "network":
        field = mapping["definition"]["target_ids"]["ports"]["t0"]["exclusive"]
        assert field["policy"] == ("checked_owner_flags" if args.monitor == "shared" else "source_and_id")
    (work / "network.v").write_text(generated_rtl(rtl / (mapping["module"] + ".v")))
    (work / "tb.sv").write_text(bench(mapping, args.monitor))
    result = Simulation(work, "network.v", compile_timeout=300, run_timeout=120).run()
    assert result.returncode == 0 and "NOCLOOM_PASS" in result.stdout, result.stdout[-3000:]


if __name__ == "__main__":
    main()
