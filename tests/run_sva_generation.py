#!/usr/bin/env python3
"""Generate and elaborate the bound contracts, and exercise the gate's rejection paths."""
import argparse
from contextlib import ExitStack
from copy import deepcopy
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "formal" / "sva"
FIXTURES = ROOT / "tests" / "formal" / "sva"
sys.path.insert(0, str(TOOL))
import generate
from gate import check, named_sha256, sha256
from properties import Checker, adapter


def run(*argv):
    subprocess.run(argv, check=True)


def gate_cases(binary, input_sha256):
    plan = json.loads(binary)
    report = {"format_version": 2, "plan_sha256": sha256(binary),
              "input_sha256": input_sha256, "properties": []}
    for case in plan["checks"]:
        for label in case["assertions"]:
            report["properties"].append({"instance": case["instance"], "label": label,
                                         "status": "bounded", "depth": case["depth"]})
        for label in case["covers"]:
            report["properties"].append({"instance": case["instance"], "label": label,
                                         "status": "covered", "depth": case["depth"] - 4})
    assert not check(binary, report)
    mutations = [("bounded", {"depth": 0}, "did not pass"),
                 ("bounded", {"status": "cex"}, "did not pass"),
                 ("bounded", {"vacuous": True}, "is vacuous"),
                 ("covered", {"vacuous": True}, "is vacuous"),
                 ("covered", {"vacuous": "false"}, "invalid vacuity result"),
                 ("covered", {"status": "unreachable"}, "no witness"),
                 ("covered", {"depth": 9999}, "DEPTH_INSUFFICIENT")]
    for status, updates, diagnostic in mutations:
        changed = deepcopy(report)
        next(p for p in changed["properties"] if p["status"] == status).update(updates)
        assert any(diagnostic in msg for msg in check(binary, changed))
    changed = deepcopy(report)
    changed["properties"].pop()
    assert any("missing result" in msg for msg in check(binary, changed))
    changed["properties"].append(changed["properties"][0])
    assert any("duplicate or unexpected" in msg for msg in check(binary, changed))
    changed["plan_sha256"] = "0" * 64
    try:
        check(binary, changed)
    except ValueError as error:
        assert "different plan" in str(error)
    else:
        raise AssertionError("The gate accepted results for a different plan")
    return report


def rejects_inputs(binary, report, diagnostic):
    try:
        check(binary, report)
    except ValueError as error:
        assert diagnostic in str(error)
    else:
        raise AssertionError("The gate accepted results for different proof inputs")


def gather_witness(work):
    work.mkdir()
    checker = Checker("gather", "gather", "gather", 0, 1, True)
    adapter(checker, {"valid": 2, "ready": 3}, {"valid": 4, "ready": 5},
            [], [], 4, 8, 6)
    properties, monitor = [], []
    for line in checker.lines:
        (properties if " property " in line else monitor).append(line)
    assert any(line.endswith(" gathered_word);") for line in properties if "full_gather:" in line)
    bench = work / "gather.sv"
    bench.write_text("""
module gather;
  reg clk = 0, rst_n = 0;
  reg in_valid = 0, in_ready = 1, out_valid = 0, out_ready = 1;
  reg [31:0] address = 0;
""" + "\n".join(monitor) + """
  task fragment(input [31:0] addr, input output_valid, input expected);
    address = addr;
    in_valid = 1;
    out_valid = output_valid;
    #1;
    if (gathered_word !== expected) $fatal(1, "gather witness at %h", addr);
    clk = 1;
    #1;
    clk = 0;
  endtask
  initial begin
    #1 clk = 1;
    #1 clk = 0;
    rst_n = 1;
    fragment('h00, 0, 0);
    fragment('h0c, 1, 0);
    fragment('h08, 0, 0);
    fragment('h0c, 1, 1);
    $finish;
  end
endmodule
""")
    image = work / "gather.vvp"
    run("iverilog", "-g2012", "-s", "gather", "-o", image, bench)
    run("vvp", image)


