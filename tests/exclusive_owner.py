"""Race owners that differ only in a changing owner flag, on narrow and wide target IDs."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile

from exclusive_target_ids import configuration
from sim_engine import Simulation, generated_rtl


def changing(protocol, flags):
    """Only an AHB5 port changes a flag that stands beside a constant port flag."""
    return protocol == "ahb5" or "port" not in flags


def network(protocols, flags, id_width, compact):
    cfg = configuration(4, True)
    base = cfg["initiators"].pop()
    for i, protocol in enumerate(protocols):
        port = dict(base, name=f"s{i}", protocol=protocol)
        values = {"master": "user[0]" if changing(protocol, flags) else 0, "port": i}
        values.update((f"f{k}", f"user[{k}]") for k in range(5))
        port["user_flags"] = {flag: values[flag] for flag in flags}
        port["user_width"] = 5 if "f4" in flags else 1
        if protocol == "ahb5":
            del port["id_width"], port["len_width"]
            port.update(max_outstanding=1, ahb5={"hmaster_width": 1, "exclusive": True})
        cfg["initiators"].append(port)
    cfg["transport"]["user_flags"] = flags
    cfg["targets"][0].update(exclusive_owner_flags=flags, id_width=id_width)
    if compact:
        cfg["targets"][0]["capacity_split"] = {"reads": 2, "writes": 2}
    return cfg


def bench(mapping, protocols, flags, id_width):
    declarations = []
    init = []
    ties = []
    ports = {port["name"] for port in mapping["ports"]}
    for port in mapping["ports"]:
        name = port["name"]
        drive = port["direction"] == "input" and not name.endswith("_hready")
        declarations.append(f"  {'reg' if drive else 'wire'} [{port['width']-1}:0] {name};")
        if drive:
            init.append(f"    {name} = 0;")
        if name.endswith("_hready"):
            assert name + "out" in ports
            ties.append(f"  assign {name} = {name}out;")
    template = Path(__file__).with_suffix(".sv").read_text()
    prefix, ahb5, axi4, race, suffix = template.split("// SECTION\n")
    drivers = {"ahb5": ahb5, "axi4": axi4}
    body = ""
    directed = []
    for i, protocol in enumerate(protocols):
        owners = 2 if protocol == "ahb5" else 4
        if protocol == "axi4" and changing(protocol, flags):
            owners <<= len(flags)
        body += (drivers[protocol] + race).replace("SRC", f"s{i}").replace("OWNERS", str(owners))
        if changing(protocol, flags):
            directed.append(f"directed_s{i}(0, {1 if protocol == 'ahb5' else 4});")
    races = [f"race_s{i}({177 + 2362 * i});" for i in range(len(protocols))]
    return ((prefix + body + suffix).replace("PORTS", "\n".join(declarations + ties))
            .replace("DUT", mapping["module"]).replace("INIT", "\n".join(init))
            .replace("ID_WIDTH", str(id_width)).replace("DIRECTED", "\n    ".join(directed))
            .replace("RACES", "\n      ".join(races)))


# protocols, owner flags, target ID width, split outlet, expected policy
CASES = (
    (("ahb5",), ["master"], 1, False, None),
    (("ahb5",), ["master"], 4, True, None),
    (("ahb5", "ahb5"), ["master"], 1, False, "checked_owner_flags"),
    (("ahb5", "ahb5"), ["master"], 1, True, "checked_owner_flags"),
    (("ahb5", "ahb5"), ["master"], 2, True, "source_and_id"),
    (("ahb5", "ahb5"), ["master"], 4, False, "source_and_id"),
    (("ahb5", "axi4"), ["master", "port"], 2, False, "checked_owner_flags"),
    (("ahb5", "axi4"), ["master", "port"], 2, True, "checked_owner_flags"),
    (("ahb5", "axi4"), ["master", "port"], 3, False, "source_and_id"),
    (("ahb5", "axi4"), ["master", "port"], 4, True, "source_and_id"),
    (("axi4", "axi4"), ["master"], 3, True, "checked_owner_flags"),
    (("axi4", "axi4"), ["master"], 1, False, "checked_owner_flags"),
    (("axi4", "axi4"), ["master"], 4, False, "source_and_id"),
    # 16 entries hold 32 flag values.
    (("axi4", "axi4"), [f"f{k}" for k in range(5)], 5, True, "checked_owner_flags"),
)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    for protocols, flags, id_width, compact, policy in CASES:
        work = Path(tempfile.mkdtemp(prefix="run-", dir=args.work.resolve()))
        path = work / "config.yaml"
        path.write_text(json.dumps(network(protocols, flags, id_width, compact)) + "\n")
        rtl = work / "rtl"
        subprocess.run([args.cli, "generate", str(path), "--out-dir", str(rtl)],
                       check=True, timeout=120)
        mapping = json.loads(next(rtl.glob("*.map.json")).read_text())
        (work / "network.v").write_text(generated_rtl(rtl / (mapping["module"] + ".v")))
        (work / "tb.sv").write_text(bench(mapping, protocols, flags, id_width))
        name = f"{protocols} {flags} {id_width} {compact}"
        try:
            simulation = Simulation(work, "network.v", compile_timeout=300, run_timeout=120)
        except RuntimeError as error:
            log = Path(str(error).rpartition("see ")[2])
            raise RuntimeError(f"{name}: {error}\n{log.read_text()[-3000:]}") from error
        result = simulation.run()
        assert result.returncode == 0 and "NOCLOOM_PASS" in result.stdout, (
            f"{name}: exit {result.returncode}\n{result.stdout[-3000:]}")
        port = mapping["definition"]["target_ids"]["ports"]["t0"]
        assert port.get("exclusive", {}).get("policy") == policy, (name, port)


if __name__ == "__main__":
    main()
