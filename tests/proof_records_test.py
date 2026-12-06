#!/usr/bin/env python3
"""Unit tests for proof_records.py and formal_claims_test.py --records."""

import argparse
import copy
import subprocess
import sys
from unittest.mock import patch
import tempfile
from pathlib import Path

sys.dont_write_bytecode = True

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import proof_records as pr  # noqa: E402
import run_formal2 as rf2  # noqa: E402


def sample_inputs(model_file):
    return pr.build_inputs(
        module_text="module dut(input clk); endmodule\n",
        harness_text="module harness; SAMPLE: assert(1'b1); endmodule\n",
        definition_text="schema_version: 10\nname: sample\n",
        generator_commit="0123456789abcdef0123456789abcdef01234567",
        generator_dirty=False,
        model_files=pr.hash_model_files([model_file], root=model_file.parent),
        assumptions=["rst_n_at_cycle_0", "valid_holds_under_stall"],
        tool_name="sby",
        tool_ver="sby 0.44",
        tool_options={"mode": "prove", "engine": "abc pdr"},
    )


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--source", type=Path, required=True)
    ap.add_argument("--build", type=Path, required=True)
    ap.add_argument("--work", type=Path, required=True)
    args = ap.parse_args()

    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    run_dir = Path(tempfile.mkdtemp(prefix="run-", dir=work))
    model_file = run_dir / "model.sv"
    model_file.write_text("// model v1\n", encoding="utf-8")

    harness = "always @(posedge clk) begin\n  A0: assert(valid || !busy);\n  assert(ready || hold);\nend\n"
    stmt = pr.extract_assertions(harness)
    assert "A0: assert(valid || !busy);" in stmt and "assert(ready || hold);" in stmt, stmt

    assert [pr.sby_status(s) for s in ("PASS", "FAIL", "UNKNOWN", "TIMEOUT", "ERROR")] == [
        "PROVED", "FAILED", "UNKNOWN", "TIMEOUT", "ERROR"]

    import tracked_item_formal as tracked
    for label, effect, expected in (
        ("timeout", subprocess.TimeoutExpired("sby", 1, output=b"partial log"), "TIMEOUT"),
        ("missing", FileNotFoundError("sby unavailable"), "ERROR"),
        ("empty", None, "ERROR"),
    ):
        task = run_dir / label
        if label == "empty":
            (task / "task").mkdir(parents=True)
            (task / "task/status").write_text("")
        with patch.object(subprocess, "run", side_effect=effect,
                          return_value=subprocess.CompletedProcess("sby", 0, "", "")):
            result = tracked.write_and_run_sby(task, "dut", "module dut; endmodule")
        assert result["status"] == expected, result
        if effect:
            assert Path(result["log"]).read_text()
    inputs = sample_inputs(model_file)
    instance = {
        "wide_bytes": 128,
        "narrow_bytes": 64,
        "ratio": "2:1",
        "payload_bits": 1184,
    }
    base_rec = pr.build_record(
        property_name="adapter.byte_conservation",
        statement=stmt,
        instance=instance,
        inputs=inputs,
        status="PROVED",
        bounded=False,
        engine="abc pdr",
        seconds=1.25,
    )
    assert pr.validate_record(base_rec) == [], pr.validate_record(base_rec)

    # Identical inputs and instance allow reuse via can_reuse and find_reusable.
    assert pr.can_reuse(
        base_rec,
        property_name="adapter.byte_conservation",
        statement=stmt,
        instance=instance,
        inputs=inputs,
    )
    assert pr.find_reusable(
        [base_rec],
        property_name="adapter.byte_conservation",
        statement=stmt,
        instance=instance,
        inputs=inputs,
    ) is base_rec

    # Every single input field change must invalidate reuse.
    changes = [
        ("module_text", dict(module_text="module dut(input clk, input x); endmodule\n")),
        ("harness_text", dict(harness_text="module harness; SAMPLE: assert(1'b0); endmodule\n")),
        ("definition_text", dict(definition_text="schema_version: 10\nname: other\n")),
        ("generator_commit", dict(generator_commit="fedcba9876543210fedcba9876543210fedcba98")),
        ("generator_dirty", dict(generator_dirty=True)),
        ("assumptions", dict(assumptions=["rst_n_at_cycle_0"])),
        ("tool_name", dict(tool_name="lean")),
        ("tool_ver", dict(tool_ver="sby 0.45")),
        ("tool_options", dict(tool_options={"mode": "bmc", "depth": 20})),
    ]
    for label, override in changes:
        kwargs = dict(
            module_text="module dut(input clk); endmodule\n",
            harness_text="module harness; SAMPLE: assert(1'b1); endmodule\n",
            definition_text="schema_version: 10\nname: sample\n",
            generator_commit="0123456789abcdef0123456789abcdef01234567",
            generator_dirty=False,
            model_files=pr.hash_model_files([model_file], root=model_file.parent),
            assumptions=["rst_n_at_cycle_0", "valid_holds_under_stall"],
            tool_name="sby",
            tool_ver="sby 0.44",
            tool_options={"mode": "prove", "engine": "abc pdr"},
        )
        kwargs.update(override)
        changed = pr.build_inputs(**kwargs)
        assert changed["inputs_sha256"] != inputs["inputs_sha256"], label
        assert not pr.can_reuse(
            base_rec,
            property_name="adapter.byte_conservation",
            statement=stmt,
            instance=instance,
            inputs=changed,
        ), f"reuse survived change to {label}"

    # Changing a model file invalidates reuse.
    model_file_v2 = run_dir / "model_v2.sv"
    model_file_v2.write_text("// model v2\n", encoding="utf-8")
    changed_model = pr.build_inputs(
        module_text="module dut(input clk); endmodule\n",
        harness_text="module harness; SAMPLE: assert(1'b1); endmodule\n",
        definition_text="schema_version: 10\nname: sample\n",
        generator_commit="0123456789abcdef0123456789abcdef01234567",
        generator_dirty=False,
        model_files={"model.sv": pr.sha256_file(model_file_v2)},
        assumptions=["rst_n_at_cycle_0", "valid_holds_under_stall"],
        tool_name="sby",
        tool_ver="sby 0.44",
        tool_options={"mode": "prove", "engine": "abc pdr"},
    )
    assert not pr.can_reuse(
        base_rec,
        property_name="adapter.byte_conservation",
        statement=stmt,
        instance=instance,
        inputs=changed_model,
    ), "reuse survived model file change"

    # Statement or instance change invalidates reuse.
    assert not pr.can_reuse(
        base_rec,
        property_name="adapter.byte_conservation",
        statement="A0: assert(1'b1);",
        instance=instance,
        inputs=inputs,
    )
    other_instance = dict(instance, payload_bits=592)
    assert not pr.can_reuse(
        base_rec,
        property_name="adapter.byte_conservation",
        statement=stmt,
        instance=other_instance,
        inputs=inputs,
    )

    # Dependent record chains: changing a dependency invalidates reuse.
    comp_rec = pr.build_record(
        property_name="link.chain_conservation",
        statement="theorem checkLinkChain_conserves",
        instance={"stages": 3, "start_bytes": 128, "end_bytes": 32},
        inputs=inputs,
        status="PROVED",
        bounded=False,
        engine="lean 4.24.0",
        seconds=0.42,
        depends=[base_rec],
    )
    assert pr.validate_record(comp_rec) == []
    assert pr.can_reuse(
        comp_rec,
        property_name="link.chain_conservation",
        statement="theorem checkLinkChain_conserves",
        instance={"stages": 3, "start_bytes": 128, "end_bytes": 32},
        inputs=inputs,
        depends=[base_rec],
    )
    alt_base = pr.build_record(
        property_name="adapter.byte_conservation",
        statement=stmt,
        instance=other_instance,
        inputs=inputs,
        status="PROVED",
        bounded=False,
        engine="abc pdr",
        seconds=1.1,
    )
    assert not pr.can_reuse(
        comp_rec,
        property_name="link.chain_conservation",
        statement="theorem checkLinkChain_conserves",
        instance={"stages": 3, "start_bytes": 128, "end_bytes": 32},
        inputs=inputs,
        depends=[alt_base],
    )

    # Tampered record fails validation and reuse.
    tampered = copy.deepcopy(base_rec)
    tampered["instance"]["payload_bits"] = 592
    assert pr.validate_record(tampered), "tampered instance passed validation"
    assert not pr.can_reuse(
        tampered,
        property_name="adapter.byte_conservation",
        statement=stmt,
        instance=other_instance,
        inputs=inputs,
    )

    # Bounded and non-proved records.
    bounded_rec = pr.build_record(
        property_name="fifo.order",
        statement="ORDER: assert(out_bit == expected);",
        instance={"depth": 10, "payload_bits": 1184, "clock_profile": "async_1_1.37"},
        inputs=inputs,
        status="PROVED",
        bounded=True,
        bound=20,
        engine="abc bmc3",
        seconds=3.5,
    )
    assert pr.validate_record(bounded_rec) == []
    failed_rec = pr.build_record(
        property_name="adapter.control_fault",
        statement="FAULT: assert(1'b0);",
        instance=instance,
        inputs=inputs,
        status="FAILED",
        bounded=True,
        bound=12,
        engine="abc bmc3",
        seconds=0.3,
    )
    assert not pr.can_reuse(
        failed_rec,
        property_name="adapter.control_fault",
        statement="FAULT: assert(1'b0);",
        instance=instance,
        inputs=inputs,
    )

    # Current-tree consistency checks (model file hashes, module hash, dirty state).
    assert pr.check_current_tree(
        [base_rec], run_dir, module_hasher=lambda _r: inputs["module_sha256"], check_git=False
    ) == []
    mod_mismatch = pr.check_current_tree(
        [base_rec], run_dir, module_hasher=lambda _r: "0" * 64, check_git=False
    )
    assert any("module_sha256 mismatch" in e for e in mod_mismatch), mod_mismatch
    model_file.write_text("// model edited\n", encoding="utf-8")
    file_mismatch = pr.check_current_tree(
        [base_rec], run_dir, module_hasher=lambda _r: inputs["module_sha256"], check_git=False
    )
    assert any("model file model.sv hash mismatch" in e for e in file_mismatch), file_mismatch
    model_file.write_text("// model v1\n", encoding="utf-8")

    # Round-trip write/load and formal_claims_test.py --records integration.
    rec_path = run_dir / "proof_records.json"
    pr.write_records(rec_path, [base_rec, comp_rec, bounded_rec])
    loaded = pr.load_records(rec_path)
    assert len(loaded) == 3
    assert pr.check_record_set(
        loaded,
        required_properties=("adapter.byte_conservation", "link.chain_conservation"),
    ) == []

    claims_script = args.source / "tests" / "formal_claims_test.py"
    ok = subprocess.run(
        [
            sys.executable,
            str(claims_script),
            "--source",
            str(args.source),
            "--build",
            str(args.build),
            "--records",
            str(rec_path),
            "--require-property",
            "adapter.byte_conservation",
            "--require-property",
            "link.chain_conservation",
        ],
        capture_output=True,
        text=True,
        timeout=60,
    )
    assert ok.returncode == 0, ok.stdout + ok.stderr

    # Current-tree module hash recomputation via formal_claims_test.py --check-tree.
    fixture = args.build / "tests" / "nocloom_formal2_fixture"
    assert fixture.is_file(), f"missing fixture {fixture}"
    gen_dir = run_dir / "formal2_check"
    subprocess.run([str(fixture), "adapter", "8", "4", str(gen_dir)], check=True, timeout=60)
    mods = rf2.split_modules((gen_dir / "adapter.v").read_text(encoding="utf-8"))
    top_name = "nocloom_request_serializer_8x4"
    live_inputs = pr.build_inputs(
        module_text=mods[top_name],
        harness_text="LIVE: assert(1'b1);",
        generator_commit=pr.git_commit(args.source),
        generator_dirty=pr.git_dirty(args.source),
        model_files=pr.hash_model_files([args.source / "tests/run_formal2.py"], root=args.source),
        assumptions=["reset_cycle_0"],
        tool_name="sby",
        tool_ver="sby",
        tool_options={"mode": "prove", "depth": 12, "engine": "smtbmc z3"},
    )
    live_rec = pr.build_record(
        property_name="adapter_axioms.serializer",
        statement="LIVE: assert(1'b1);",
        instance={"kind": "formal2_adapter", "wide_bytes": 8, "narrow_bytes": 4,
                  "ratio": "2:1", "top": top_name},
        inputs=live_inputs,
        status="PROVED",
        bounded=False,
        engine="smtbmc z3",
        seconds=0.5,
    )
    live_path = run_dir / "live_records.json"
    pr.write_records(live_path, [live_rec])
    tree_ok = subprocess.run(
        [
            sys.executable,
            str(claims_script),
            "--source",
            str(args.source),
            "--build",
            str(args.build),
            "--work",
            str(run_dir / "claims_work"),
            "--records",
            str(live_path),
            "--check-tree",
            "--require-property",
            "adapter_axioms.serializer",
        ],
        capture_output=True,
        text=True,
        timeout=60,
    )
    assert tree_ok.returncode == 0, tree_ok.stdout + tree_ok.stderr

    # Re-signed record with stale module_sha256 must fail --check-tree.
    stale_inputs = pr.build_inputs(
        module_text="module stale; endmodule\n",
        harness_text="LIVE: assert(1'b1);",
        generator_commit=pr.git_commit(args.source),
        generator_dirty=pr.git_dirty(args.source),
        model_files=pr.hash_model_files([args.source / "tests/run_formal2.py"], root=args.source),
        assumptions=["reset_cycle_0"],
        tool_name="sby",
        tool_ver="sby",
        tool_options={"mode": "prove", "depth": 12, "engine": "smtbmc z3"},
    )
    stale_rec = pr.build_record(
        property_name="adapter_axioms.serializer",
        statement="LIVE: assert(1'b1);",
        instance={"kind": "formal2_adapter", "wide_bytes": 8, "narrow_bytes": 4,
                  "ratio": "2:1", "top": top_name},
        inputs=stale_inputs,
        status="PROVED",
        bounded=False,
        engine="smtbmc z3",
        seconds=0.5,
    )
    stale_path = run_dir / "stale_records.json"
    pr.write_records(stale_path, [stale_rec])
    tree_bad = subprocess.run(
        [
            sys.executable,
            str(claims_script),
            "--source",
            str(args.source),
            "--build",
            str(args.build),
            "--work",
            str(run_dir / "claims_stale"),
            "--records",
            str(stale_path),
            "--check-tree",
        ],
        capture_output=True,
        text=True,
        timeout=60,
    )
    assert tree_bad.returncode != 0 and "module_sha256 mismatch" in tree_bad.stdout, (
        tree_bad.stdout + tree_bad.stderr
    )

    # Missing dependency fails formal_claims_test.py --records.
    broken_path = run_dir / "broken_records.json"
    pr.write_records(broken_path, [comp_rec])
    bad = subprocess.run(
        [
            sys.executable,
            str(claims_script),
            "--source",
            str(args.source),
            "--build",
            str(args.build),
            "--records",
            str(broken_path),
        ],
        capture_output=True,
        text=True,
        timeout=60,
    )
    assert bad.returncode != 0 and "missing dependency" in bad.stdout, bad.stdout + bad.stderr

    # Missing required property fails formal_claims_test.py --records.
    miss = subprocess.run(
        [
            sys.executable,
            str(claims_script),
            "--source",
            str(args.source),
            "--build",
            str(args.build),
            "--records",
            str(rec_path),
            "--require-property",
            "missing.claim",
        ],
        capture_output=True,
        text=True,
        timeout=60,
    )
    assert miss.returncode != 0 and "missing.claim" in miss.stdout, miss.stdout + miss.stderr
    print("PASS proof_records")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