def check_replacement(gen, inputs, directory, original):
    names = ("properties.sv", "bind.sv", "plan.json")
    with ExitStack() as stack:
        previous = {n: stack.enter_context((directory / n).open("rb")) for n in names}
        run(*gen, directory, *inputs, "--select", "response_fragment_stall")
        for name, handle in previous.items():
            current = directory / name
            assert not os.path.samestat(os.fstat(handle.fileno()), current.stat()), name
            assert handle.read() == (original / name).read_bytes() != current.read_bytes(), name
    plan = json.loads((directory / "plan.json").read_bytes())
    assert [case["case"] for case in plan["checks"]] == ["response_fragment_stall"]
    expected = json.loads((original / "plan.json").read_bytes())["input_sha256"]
    expected["checker"] = sha256((directory / "properties.sv").read_bytes())
    expected["bind"] = sha256((directory / "bind.sv").read_bytes())
    assert plan["input_sha256"] == expected



def check_concurrent_publication(work, first, second):
    from concurrent.futures import ThreadPoolExecutor
    from threading import Event

    def files(path):
        return {f.name: f.read_bytes() for f in path.iterdir()}

    a, b = files(first), files(second)
    assert a.keys() == b.keys() and all(a[k] != b[k] for k in a)
    shared, independent = work / "shared", work / "independent"
    partial, contended, resume = Event(), Event(), Event()
    replace, flock = Path.replace, generate.fcntl.flock

    def pause_first(path, destination):
        result = replace(path, destination)
        if destination == shared / "properties.sv" and not partial.is_set():
            partial.set()
            assert resume.wait(10)
        return result

    def observe_contention(fd, operation):
        if operation == generate.fcntl.LOCK_EX:
            try:
                flock(fd, operation | generate.fcntl.LOCK_NB)
            except BlockingIOError:
                contended.set()
            else:
                return
        return flock(fd, operation)

    with patch.object(Path, "replace", pause_first), \
            patch.object(generate.fcntl, "flock", observe_contention), ThreadPoolExecutor(3) as pool:
        one = pool.submit(generate.write_outputs, shared, a, [])
        try:
            assert partial.wait(10)
            two = pool.submit(generate.write_outputs, shared, b, [])
            assert contended.wait(10)
            pool.submit(generate.write_outputs, independent, a, []).result(10)
            assert not two.done() and files(independent) == a
        finally:
            resume.set()
        one.result(10)
        two.result(10)
    assert files(shared) == b
    plan = json.loads(b["plan.json"])
    for field, name in (("checker", "properties.sv"), ("bind", "bind.sv")):
        assert plan["input_sha256"][field] == sha256((shared / name).read_bytes())


def check_destination_types(gen, inputs, work):
    work.mkdir()
    first, second, third = (work / n for n in ("properties.sv", "bind.sv", "plan.json"))
    first.write_bytes(b"previous checker")
    second.mkdir()
    third.write_bytes(b"previous plan")
    before = [path.stat() for path in (first, second, third)]
    failure = subprocess.run([*gen, work, *inputs], capture_output=True, text=True)
    assert failure.returncode == 1 and str(second) in failure.stderr
    assert "must name a regular file" in failure.stderr
    assert first.read_bytes() == b"previous checker" and third.read_bytes() == b"previous plan"
    assert not list(second.iterdir()) and set(work.iterdir()) == {first, second, third}
    assert all(os.path.samestat(old, path.stat())
               for old, path in zip(before, (first, second, third)))


