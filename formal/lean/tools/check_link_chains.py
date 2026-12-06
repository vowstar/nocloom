#!/usr/bin/env python3
"""Check every link stage chain of generated networks against Lean QueueComposition.

Generates map and path reports for all YAML examples under examples/ plus a
wide-word (128/64/32-byte) staged and clocked network, verifies that every link
chain in network.link_stages and the path report satisfies checkLinkChain by
Lean kernel `decide +kernel`, verifies that a broken chain is rejected on its
exact theorem, and writes a validated proof record.
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.dont_write_bytecode = True

WIDE_STAGED_YAML = """schema_version: 10
name: wide_link_chains
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains:
  - {name: fast, clock_port: clk_fast, reset_port: reset_n, test_port: test, period_ps: 10000}
  - {name: slow, clock_port: clk_slow, reset_port: reset_n, test_port: test, period_ps: 13700}
initiators:
  - {name: s1024, clock_domain: fast, protocol: axi4, data_width: 1024, id_width: 2, len_width: 8}
  - {name: s32, clock_domain: slow, protocol: axi4, data_width: 32, id_width: 2, len_width: 8}
targets:
  - {name: t1024, clock_domain: slow, protocol: axi4, data_width: 1024, len_width: 8, attributes: amba,
     mappings: [{base: '0x0', size: '0x10000'}]}
  - {name: t32, clock_domain: fast, protocol: axi4, data_width: 32, len_width: 8, attributes: amba,
     mappings: [{base: '0x10000', size: '0x10000'}]}
connectivity: all
topology:
  request:
    nodes:
      - {name: a, clock_domain: fast, transport_word_bytes: 128}
      - {name: b, clock_domain: slow, transport_word_bytes: 64}
      - {name: c, clock_domain: fast, transport_word_bytes: 32}
    links:
      - from: a
        to: b
        transport_word_bytes: 128
        stages:
          - {side: sender, word_bytes: 128, pipes: [{slice: half}]}
          - {side: receiver, word_bytes: 64, pipes: [{slice: forward}]}
      - from: b
        to: c
        transport_word_bytes: 32
        stages:
          - {side: sender, word_bytes: 64, pipes: [{slice: backward}]}
          - {side: receiver, word_bytes: 32, pipes: [{slice: full}]}
      - from: c
        to: a
        transport_word_bytes: 64
        stages:
          - {side: sender, word_bytes: 64, pipes: [{slice: forward}]}
          - {side: receiver, word_bytes: 128, pipes: [{slice: half}]}
    entries:
      - {endpoint: s1024, node: a}
      - {endpoint: s32, node: c}
    exits:
      - {endpoint: t1024, node: b}
      - {endpoint: t32, node: c}
  response: mirror
  routes:
    - {initiator: s1024, target: t1024, request: [a, b], response: [b, a]}
    - {initiator: s1024, target: t32, request: [a, b, c], response: [c, b, a]}
    - {initiator: s32, target: t1024, request: [c, a, b], response: [b, a, c]}
    - {initiator: s32, target: t32, request: [c], response: [c]}
