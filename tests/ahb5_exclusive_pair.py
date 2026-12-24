"""AHB5 network reservations with back-to-back address phases."""

import argparse
import json
import subprocess
import tempfile
from pathlib import Path

from cross_hardware_sim import simulate
from sim_engine import generated_rtl


def definition():
    bus = dict(protocol="ahb5", clock_domain="main", data_width=32)
    pins = dict(hprot_width=7, hnonsec=True, hmaster_width=4)
    return dict(
        schema_version=10, name="ahb_pair", address_width=32, clock_gating=False,
        arbitration=dict(policy="round_robin"), reset_ports=[dict(name="reset_n")],
        test_ports=[dict(name="test")],
        clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n",
                            test_port="test")],
        initiators=[dict(name="a", **bus, ahb5=dict(**pins, exclusive=True))],
        targets=[dict(name="b", **bus, attributes="amba", ahb5=pins, exclusive="network",
                      mappings=[dict(base="0x0", size="0x1000")])],
        connectivity="all", output=dict(backend="verilog", language="verilog_2001"))


def prove(work, yosys):
    # The high address bits are arbitrary. Require completion as well as safety.
    commands = [
        "read_verilog -formal -sv network.v tb.sv",
        "prep -top pair_check -flatten",
        "async2sync", "memory_map", "opt -full", "dffunmap", "opt_clean",
        "sat -seq 48 -set-init-zero -set reset_n 1 -set-at 1 reset_n 0 "
        "-show choice -show passed -prove-skip 47 -prove passed 1",
    ]
    script = work / "check.ys"
    script.write_text("\n".join(commands) + "\n")
    with (work / "proof.log").open("w") as log:
        subprocess.run([yosys, "-s", script.name], cwd=work, stdout=log,
                       stderr=subprocess.STDOUT, check=True)
    proof = (work / "proof.log").read_text()
    if not ("SAT proof finished - no model found: SUCCESS!" in proof):
        raise AssertionError(proof[-9500:])
    print("NOCLOOM_PASS HPROT HBURST HNONSEC overlap, 48 cycles")


def run(args, design):
    work = Path(tempfile.mkdtemp(prefix="run-", dir=args.work))
    config = work / "input.yaml"
    config.write_text(json.dumps(design))
    dest = work / "generated"
    subprocess.run([args.cli, "generate", config, "--out-dir", dest], check=True)
    (work / "network.v").write_text(generated_rtl(dest / "nocloom_ahb_pair.v"))
    (work / "tb.sv").write_text(Path(__file__).with_suffix(".sv").read_text())
    if args.yosys:
        prove(work, args.yosys)
    else:
        rc = simulate(work, work / "compiled")
        log = (work / "simulation.log").read_text()
        print(log[-2500:])
        if not (rc == 0 and "NOCLOOM_PASS ahb5 pairs" in log and "PAIR_FAIL" not in log):
            raise AssertionError((rc, log))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--yosys")
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    design = definition()
    run(args, design)
    if not args.yosys:
        # Check exact addresses within a granule and HMASTER with owner flags.
        design["transport"] = dict(user_flags=["tag"])
        design["initiators"][0]["user_flags"] = dict(tag="privileged")
        design["targets"][0].update(exclusive_owner_flags=["tag"],
                                    exclusive_monitor=dict(granule_bytes=16))
        run(args, design)


if __name__ == "__main__":
    main()