def check_staging_cleanup(work):
    work.mkdir()
    with patch.object(Path, "replace", side_effect=OSError("replacement interrupted")):
        try:
            generate.write_outputs(work, {"bind.sv": b"binding"}, [])
        except OSError as error:
            assert str(error) == "replacement interrupted"
        else:
            raise AssertionError("Expected interrupted replacement")
    assert not list(work.iterdir())
    # Keep the test independent of deletion even if the containment check regresses.
    for outside in (work, work.parent):
        with patch.object(generate, "mkdtemp", return_value=str(outside)), \
                patch.object(generate, "rmtree") as cleanup:
            try:
                generate.write_outputs(work, {}, [])
            except ValueError as error:
                assert "outside the output directory" in str(error)
            else:
                raise AssertionError("Expected staging containment rejection")
            cleanup.assert_not_called()


def exercise(cli, slang, work, fixture):
    work.mkdir()
    plain, dut, proof, again = (work / d for d in ("plain", "dut", "proof", "again"))
    run(cli, "generate", fixture, "--out-dir", plain)
    run(cli, "generate", fixture, "--verify-manifest", "--out-dir", dut)
    rtl = sorted(dut.glob("*.v"))
    assert [p.name for p in rtl] == sorted(p.name for p in plain.glob("*.v"))
    assert all(p.read_bytes() == (plain / p.name).read_bytes() for p in rtl)

    manifest, = dut.glob("*.verify_manifest.json")
    netlist, = dut.glob("*.netlist.txt")
    gen = (sys.executable, TOOL / "generate.py", manifest, netlist)
    inputs = ()
    if fixture == FIXTURES / "lite.yaml":
        inputs = ("--extensions", FIXTURES / "lite_bindings.json",
                  "--extension-source", FIXTURES / "extension.sv")
    run(*gen, proof, *inputs)
    run(*gen, proof, *inputs)
    run(*gen, again, *inputs)
    for path in proof.iterdir():
        assert path.read_bytes() == (again / path.name).read_bytes()
    plan = proof / "plan.json"
    parsed = json.loads(plan.read_text())
    bundle = json.loads((dut / f"{parsed['top']}.bundle.json").read_text())
    assert parsed["_license"] == bundle["_license"]
    header = rtl[0].read_bytes().splitlines(keepends=True)[:3]
    for name in ("properties.sv", "bind.sv"):
        assert (proof / name).read_bytes().startswith(b"".join(header)), name
    if inputs:
        check_destination_types(gen, inputs, work / "invalid-bind")
        check_replacement(gen, inputs, again, proof)
        check_concurrent_publication(work, proof, again)
        check_staging_cleanup(work / "cleanup")
        for alias in ("direct", "symlink", "hardlink"):
            directory = work / alias
            directory.mkdir()
            destination = directory / "bind.sv"
            source = destination if alias == "direct" else directory / "extension.sv"
            original = inputs[3].read_bytes()
            source.write_bytes(original)
            if alias == "symlink":
                destination.symlink_to(source.name)
            elif alias == "hardlink":
                os.link(source, destination)
            failure = subprocess.run([*gen, directory, *inputs[:3], source],
                                     capture_output=True, text=True)
            assert failure.returncode == 1 and "is also an input" in failure.stderr
            assert source.read_bytes() == destination.read_bytes() == original
            assert not (directory / "properties.sv").exists()
            assert not (directory / "plan.json").exists()
        ext, = [c for c in parsed["checks"] if c["case"] == "response_fragment_stall"]
        assert ext["connections"]["markers"]["width"] == 2
        assert len(ext["cutpoints"]) == 4
        bad = json.loads(inputs[1].read_text())
        bad[0]["ports"]["markers"]["width"] = 1
        bad_path = work / "bad.json"
        bad_path.write_text(json.dumps(bad))
        failure = subprocess.run([*gen, work / "bad", "--extensions", bad_path, *inputs[2:]],
                                 capture_output=True, text=True)
        assert failure.returncode and "binding width differs" in failure.stderr
    assert any("capacity" in c["assertions"] and "full" in c["covers"]
               for c in parsed["checks"])
    assert any("fair0" in c["assertions"] for c in parsed["checks"])
    arbiters = [c for c in parsed["checks"] if "packet_held" in c["covers"]]
    assert arbiters
    constants = {f"nl_internal_v{i}" for i, line in enumerate(
        s for s in netlist.read_text().splitlines() if s.startswith("value "))
                 if line.split()[2] == "constant"}
    for case in arbiters:
        assert "stalled" in case["covers"]
        assert "held_matches_transfers" in case["assertions"]
        markers = {v["rtl"] for k, v in case["connections"].items() if k.endswith(("_last", "_cut"))}
        assert markers <= set(case["cutpoints"]) | constants
    properties = (proof / "properties.sv").read_text()
    assert "always @(posedge clk or negedge rst_n)" in properties
    source, = [c for c in parsed["checks"] if c["case"] == "source/host/request.pool"]
    assert {"req0_head_admitted", "req1_head_admitted", "admission_count"} <= set(source["assertions"])
    if fixture == FIXTURES / "axi.yaml":
        assert "admit_starts_head" in source["assertions"]
        target, = [c for c in parsed["checks"] if c["case"] == "burst_service/ram/pool.count"]
        assert {"write_reserved_valid", "write_admit_starts_head", "admission_count"} <= set(
            target["assertions"])
        assert "write_reserved" in target["connections"]
        assert "write_collecting" not in target["connections"]
        assert "buffered_write_address_admitted" in target["assertions"]
        assert "buffered_write_address_can_move" in target["covers"]
        assert "(!write_busy || write_push) |-> write_address_in" in properties
    else:
        assert {"req0_admit_starts_head", "req1_admit_starts_head"} <= set(source["assertions"])
        assert {"offer_valid_held", "offer_write_held", "req0_reserved_offered",
                "req1_reserved_offered"} <= set(source["assertions"])
        assert source["connections"]["offer_ready"]["rtl"] in source["cutpoints"]
        assert source["connections"]["offer_valid"]["rtl"] not in source["cutpoints"]
        writes = [c for c in parsed["checks"] if "write_packet_open" in c["assertions"]]
        assert writes and all("open_write_idle" in c["covers"] for c in writes)
        assert "write_open == req0_inside" in properties
    sources = [*rtl, proof / "properties.sv", proof / "bind.sv"]
    if inputs:
        sources.append(FIXTURES / "extension.sv")
    run(slang, "--std", "1800-2017", "--top", parsed["top"], *sources)
    actual = {
        "rtl": named_sha256(rtl),
        "checker": sha256(sources[len(rtl)].read_bytes()),
        "bind": sha256(sources[len(rtl) + 1].read_bytes()),
        "extension_bindings": sha256(inputs[1].read_bytes()) if inputs else None,
        "extension_sources": named_sha256([sources[-1]]) if inputs else {},
    }
    report = gate_cases(plan.read_bytes(), actual)
    if inputs:
        alternate = work / sources[-1].name
        alternate.write_bytes(sources[-1].read_bytes() + b"\n// Different extension input\n")
        run(*gen, work / "changed-extension", *inputs[:3], alternate)
        top = dut / (parsed["top"] + ".v")
        top.write_bytes(top.read_bytes() + b"\n// Different RTL input\n")
        run(*gen, work / "changed-rtl", *inputs)
        for case in ("changed-extension", "changed-rtl"):
            changed = (work / case / "plan.json").read_bytes()
            changed_plan = json.loads(changed)
            assert changed_plan.pop("input_sha256") != actual
            assert changed_plan == {k: v for k, v in parsed.items() if k != "input_sha256"}
            rejects_inputs(changed, report, "different plan")
            rejects_inputs(changed, dict(report, plan_sha256=sha256(changed)), "different proof inputs")
        for key in ("checker", "bind", "extension_bindings"):
            changed = dict(actual, **{key: sha256(b"changed input")})
            rejects_inputs(plan.read_bytes(), dict(report, input_sha256=changed), "different proof inputs")