output: {backend: verilog, language: verilog_2001}
"""


def _switch_words(mapping):
    out = {}
    topo = mapping["definition"].get("topology")
    if not topo:
        return out
    for graph in ("request", "response"):
        if graph not in topo:
            continue
        for node in topo[graph]["nodes"]:
            if "transport_word_bytes" not in node:
                raise KeyError(
                    f"missing transport_word_bytes for topology.{graph} node {node.get('name')}"
                )
            w = node["transport_word_bytes"]
            if not isinstance(w, int) or isinstance(w, bool) or w <= 0:
                raise ValueError(f"invalid transport_word_bytes {w!r} on node {node.get('name')}")
            out[(graph, node["name"])] = w
            if "hardware_node" in node:
                out[(graph, node["hardware_node"])] = w
    return out


def _crossing_depths(mapping):
    out = {}
    cdc = mapping["network"].get("cdc")
    if not cdc:
        return out
    if "cuts" not in cdc or not isinstance(cdc["cuts"], list):
        raise KeyError("network.cdc is missing its cuts list")
    for cut in cdc["cuts"]:
        if cut.get("kind") == "related_log":
            continue
        if "name" not in cut or "depth" not in cut:
            raise KeyError(f"crossing cut record is missing name or depth: {cut!r}")
        depth = cut["depth"]
        if not isinstance(depth, int) or isinstance(depth, bool) or depth < 0:
            raise ValueError(f"invalid crossing depth {depth!r} for cut {cut['name']}")
        out[cut["name"]] = depth
    return out


def _normalize_stage(stage, cur_word, depths):
    kind = stage["kind"]
    if kind == "pipe":
        w = stage["word_bytes"]
        return ("pipe", w, w, stage["slots"]), w
    if kind == "serializer":
        return ("serializer", stage["wide_bytes"], stage["narrow_bytes"], 1), stage["narrow_bytes"]
    if kind == "deserializer":
        return ("deserializer", stage["narrow_bytes"], stage["wide_bytes"], 1), stage["wide_bytes"]
    if kind == "crossing":
        name = stage["name"]
        if name not in depths:
            raise KeyError(f"crossing stage {name!r} has no cut depth in network.cdc.cuts")
        return ("crossing", cur_word, cur_word, depths[name]), cur_word
    raise ValueError(f"unsupported stage kind {kind}")


def extract_chains(mapping, path_report):
    """Extract (link_id, start_word, end_word, stages) tuples from map and path report."""
    sw_words = _switch_words(mapping)
    depths = _crossing_depths(mapping)
    chains = []
    # 1. Every entry in network.link_stages (explicitly staged switch links).
    for entry in mapping["network"].get("link_stages", []):
        start_w = entry["sender_words"][0]
        end_w = entry["receiver_words"][-1]
        cur = start_w
        st = []
        for s in entry["stages"]:
            item, cur = _normalize_stage(s, cur, depths)
            st.append(item)
        chains.append(("map:" + entry["link"], start_w, end_w, st))

    # 2. Every switch-to-switch link in the path report (covers all examples, staged or not).
    for link in path_report.get("links", []):
        if link["from_kind"] != "switch" or link["to_kind"] != "switch":
            continue
        graph = link["graph"]
        from_key = (graph, link["from"])
        to_key = (graph, link["to"])
        if from_key not in sw_words or to_key not in sw_words:
            raise KeyError(f"missing switch transport_word_bytes for path link {link['link']}")
        start_w = sw_words[from_key]
        end_w = sw_words[to_key]
        cur = start_w
        st = []
        for s in link.get("stages", []):
            item, cur = _normalize_stage(s, cur, depths)
            st.append(item)
        chains.append(("path:" + link["link"], start_w, end_w, st))
    return chains


def _self_test_strict_extraction():
    """Verify missing switch word or crossing depth raises rather than silently defaulting."""
    try:
        _switch_words({"definition": {"topology": {"request": {"nodes": [{"name": "a"}]}}}})
    except KeyError:
        pass
    else:
        raise AssertionError("missing node transport_word_bytes must raise KeyError")

    try:
        _normalize_stage({"kind": "crossing", "name": "cut/missing"}, 64, {})
    except KeyError:
        pass
    else:
        raise AssertionError("missing crossing depth must raise KeyError")


def _lean_stage(item):
    kind, iw, ow, slots = item
    return f"{{ kind := .{kind}, inWord := {iw}, outWord := {ow}, slots := {slots} }}"


def _lean_chain_expr(start_w, end_w, stages):
    body = ", ".join(_lean_stage(s) for s in stages)
    return f"checkLinkChain {start_w} {end_w} [{body}]"


def _run(argv, cwd, log, env=None, timeout=600):
    proc = subprocess.run(
        [str(a) for a in argv],
        cwd=cwd,
        capture_output=True,
        text=True,
        timeout=timeout,
        env=env,
    )
    Path(log).write_text(proc.stdout + proc.stderr, encoding="utf-8")
    return proc


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--source", type=Path, required=True)
    p.add_argument("--cli", type=Path, required=True)
    p.add_argument("--work", type=Path, required=True)
    p.add_argument("--depends-records", type=Path, action="append", default=[])
    p.add_argument("--reuse", action="store_true",
                   help="reuse matching PROVED record from work/proof_records.json")
    args = p.parse_args()

    _self_test_strict_extraction()

    source = args.source.resolve()
    sys.path.insert(0, str(source / "tests"))
    import proof_records as pr  # noqa: E402

    assert shutil.which("lean"), "lean is required for wide_link_chains_lean"
    lean_dir = source / "formal/lean"
    pinned = (lean_dir / "lean-toolchain").read_text(encoding="utf-8").strip().rsplit(":v", 1)[-1]

    base = args.work.resolve()
    base.mkdir(parents=True, exist_ok=True)
    existing_records = []
    if args.reuse and (base / "proof_records.json").is_file():
        existing_records = pr.load_records(base / "proof_records.json")
    work = Path(tempfile.mkdtemp(prefix="link-chains-", dir=base))
    (base / "latest.txt").write_text(str(work) + "\n", encoding="utf-8")

    ver = _run(["lean", "--version"], work, work / "version.log")
    assert ver.returncode == 0 and f"version {pinned}," in ver.stdout, (
        f"Lean {pinned} is required: {ver.stdout}{ver.stderr}"
    )

    # Collect example YAML files plus the wide-word staged/clocked design.
    (work / "gen").mkdir(parents=True, exist_ok=True)
    wide_yaml = work / "wide_link_chains.yaml"
    wide_yaml.write_text(WIDE_STAGED_YAML, encoding="utf-8")
    yamls = sorted((source / "examples").glob("*.yaml"))
    yamls += sorted(
        p for p in (source / "examples/link_loads").glob("*.yaml")
        if not p.name.endswith(".traffic.yaml")
    )
    yamls.append(wide_yaml)

    all_chains = []
    designs_checked = 0
    wide_chains_count = 0
    crossing_stages_seen = 0
    for yaml_path in yamls:
        stem = yaml_path.stem
        out_dir = work / "gen" / f"{designs_checked:03d}_{stem}"
        gen = subprocess.run(
            [str(args.cli), "generate", "--path-report", str(yaml_path), "--out-dir", str(out_dir)],
            capture_output=True,
            text=True,
            timeout=120,
        )
        assert gen.returncode == 0, f"{yaml_path}: {gen.stderr}"
        map_path = next(out_dir.glob("*.map.json"))
        pr_path = next(out_dir.glob("*.path_report.json"))
        mapping = json.loads(map_path.read_text(encoding="utf-8"))
        report = json.loads(pr_path.read_text(encoding="utf-8"))
        chains = extract_chains(mapping, report)
        for cid, sw, ew, st in chains:
            all_chains.append((f"{designs_checked}_{stem}", cid, sw, ew, st))
            if sw >= 64 or ew >= 64 or any(s[1] >= 64 or s[2] >= 64 for s in st):
                wide_chains_count += 1
            crossing_stages_seen += sum(1 for s in st if s[0] == "crossing")
        designs_checked += 1

    assert all_chains, "no link chains extracted"
    assert wide_chains_count >= 6, f"expected >= 6 wide chains, got {wide_chains_count}"
    assert crossing_stages_seen > 0, "expected at least one crossing stage with map cut depth"

    # Emit one Lean file checking every extracted link chain via kernel decide.
    lines = [
        "import GenericNoC.QueueComposition",
        "open GenericNoC.QueueComposition",
        "",
    ]
    for idx, (_design, _cid, sw, ew, st) in enumerate(all_chains):
        expr = _lean_chain_expr(sw, ew, st)
        lines.append(f"theorem chain_{idx} : {expr} = true := by decide +kernel")
    lines.append("")
    good_src = "\n".join(lines)
    good_file = work / "checked_chains.lean"
    good_file.write_text(good_src, encoding="utf-8")

    # Collect dependent proof records (if supplied).
    deps = []
    dep_records = []
    for dpath in args.depends_records:
        if not dpath.exists():
            raise FileNotFoundError(f"dependent proof record file not found: {dpath}")
        for rec in pr.load_records(dpath):
            if rec.get("result", {}).get("status") == "PROVED":
                dep_records.append(rec)
                deps.append(pr.dependency_ref(rec))

    qc_text = (lean_dir / "GenericNoC/QueueComposition.lean").read_text(encoding="utf-8")
    model_files = pr.hash_model_files(
        [
            lean_dir / "GenericNoC/QueueComposition.lean",
            lean_dir / "tools/check_link_chains.py",
        ],
        root=source,
    )
    instance = {
        "kind": "lean_link_chains",
        "designs_checked": designs_checked,
        "chains_checked": len(all_chains),
        "wide_chains_checked": wide_chains_count,
        "crossing_stages_checked": crossing_stages_seen,
        "word_set": [4, 8, 16, 32, 64, 128],
    }
    inputs = pr.build_inputs(
        module_text=qc_text,
        harness_text=good_src,
        definition_text=WIDE_STAGED_YAML,
        generator_commit=pr.git_commit(source),
        generator_dirty=pr.git_dirty(source),
        model_files=model_files,
        assumptions=[
            "model-level composition: each link stage is assumed to satisfy StageEdge, StallChain and ResetSafe",
            "kernel decide checked every extracted link chain from map network.link_stages and path reports",
        ],
        tool_name="lean",
        tool_ver=ver.stdout.strip().splitlines()[0],
        tool_options={"tactic": "decide +kernel", "designs": designs_checked, "chains": len(all_chains)},
    )
    statement = "\n".join(line for line in lines if line.startswith("theorem "))

    reused = None
    if args.reuse:
        reused = pr.find_reusable(
            existing_records,
            property_name="wide_link_chains.composition",
            statement=statement,
            instance=instance,
            inputs=inputs,
            depends=deps,
        )

    if reused is not None:
        record = reused
        elapsed = 0.0
    else:
        # Compile QueueComposition.lean standalone into work/olean (no writes to source tree).
        olean = work / "olean/GenericNoC"
        olean.mkdir(parents=True)
        built = _run(
            ["lean", f"--root={lean_dir}", lean_dir / "GenericNoC/QueueComposition.lean",
             "-o", olean / "QueueComposition.olean"],
            work,
            work / "queue-comp.log",
        )
        assert built.returncode == 0, built.stdout + built.stderr
        env = dict(os.environ, LEAN_PATH=str(work / "olean"))

        # Negative control: a 128 -> 32 link with a missing 128 -> 64 serializer hop must fail.
        bad_lines = [
            "import GenericNoC.QueueComposition",
            "open GenericNoC.QueueComposition",
            "theorem broken_chain : checkLinkChain 128 32 "
            "[{ kind := .pipe, inWord := 128, outWord := 128, slots := 1 }, "
            "{ kind := .serializer, inWord := 64, outWord := 32, slots := 1 }] = true := by decide +kernel",
        ]
        bad_file = work / "broken_chain.lean"
        bad_file.write_text("\n".join(bad_lines) + "\n", encoding="utf-8")

        t0 = time.monotonic()
        res_good = _run(["lean", good_file], work, work / "lean-good.log", env=env, timeout=600)
        elapsed = round(time.monotonic() - t0, 3)
        good_out = res_good.stdout + res_good.stderr
        assert res_good.returncode == 0 and "sorry" not in good_out and not good_out.strip(), good_out[:2000]

        res_bad = _run(["lean", bad_file], work, work / "lean-bad.log", env=env, timeout=120)
        bad_out = res_bad.stdout + res_bad.stderr
        assert res_bad.returncode != 0 and "decide" in bad_out, f"broken chain accepted: {bad_out}"
        bad_err_lines = re.findall(r"broken_chain\.lean:(\d+):\d+: error", bad_out)
        assert bad_err_lines == ["3"], bad_out[:1000]

        record = pr.build_record(
            property_name="wide_link_chains.composition",
            statement=statement,
            instance=instance,
            inputs=inputs,
            status="PROVED",
            bounded=False,
            engine="lean-kernel",
            seconds=elapsed,
            depends=deps,
        )

    rec_path = work / "proof_records.json"
    pr.write_records(rec_path, [record])
    pr.write_records(base / "proof_records.json", [record])
    errs = pr.check_record_set(
        dep_records + [record],
        required_properties=["wide_link_chains.composition"],
    )
    assert not errs, "\n".join(errs)
    print(
        f"WIDE_LINK_CHAINS_PASS designs={designs_checked} chains={len(all_chains)} "
        f"wide_chains={wide_chains_count} crossings={crossing_stages_seen} "
        f"depends={len(deps)} seconds={elapsed} reused={reused is not None}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
