"""Check shared target ID exclusive reads that do not return EXOKAY on every beat."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import tempfile

from sim_engine import Simulation, generated_rtl


def config(name, max_out, separate, compact, single, gated):
    domain = {"name": "main", "clock_port": "clk_main", "reset_port": "reset_n", "gated": gated}
    cfg = {
        "schema_version": 10,
        "name": name,
        "address_width": 32,
        "clock_gating": gated,
        "reset_ports": [{"name": "reset_n"}],
        "clock_domains": [domain],
        "initiators": [],
        "targets": [{
            "name": "t0",
            "clock_domain": "main",
            "protocol": "axi4",
            "data_width": 32,
            "id_width": 1,
            "len_width": 8,
            "max_outstanding": max_out,
            "exclusive": "target",
            "exclusive_owner_flags": ["owner"],
            "attributes": "amba",
            "mappings": [{"base": "0x0", "size": "0x1000"}],
        }],
        "transport": {
            "user_flags": ["owner"],
            "max_outstanding": max(4, max_out),
            "transport_word_bytes": 4,
        },
        "connectivity": "all",
        "output": {"backend": "verilog", "language": "verilog_2001"},
    }
    if gated:
        cfg["test_ports"] = [{"name": "test"}]
        domain["test_port"] = "test"
    count = 1 if single else 2
    for i in range(count):
        cfg["initiators"].append({
            "name": f"s{i}",
            "clock_domain": "main",
            "protocol": "axi4",
            "data_width": 32,
            "id_width": 2,
            "len_width": 8,
            "max_outstanding": 4,
            "user_width": 1,
            "user_flags": {"owner": "user[0]"},
        })
    if compact:
        cfg["targets"][0]["capacity_split"] = {"reads": max_out // 2, "writes": max_out // 2}
    if separate:
        sources = [f"s{i}" for i in range(count)]

        def path(entries, exits):
            return {
                "nodes": [{"name": n, "read_write": "separate"} for n in ("a", "b")],
                "links": [{"from": "a", "to": "b", "read_write": "separate"}],
                "entries": [{"endpoint": e, "node": "a"} for e in entries],
                "exits": [{"endpoint": e, "node": "b"} for e in exits],
            }

        cfg["topology"] = {
            "request": path(sources, ["t0"]),
            "response": path(["t0"], sources),
        }
    return cfg


def bench(mapping, single, multi):
    declarations = []
    init = []
    for port in mapping["ports"]:
        drive = port["direction"] == "input"
        name = port["name"]
        declarations.append(f"  {'reg' if drive else 'wire'} [{port['width'] - 1}:0] {name};")
        if drive:
            val = 1 if name.endswith(("_rready", "_bready")) and "_i_" in name else 0
            init.append(f"    {name} = {val};")
    template = Path(__file__).with_suffix(".sv").read_text()
    prefix, driver, suffix = template.split("// SOURCE")
    count = 1 if single else 2
    drivers = "".join(driver.replace("SRC", f"s{i}") for i in range(count))
    if single:
        # Alias s1 tasks to s0 on AxID 1 via a thin wrapper block.
        drivers += """
  reg address_taken_s1;
  task automatic read_s1(input [1:0] id, input [31:0] addr, input [2:0] size,
                         input [7:0] len, input [1:0] burst, input [3:0] cache,
                         input [2:0] prot, input lock, input owner,
                         output [1:0] first_resp, output [1:0] last_resp,
                         output [31:0] beat0);
    read_s0(id, addr, size, len, burst, cache, prot, lock, owner, first_resp, last_resp, beat0);
  endtask
  task automatic write_s1(input [1:0] id, input [31:0] addr, input [2:0] size,
                          input [7:0] len, input [3:0] cache, input [2:0] prot,
                          input lock, input owner, input [31:0] d0, input [31:0] d1,
                          input hold_w, output [1:0] resp);
    write_s0(id, addr, size, len, cache, prot, lock, owner, d0, d1, hold_w, resp);
  endtask
"""
    return (
        (prefix + drivers + suffix)
        .replace("PORTS", "\n".join(declarations))
        .replace("DUT", mapping["module"])
        .replace("SINGLE_INIT", str(int(single)))
        .replace("MULTI_OUT", str(int(multi)))
        .replace("INIT", "\n".join(init))
    )


def run(cli, base, name, max_out, separate, compact, single, gated):
    work = Path(tempfile.mkdtemp(prefix=f"{name}-", dir=base))
    path = work / "config.yaml"
    path.write_text(json.dumps(config(name, max_out, separate, compact, single, gated)) + "\n")
    rtl = work / "rtl"
    subprocess.run([cli, "generate", str(path), "--out-dir", str(rtl)], check=True, timeout=120)
    mapping = json.loads(next(rtl.glob("*.map.json")).read_text())
    field = mapping["definition"]["target_ids"]["ports"]["t0"]["exclusive"]
    assert field["policy"] == "checked_owner_flags", (name, field)
    (work / "network.v").write_text(generated_rtl(rtl / (mapping["module"] + ".v")))
    (work / "tb.sv").write_text(bench(mapping, single, max_out > 1))
    result = Simulation(work, "network.v", compile_timeout=300, run_timeout=120).run()
    assert result.returncode == 0 and "NOCLOOM_PASS" in result.stdout, (
        name, result.returncode, result.stdout[-3000:])


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    cases = (
        ("mo1_shared_gated", 1, False, False, False, True),
        ("mo1_sep", 1, True, False, False, False),
        ("mo4_shared_gated", 4, False, False, False, True),
        ("compact22_shared_gated", 4, False, True, False, True),
        ("compact22_sep", 4, True, True, False, False),
        ("mo1_single", 1, False, False, True, False),
    )
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for done in [pool.submit(run, args.cli, args.work.resolve(), *c) for c in cases]:
            done.result()


if __name__ == "__main__":
    main()