def clocked_extension(cli, slang, work):
    work.mkdir()
    dut = work / "dut"
    run(cli, "generate", ROOT / "examples" / "axi4_graph_clocked.yaml",
        "--verify-manifest", "--out-dir", dut)
    manifest, = dut.glob("*.verify_manifest.json")
    netlist, = dut.glob("*.netlist.txt")
    spec = {
        "name": "two_domain_extension",
        "module": "selector_probe",
        "clocks": ["domain/main.clock", "domain/middle.clock"],
        "resets_n": ["domain/main.reset", "domain/middle.reset"],
        "parameters": {"BASE": {"width": 48, "value": 1 << 40},
                       "MEMBERS": {"width": 80, "value": (1 << 76) | 1}},
        "ports": {
            "clk_a": {"width": 1, "signals": ["domain/main.clock"]},
            "clk_b": {"width": 1, "signals": ["domain/middle.clock"]},
            "rst_a": {"width": 1, "signals": ["domain/main.reset"]},
            "rst_b": {"width": 1, "signals": ["domain/middle.reset"]},
            "optional_field": {"width": 8, "signals": [
                {"width": 7, "constant": 0},
                {"and": [{"width": 1, "constant": 0}, {"width": 1, "constant": 1}]},
            ]},
            "pick": {"width": 3, "symbolic": True},
        },
        "assertions": ["params"],
        "covers": ["picked_a", "picked_b"],
    }
    extensions = work / "extensions.json"
    extensions.write_text(json.dumps([spec]))
    proof = work / "proof"
    gen = (sys.executable, TOOL / "generate.py", manifest, netlist)
    inputs = ("--extensions", extensions, "--extension-source", FIXTURES / "extension.sv")
    run(*gen, proof, *inputs, "--select", spec["name"])
    plan = json.loads((proof / "plan.json").read_text())
    case, = plan["checks"]
    assert case["clocks"] == ["clk_main", "clk_middle"]
    assert case["depth_inputs"]["reset"] == 2
    assert len(case["resets_n"]) >= 1
    assert case["assume_high"] == []
    assert case["cutpoints"] == [case["connections"]["pick"]["rtl"]]
    run(slang, "--std", "1800-2017", "--top", plan["top"],
        *sorted(dut.glob("*.v")), proof / "properties.sv", proof / "bind.sv",
        FIXTURES / "extension.sv")
    spec["ports"]["rst_a"]["signals"] = ["domain/main/init/stage0"]
    extensions.write_text(json.dumps([spec]))
    bad = subprocess.run([*gen, work / "bad", *inputs],
                         capture_output=True, text=True)
    assert bad.returncode and "No emitted net" in bad.stderr


