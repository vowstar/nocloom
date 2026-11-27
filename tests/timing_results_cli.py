"""Check timing results on the command line: import the results of a design, apply the proposed
stage lists, import the results of the new design and list the paths that still fail. Then import
timing reports with the fingerprint of the analyzed design, and the results of separate read and
write paths."""

import argparse
import json
import re
from pathlib import Path
import subprocess
import tempfile

LINK = "{from: merge, to: branch, transport_word_bytes: 4}"

# Six spans of 100 ps on the request link merge -> branch, which meets every bound with no pipe.
TIMING = """link_timing:
  periods: [{clock_domain: main, period_ps: 1000}]
  stage: {launch_ps: 40, capture_ps: 30, forward_pass_ps: 20, ready_pass_ps: 10}
  links:
    - graph: request
      from: merge
      to: branch
      spans:
        - {side: sender, word_bytes: 32, forward_ps: 100, ready_ps: 100, turn_ps: 100}
        - {side: sender, word_bytes: 16, forward_ps: 100, ready_ps: 100, turn_ps: 100}
        - {side: sender, word_bytes: 8, forward_ps: 100, ready_ps: 100, turn_ps: 100}
        - {side: sender, word_bytes: 4, forward_ps: 100, ready_ps: 100}
        - {side: receiver, word_bytes: 4, forward_ps: 100, ready_ps: 100, turn_ps: 100}
        - {side: receiver, word_bytes: 8, forward_ps: 100, ready_ps: 100, turn_ps: 100}
      allowances:
        sender: {forward_ps: 400, ready_ps: 400, return_ps: 1500}
        receiver: {forward_ps: 400, ready_ps: 400}
        through: {forward_ps: 700, ready_ps: 700}
"""


def run(cli, command, definition, *flags, out=None):
    args = [cli, command, str(definition), *flags]
    if out:
        args += ["--out-dir", str(out)]
    return subprocess.run(args, capture_output=True, text=True, timeout=120, check=False)


def generate(cli, definition, out, *flags):
    done = run(cli, "generate", definition, *flags, out=out)
    assert done.returncode == 0, done.stderr
    return {p.name: p.read_text() for p in sorted(out.iterdir())}


def fingerprint(files):
    return json.loads(files["nocloom_graph.dependency.json"])["fingerprints"]["rtl"]


def merge_branch(report):
    return next(l for l in report["links"]
                if l["graph"] == "request" and l["from"] == "merge" and l["to"] == "branch")


def results(design, *rows, link="link request both merge branch"):
    return "\n".join(["nocloom-timing-results 1", f"design {design}", "unit ps", link,
                      *rows]) + "\n"


def cell(files, resource):
    """The cell that synthesis makes of the first control register of a resource."""
    storage = json.loads(files["nocloom_graph.map.json"])["network"]["storage"]
    return "nl_internal_v" + next(s for s in storage if s["resource"] == resource)["control"][0][6:]


RULE = "-" * 65 + "\n"


def full_report(paths, check, gate):
    """Path blocks as a timing tool writes them with report_checks -format full
    -digits 6, in ns, one worst path for each endpoint. The path of a clock gate latch comes
    first."""
    edge = "rising" if check == "max" else "falling"
    blocks = [
        f"Startpoint: {gate}/_3_\n"
        "            (negative level-sensitive latch clocked by main)\n"
        f"Endpoint: {gate}/_2_\n"
        f"          ({edge} clock gating-check end-point clocked by main)\n"
        f"Path Group: gated clock\nPath Type: {check}\n\n"
        "      Delay        Time   Description\n" + RULE +
        "   1.000000    1.000000   clock main (fall edge)\n"
        "   0.238996    1.238996   clock network delay (propagated)\n"
        f"   0.000000    1.238996 v {gate}/_3_/GN (DLL_X1)\n"
        f"   0.044700    1.283696 ^ {gate}/_3_/Q (DLL_X1)\n"
        "               1.283696   data arrival time\n" + RULE +
        "               0.044700   slack (MET)\n\n\n"]
    for start, end, slack in paths:
        arrival = 0.772235
        required = arrival + slack if check == "max" else arrival - slack
        state = "MET" if slack >= 0 else "VIOLATED"
        blocks.append(
            f"Startpoint: {start}\n"
            "            (rising edge-triggered flip-flop clocked by main)\n"
            f"Endpoint: {end}\n"
            "          (rising edge-triggered flip-flop clocked by main)\n"
            f"Path Group: main\nPath Type: {check}\n\n"
            "      Delay        Time   Description\n" + RULE +
            "   0.000000    0.000000   clock main (rise edge)\n"
            "   0.246260    0.246260   clock network delay (propagated)\n"
            f"   0.000000    0.246260 ^ {start}/CK (DFFR_X2)\n"
            f"   0.134455    0.380716 ^ {start}/Q (DFFR_X2)\n"
            "   0.391519    0.772235 ^ max_cap14/Z (BUF_X4)\n"
            f"   0.000000    0.772235 v {end}/D (DFFR_X1)\n"
            f"               {arrival:.6f}   data arrival time\n\n"
            f"               {required:.6f}   data required time\n" + RULE +
            f"               {required:.6f}   data required time\n"
            f"              -{arrival:.6f}   data arrival time\n" + RULE +
            f"               {slack:.6f}   slack ({state})\n\n\n")
    return "".join(blocks)