def dispatch_pool(cli, work):
    work.mkdir()
    config = (ROOT / "examples" / "axi4_outstanding.yaml").read_text()
    target = "max_outstanding: 4}"
    assert config.count(target) == 1
    fixture = work / "dispatch.yaml"
    fixture.write_text(config.replace(
        target, "max_outstanding: 4, pipes: {arrival: {slice: forward}, dispatch: true}}"))
    dut = work / "dut"
    run(cli, "generate", fixture, "--verify-manifest", "--out-dir", dut)
    manifest, = dut.glob("*.verify_manifest.json")
    netlist, = dut.glob("*.netlist.txt")
    proof = work / "proof"
    run(sys.executable, TOOL / "generate.py", manifest, netlist, proof,
        "--select", "burst_service/dram0/*.count")
    cases = json.loads((proof / "plan.json").read_text())["checks"]
    arrival, = [ch for ch in json.loads(manifest.read_text())["channels"]
                if ch["name"] == "pipe/target/dram0/pipe/arrival/out"]
    boundary = f"nl_internal_v{arrival['valid']}"
    assert len(cases) == 2
    properties = (proof / "properties.sv").read_text()
    assert properties.count("req0_length_framing: assume property") == len(cases)
    for case in cases:
        assert case["connections"]["req0_valid"]["rtl"] == boundary
        assert boundary in case["cutpoints"] and "req1_valid" not in case["connections"]
        assert case["connections"]["req0_length"]["rtl"] in case["cutpoints"]
        assert case["assume_high"] == ["test"]
    queue, = [case for case in cases if case["case"].endswith("/r.count")]
    assert queue["connections"]["retire"]["rtl"] not in queue["cutpoints"]
    assert "admit_matches_request" in queue["assertions"]
    assert not {"dispatch_admit0", "dispatch_admit1"} & set(queue["assertions"])
    shared, = [case for case in cases if case["case"].endswith("/pool.count")]
    assert {"dispatch_admit0", "dispatch_admit1"} <= set(shared["assertions"])
    for i in range(2):
        assert shared["connections"][f"complete{i}"]["rtl"] in shared["cutpoints"]
        assert shared["connections"][f"release{i}"]["rtl"] not in shared["cutpoints"]
        assert f"retire_delay{i}" in shared["assertions"]

    upsize = work / "upsize.yaml"
    wide_config = fixture.read_text()
    for target_name in ("dram0", "sram0"):
        prefix = f"name: {target_name}, clock_domain: main, data_width: "
        wide_config = wide_config.replace(prefix + "32", prefix + "64")
    upsize.write_text(wide_config)
    wide_dut, wide_proof = work / "wide-dut", work / "wide-proof"
    run(cli, "generate", upsize, "--verify-manifest", "--out-dir", wide_dut)
    manifest, = wide_dut.glob("*.verify_manifest.json")
    netlist, = wide_dut.glob("*.netlist.txt")
    run(sys.executable, TOOL / "generate.py", manifest, netlist, wide_proof,
        "--select", "burst_service/dram0/r.count")
    read, = json.loads((wide_proof / "plan.json").read_text())["checks"]
    assert "req1_valid" in read["connections"]
    assert read["connections"]["retire"]["rtl"] not in read["cutpoints"]

    wide_single = work / "wide-single-slot"
    run(sys.executable, TOOL / "generate.py", manifest, netlist, wide_single,
        "--select", "burst_service/sram0/*.count")
    wide_cases = json.loads((wide_single / "plan.json").read_text())["checks"]
    assert len(wide_cases) == 2
    wide_properties = (wide_single / "properties.sv").read_text()
    for label in ("one_head_offer", "read_tail_after_pop"):
        assert wide_properties.count(f"{label}: assume property") == len(wide_cases)
    for case in wide_cases:
        assert case["connections"]["read_tail"]["rtl"] in case["cutpoints"]
        assert case["connections"]["read_pop"]["rtl"] not in case["cutpoints"]
        assert "read_response_retires" not in case["assertions"]
        assert "read_tail_retires" not in case["assertions"]

    report = work / "wide-slot-report.yaml"
    report.write_text(wide_config.replace("name: sram0, clock_domain:",
                                          "name: sram0, timeout: {cycles: 16, on_expiry: report}, clock_domain:"))
    report_dut, report_proof = work / "report-dut", work / "report-proof"
    run(cli, "generate", report, "--verify-manifest", "--out-dir", report_dut)
    run(sys.executable, TOOL / "generate.py",
        *report_dut.glob("*.verify_manifest.json"), *report_dut.glob("*.netlist.txt"),
        report_proof, "--select", "burst_service/sram0/pool.count")
    report_case, = json.loads((report_proof / "plan.json").read_text())["checks"]
    assert "read_tail_retires" in report_case["assertions"]
    assert "read_tail_returned" in report_case["covers"]
    assert report_case["connections"]["read_tail"]["rtl"] in report_case["cutpoints"]
    assert report_case["connections"]["read_release"]["rtl"] not in report_case["cutpoints"]

    run(sys.executable, TOOL / "generate.py",
        *dut.glob("*.verify_manifest.json"), *dut.glob("*.netlist.txt"), work / "single-slot",
        "--select", "burst_service/sram0/pool.count")
    single, = json.loads((work / "single-slot" / "plan.json").read_text())["checks"]
    assert {"retirement", "write_response_retires", "read_response_retires"} <= set(single["assertions"])
    assert "write_reserved" not in single["connections"]


def narrow_source(cli, slang, work):
    work.mkdir()
    config = (FIXTURES / "axi.yaml").read_text()
    fixture = work / "narrow.yaml"
    fixture.write_text(config.replace("max_outstanding: 2}",
                                      "max_outstanding: 2, narrow_bursts: merge_modifiable}", 1))
    dut, proof = work / "dut", work / "proof"
    run(cli, "generate", fixture, "--verify-manifest", "--out-dir", dut)
    run(sys.executable, TOOL / "generate.py", *dut.glob("*.verify_manifest.json"),
        *dut.glob("*.netlist.txt"), proof, "--select", "source/host/request.pool")
    plan = json.loads((proof / "plan.json").read_text())
    source, = plan["checks"]
    assert "narrow_piece_admitted" in source["assertions"]
    assert "narrow_piece_admit" in source["covers"]
    for i in range(2):
        assert source["connections"][f"req{i}_size"]["rtl"] in source["cutpoints"]
    run(slang, "--std", "1800-2017", "--top", plan["top"], *sorted(dut.glob("*.v")),
        proof / "properties.sv", proof / "bind.sv")


def unsupported_pool(cli, work):
    work.mkdir()
    dut, proof = work / "dut", work / "proof"
    run(cli, "generate", ROOT / "examples" / "axi5_atomic.yaml", "--verify-manifest",
        "--out-dir", dut)
    generate = (sys.executable, TOOL / "generate.py", *dut.glob("*.verify_manifest.json"),
                *dut.glob("*.netlist.txt"), proof)
    run(*generate)
    plan = json.loads((proof / "plan.json").read_text())
    assert any(case["case"].startswith("switch/") for case in plan["checks"])
    for name in ("source/cpu/request.pool", "burst_service/mem_native/pool.count"):
        reason = plan["unsupported"][name]
        assert "atomic transactions" in reason
        rejected = subprocess.run([*generate, "--select", name], capture_output=True, text=True)
        assert rejected.returncode == 1 and reason in rejected.stderr