def numbers(rtl):
    """The numbers of every name nl_internal_v<number> of an RTL text."""
    return {int(n) for n in re.findall(r"nl_internal_v(\d+)", rtl)}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True)
    parser.add_argument("--examples", required=True)
    parser.add_argument("--work", required=True)
    args = parser.parse_args()
    root = Path(args.work).resolve()
    root.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="nocloom-timing-results-", dir=root))
    example = (Path(args.examples) / "axi4_graph.yaml").read_text()
    assert LINK in example
    base = work / "base.yaml"
    base.write_text(example + TIMING)

    # 1. The design as written: no results, the estimates meet every bound.
    plain = generate(args.cli, base, work / "plain", "--path-report")
    first = json.loads(plain["nocloom_graph.path_report.json"])
    assert first["plan"]["status"] == "met" and not first["plan"]["links"], first["plan"]
    assert "timing_results" not in first

    # 2. Its results: the path through the link fails setup in one mode and hold in another.
    measured = work / "base.results"
    measured.write_text(results(
        fingerprint(plain), "mode func",
        "path sender_end receiver_end setup_slack_ps=-500 hold_slack_ps=20",
        "mode scan", "path sender_end receiver_end setup_slack_ps=300 hold_slack_ps=-7"))
    valid = run(args.cli, "validate", base, "--timing-results", str(measured), "--path-report")
    assert valid.returncode == 0 and valid.stdout == "Definition is valid\n", valid.stderr
    imported = generate(args.cli, base, work / "imported", "--path-report",
                        "--timing-results", str(measured))
    # Results change the path report alone, and the same input gives the same bytes.
    for name, text in plain.items():
        assert (imported[name] == text) == (name != "nocloom_graph.path_report.json"), name
    again = generate(args.cli, base, work / "again", "--path-report",
                     "--timing-results", str(measured))
    assert again == imported
    report = json.loads(imported["nocloom_graph.path_report.json"])
    link = merge_branch(report)
    assert link["timing"]["source"] == "mixed", link["timing"]["source"]
    assert link["timing"]["status"] == "unmet"
    failures = report["timing_results"]["failures"]
    assert [(f["mode"], f["check"], f["slack_ps"]) for f in failures] == [
        ("func", "setup", -500), ("scan", "hold", -7)], failures
    plan = report["plan"]
    assert plan["status"] == "met" and len(plan["links"]) == 1, plan
    assert plan["links"][0]["pipe_cycles_added"] >= 1

    # 3. Apply the proposal: the stage lists go into the definition. It is another design.
    stages = json.dumps(plan["links"][0]["stages"])
    planned = work / "planned.yaml"
    planned.write_text((example + TIMING).replace(LINK, LINK[:-1] + f", stages: {stages}}}"))
    stale = run(args.cli, "validate", planned, "--timing-results", str(measured))
    assert stale.returncode == 1 and stale.stdout == "", stale
    assert stale.stderr.startswith(f"{measured}:2:8: NCL_TIMING_RESULT_DESIGN "
                                   "[timing_results.design]: "), stale.stderr
    after = generate(args.cli, planned, work / "after", "--path-report")
    assert fingerprint(after) != fingerprint(plain)
    stage_names = [s["name"] for s in merge_branch(json.loads(
        after["nocloom_graph.path_report.json"]))["stages"] if s["kind"] == "pipe"]
    assert stage_names, "the planned design has pipes"

    # 4. The results of the new design. Each half of the cut path meets setup. One hold check
    # still fails, and the report lists it. The plan asks for no more stages.
    rows = ["mode func",
            f"path sender_end {stage_names[0]} setup_slack_ps=120 hold_slack_ps=15",
            f"path {stage_names[-1]} receiver_end setup_slack_ps=90",
            "mode scan",
            f"path sender_end {stage_names[0]} setup_slack_ps=400 hold_slack_ps=-7"]
    remeasured = work / "planned.results"
    remeasured.write_text(results(fingerprint(after), *rows))
    checked = generate(args.cli, planned, work / "checked", "--path-report",
                       "--timing-results", str(remeasured))
    report = json.loads(checked["nocloom_graph.path_report.json"])
    assert report["plan"]["status"] == "met" and not report["plan"]["links"], report["plan"]
    assert [(f["from"], f["to"], f["mode"], f["check"], f["slack_ps"])
            for f in report["timing_results"]["failures"]] == [
                ("sender_end", stage_names[0], "scan", "hold", -7)]
    paths = merge_branch(report)["timing"]["paths"]
    entry = next(p for p in paths if p["from"] == "sender_end" and p["to"] == stage_names[0]
                 and p["signal"] == "forward")
    assert [r["setup_slack_ps"] for r in entry["results"]] == [120, 400], entry
    assert any(p["results"] is None for p in paths), "a path without results is unknown"

    # 5. Faults of a results file are located.
    broken = work / "broken.results"
    broken.write_text(results(fingerprint(plain), "mode func",
                              "path sender_end nowhere setup_slack_ps=1").replace("unit ps",
                                                                                  "unit ns"))
    bad = run(args.cli, "validate", base, "--timing-results", str(broken))
    assert bad.returncode == 1 and bad.stderr.startswith(
        f"{broken}:3:6: NCL_TIMING_RESULT [timing_results.unit]"), bad.stderr
    broken.write_text(results(fingerprint(plain), "mode func",
                              "path sender_end nowhere setup_slack_ps=1"))
    bad = run(args.cli, "validate", base, "--timing-results", str(broken))
    assert bad.returncode == 1 and bad.stderr.startswith(
        f"{broken}:6:17: NCL_TIMING_RESULT [timing_results.links[0].paths[0].to]"), bad.stderr

    # 6. A static timing tool writes setup.rpt and hold.rpt with report_checks -format full
    # -digits 6. The import takes the reports and fingerprints.rtl of the dependency file of the
    # analyzed design. Synthesis may name a register after a wire, as when it recodes a state
    # register; that register is a cell of the design.
    flow = work / "flow"
    (flow / "route").mkdir(parents=True)
    gate = next(line.split()[1] for line in after["nocloom_graph.v"].splitlines()
                if line.startswith("nocloom_clock_gate "))
    first, last = cell(after, stage_names[0]), cell(after, stage_names[-1])
    stored = {value for s in json.loads(after["nocloom_graph.map.json"])["network"]["storage"]
              for value in s["control"] + s["payload"]}
    wire = next(line.split()[1].rstrip(";") for line in after["nocloom_graph.v"].splitlines()
                if re.fullmatch(r"wire nl_internal_v\d+;", line)
                and "value/" + line.split()[1][13:-1] not in stored)
    (flow / "route/setup.rpt").write_text(full_report(
        [(f"{first}_reg", f"{last}[3]_reg", -0.0425), (f"{first}_reg", f"{wire}_reg", -0.0101)],
        "max", gate))
    (flow / "route/hold.rpt").write_text(full_report([(f"{first}_reg", f"{last}_reg", 0.0081)],
                                                     "min", gate))
    flags = ["--path-report", "--timing-report", f"func={flow / 'route/setup.rpt'}",
             "--timing-report", f"func={flow / 'route/hold.rpt'}", "--timing-unit", "ns"]
    recorded = fingerprint(after)
    placed = generate(args.cli, planned, work / "placed", *flags, "--timing-design", recorded)
    report = json.loads(placed["nocloom_graph.path_report.json"])
    assert merge_branch(report)["result_paths"] == [
        {"mode": "func", "from": stage_names[0], "to": stage_names[-1],
         "setup_slack_ps": -43, "hold_slack_ps": 8}], merge_branch(report)["result_paths"]
    summary = report["timing_results"]
    assert summary["design"] == fingerprint(after), summary
    assert summary["unknown_registers"] == [] and summary["unplaced_paths"] == 3, summary
    assert [f["to"] for f in summary["unplaced_failures"]] == [f"{wire}_reg"], summary
    # Reports of the first design name registers that the planned design also has, so only the
    # fingerprint shows that they are of another design.
    early = work / "early"
    (early / "route").mkdir(parents=True)
    source, target = cell(plain, "source/s2/pipe/ar"), cell(plain, "burst_service/t1/write")
    assert {int(c[13:]) for c in (source, target)} <= numbers(after["nocloom_graph.v"])
    (early / "route/setup.rpt").write_text(full_report([(f"{source}_reg", f"{target}_reg",
                                                         -0.2)], "max", gate))
    old = ["--timing-report", f"func={early / 'route/setup.rpt'}", "--timing-unit", "ns"]
    stale = run(args.cli, "validate", planned, *old, "--timing-design", fingerprint(plain))
    assert stale.returncode == 1 and stale.stderr.startswith(
        "NCL_TIMING_RESULT_DESIGN [timing_results.design]: The reports are of design "
        f"{fingerprint(plain)}."), stale.stderr
    typed = run(args.cli, "validate", planned, *old, "--timing-design", fingerprint(after))
    assert typed.returncode == 0, typed.stderr
    other = run(args.cli, "validate", planned, *flags, "--timing-design", fingerprint(plain))
    assert other.returncode == 1 and "NCL_TIMING_RESULT_DESIGN" in other.stderr, other.stderr
    # A path in place of a fingerprint names no design.
    path = run(args.cli, "validate", planned, *flags, "--timing-design", str(flow / "none.json"))
    assert path.returncode == 1 and "NCL_TIMING_RESULT_DESIGN" in path.stderr, path.stderr
    # A register whose number no name of the RTL has.
    beyond = f"nl_internal_v{max(numbers(after['nocloom_graph.v'])) + 1}_reg"
    (flow / "route/other.rpt").write_text(full_report([(f"{first}_reg", beyond, -0.01)], "max",
                                                      gate))
    foreign = run(args.cli, "validate", planned, "--timing-report",
                  f"func={flow / 'route/other.rpt'}", "--timing-unit", "ns", "--timing-design",
                  recorded)
    assert foreign.returncode == 1 and f"the first {beyond}." in foreign.stderr, foreign.stderr

    # 7. Usage errors, in both commands: the unit and the design belong to timing reports, a
    # report needs both, and results and reports exclude each other.
    report_flag = ["--timing-report", f"func={flow / 'route/setup.rpt'}"]
    for wrong in (["--timing-unit", "ns"], ["--timing-design", recorded],
                  [*report_flag, "--timing-unit", "ns"],
                  [*report_flag, "--timing-design", recorded],
                  ["--timing-results", str(remeasured), "--timing-unit", "ns"],
                  ["--timing-results", str(remeasured), "--timing-design", recorded],
                  [*flags, "--timing-design", recorded, "--timing-results", str(remeasured)]):
        for command in ("validate", "generate"):
            usage = run(args.cli, command, planned, *wrong,
                        out=work / "never" if command == "generate" else None)
            assert usage.returncode == 2 and usage.stdout == "", (command, wrong, usage)
            # A results file excludes each option of timing reports by itself.
            if wrong[0] == "--timing-results" and len(wrong) == 4:
                assert f"--timing-results excludes {wrong[2]}" in usage.stderr, usage.stderr
    assert not (work / "never").exists()

    # 8. Separate read and write paths: one results line for each hardware link of a configured
    # link, named by its direction.
    separate = work / "separate.yaml"
    separate.write_text("read_write: separate\n" + example + TIMING)
    both = generate(args.cli, separate, work / "separate", "--path-report")
    rows = ["mode func", "path sender_end receiver_end setup_slack_ps=-500"]
    split = work / "separate.results"
    split.write_text(results(fingerprint(both), *rows, link="link request reads merge branch"))
    checked = generate(args.cli, separate, work / "split", "--path-report", "--timing-results",
                       str(split))
    report = json.loads(checked["nocloom_graph.path_report.json"])
    assert [f["link"] for f in report["timing_results"]["failures"]] == [
        "rreq/rreq_node4>rreq_node0"], report["timing_results"]
    assert report["plan"]["status"] == "met" and report["plan"]["links"], report["plan"]
    split.write_text(results(fingerprint(both), *rows))
    bad = run(args.cli, "validate", separate, "--timing-results", str(split))
    assert bad.returncode == 1 and bad.stderr.startswith(
        f"{split}:4:14: NCL_TIMING_RESULT [timing_results.links[0].carries]"), bad.stderr
    print("timing results CLI checks passed")


if __name__ == "__main__":
    main()