def shared_pipe(cli, work):
    work.mkdir()
    dut, proof = work / "dut", work / "proof"
    run(cli, "generate", ROOT / "examples" / "axi4_axqos_map.yaml", "--verify-manifest",
        "--out-dir", dut)
    name = "pipe/source/s0/pipe/w"
    generate = (sys.executable, TOOL / "generate.py", *dut.glob("*.verify_manifest.json"),
                *dut.glob("*.netlist.txt"), proof)
    run(*generate, "--select", name)
    plan = json.loads((proof / "plan.json").read_text())
    pipe, = plan["checks"]
    assert pipe["connections"]["in_data"]["width"] == 1  # WLAST holds its own bit.
    assert "capacity" in pipe["assertions"]
    reason = plan["unsupported"][name + "/shared_payload"]
    rejected = subprocess.run([*generate, "--select", name + "/shared_payload"],
                              capture_output=True, text=True)
    assert rejected.returncode == 1 and reason in rejected.stderr


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    slang = shutil.which("slang")
    if slang is None:
        parser.exit(1, "slang is required to elaborate the SVA\n")
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="sva-", dir=args.work))
    gather_witness(work / "gather")
    for name in ("lite", "axi"):
        exercise(args.cli, slang, work / name, FIXTURES / (name + ".yaml"))
    clocked_extension(args.cli, slang, work / "clocked")
    dispatch_pool(args.cli, work / "dispatch")
    narrow_source(args.cli, slang, work / "narrow")
    unsupported_pool(args.cli, work / "unsupported")
    shared_pipe(args.cli, work / "shared")


if __name__ == "__main__":
    main()
