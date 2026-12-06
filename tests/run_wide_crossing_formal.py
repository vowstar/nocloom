#!/usr/bin/env python3
"""Dual tracked-bit formal proofs for wide (592-bit and 1184-bit) asynchronous FIFO crossings.

Uses a two-part decomposition on the actual generated 592- and 1184-bit Verilog:
1. Control and bit-0 order proof (abc pdr unbounded for depths 2, 3, 4 and half-pipe;
   abc pdr unbounded for depth 10 control; abc bmc3 to 18 formal clock ticks for depth 10
   ORDER, OUTPUT_QUALIFIED and STALL_STABLE) checking NO_OVERFLOW, NO_UNDERFLOW,
   SLOT_STABLE, GRAY_ONE_BIT_W/R, RESET_CANCEL, ORDER, OUTPUT_QUALIFIED and STALL_STABLE.
2. Full-width dual independent tracked-bit proof (two independent `(* anyconst *)` bit
   indices across all 592 or 1184 bits with unconstrained independent input values,
   smtbmc z3 unbounded 1-induction) proving every bit pair moves faithfully through every
   FIFO slot, receive register and optional post-crossing half-rate pipe without drop,
   aliasing or cross-bit interference.
Negative fault controls confirm bit-512 drop, bit-512-to-bit-0 aliasing and overflow
faults are caught.
"""

import argparse
import concurrent.futures
import json
import subprocess
import sys
import tempfile
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import async_fifo_bench as afb  # noqa: E402
import async_fifo_formal as aff  # noqa: E402
import proof_records as pr  # noqa: E402
import tracked_item_formal as tf  # noqa: E402

REPO = Path(__file__).resolve().parents[1]
MODEL_FILES = [
    REPO / "tests/tracked_item_formal.py",
    REPO / "tests/async_fifo_formal.py",
    REPO / "tests/run_wide_crossing_formal.py",
    REPO / "tests/generate_async_fifo.cpp",
    REPO / "src/core/async_fifo.cpp",
    REPO / "src/core/link_pipeline.hpp",
]

CLOCK_PROFILES = [
    {"name": "async_1_1.37", "kind": "async", "sender_period_ps": 10000, "receiver_period_ps": 13700},
    {"name": "async_2.5_1", "kind": "async", "sender_period_ps": 10000, "receiver_period_ps": 4000},
    {"name": "arbitrary_async_interleaving", "kind": "async", "relation": "unconstrained_clock_steps"},
]


def _bit0_model(rtl, meta, props, *, combine=False):
    """Clock-event formal model tracking control and bit 0 of the generated wide FIFO."""
    v = lambda i: f"nl_internal_v{i}"
    rst = [v(i) for i in meta["resets"]]
    rtl, extra = aff.clock_events(rtl, meta, True)
    depth = meta["depth"]
    w = meta["count_bits"]
    half_pipe = bool(meta.get("half_pipe"))

    wc, rc = v(meta["write_count"]), v(meta["read_count"])
    write, read = v(meta["write"]), v(meta["read"])
    wi, ri = v(meta["write_index"]), v(meta["read_index"])
    iw = max(1, (depth - 1).bit_length())
    sw = max(5, w + 1)
    smax = (1 << sw) - 1
    o = "(nl_step1 && nl_stream_out_valid && nl_stream_out_ready)"
    wr = f"(nl_step0 && {write})"

    need_data = any(p in props for p in ("ORDER", "OUTPUT_QUALIFIED", "STALL_STABLE"))
    extra += [
        "reg nl_f_init = 1'b1;",
        "always @(posedge nl_tick) nl_f_init <= 1'b0;",
        f"wire nl_reset_n = {rst[0]} || {rst[1]};",
        "reg nl_f_pr0, nl_f_pr1;",
        f"always @(posedge nl_tick) begin nl_f_pr0 <= {rst[0]}; nl_f_pr1 <= {rst[1]}; end",
        "always @* if (nl_f_init) assume(!nl_reset_n);",
        f"always @* if (!nl_f_init && ((nl_f_pr0 && !{rst[0]}) || (nl_f_pr1 && !{rst[1]}))) assume(!nl_reset_n);",
        f"always @* if (!{rst[0]}) assume(!nl_stream_valid);",
        f"reg [{sw - 1}:0] nl_f_occ, nl_f_pend, nl_f_before, nl_f_wseq, nl_f_rseq;",
        f"reg nl_f_prst, nl_f_sent, nl_f_done; reg [{w - 1}:0] nl_f_pwc, nl_f_prc;",
        f"reg nl_f_pwrite; reg [{iw - 1}:0] nl_f_pwi;",
        "reg nl_f_stall_arm = 1'b0, nl_f_stall_bit = 1'b0;",
        "wire nl_f_marking = nl_mark && !nl_f_sent;",
    ]
    if need_data:
        extra.append("always @* assume(nl_stream_in_f0[0] == nl_f_marking);")
    extra += [
        "always @(posedge nl_tick) begin",
        f"  nl_f_prst <= nl_reset_n; nl_f_pwc <= {wc}; nl_f_prc <= {rc};",
        f"  nl_f_pwrite <= nl_reset_n && {wr}; nl_f_pwi <= {wi};",
        "  if (!nl_reset_n) begin",
        "    nl_f_occ <= 0; nl_f_pend <= 0; nl_f_before <= 0; nl_f_wseq <= 0; nl_f_rseq <= 0;",
        "    nl_f_sent <= 0; nl_f_done <= 0; nl_f_stall_arm <= 0; nl_f_stall_bit <= 0;",
        "  end else begin",
        f"    nl_f_occ <= nl_f_occ + {wr} - (nl_step1 && {read});",
        f"    nl_f_pend <= nl_f_pend + {wr} - {o};",
        f"    if ({wr} && nl_f_wseq != {sw}'d{smax}) nl_f_wseq <= nl_f_wseq + {sw}'d1;",
        f"    if ({o} && nl_f_rseq != {sw}'d{smax}) nl_f_rseq <= nl_f_rseq + {sw}'d1;",
        f"    if ({wr} && nl_f_marking) begin nl_f_sent <= 1; nl_f_before <= nl_f_pend - {o}; end",
        f"    else if ({o} && nl_f_sent && !nl_f_done) begin",
        f"      if (nl_f_before == 0) nl_f_done <= 1; else nl_f_before <= nl_f_before - {sw}'d1;",
        "    end",
    ]
    if need_data:
        extra += [
            f"    if (!{rst[1]}) begin nl_f_stall_arm <= 0; nl_f_stall_bit <= 0; end",
            "    else if (nl_step1) begin",
            "      nl_f_stall_arm <= nl_stream_out_valid && !nl_stream_out_ready;",
            "      nl_f_stall_bit <= nl_stream_out_f0[0];",
            "    end",
        ]
    extra += [
        "  end",
        "end",
        "always @* if (nl_reset_n && !nl_f_init) begin",
    ]

    reset_extra = f" && !{v(meta['half_full'])}" if half_pipe else ""
    checks = {
        "NO_OVERFLOW": f"nl_f_occ <= {depth}",
        "NO_UNDERFLOW": f"!(nl_step1 && {read}) || nl_f_occ != 0",
        "SLOT_STABLE": f"!(nl_step1 && {read}) || (!({wr} && {wi} == {ri}) && !(nl_f_pwrite && nl_f_pwi == {ri}))",
        "GRAY_ONE_BIT_W": f"!nl_f_pr0 || !{rst[0]} || (({wc} ^ nl_f_pwc) & (({wc} ^ nl_f_pwc) - 1'b1)) == 0",
        "GRAY_ONE_BIT_R": f"!nl_f_pr1 || !{rst[1]} || (({rc} ^ nl_f_prc) & (({rc} ^ nl_f_prc) - 1'b1)) == 0",
        "RESET_CANCEL": f"nl_f_prst || ({wc} == 0 && {rc} == 0 && !nl_stream_out_valid && nl_f_occ == 0{reset_extra})",
    }
    if need_data:
        checks["ORDER"] = f"!{o} || nl_stream_out_f0[0] == (nl_f_sent && !nl_f_done && nl_f_before == 0)"
        checks["OUTPUT_QUALIFIED"] = "nl_stream_out_valid || (nl_stream_out_f0[0] == 1'b0)"
        checks["STALL_STABLE"] = (
            f"!{rst[1]} || !nl_f_stall_arm || (nl_stream_out_valid && nl_stream_out_f0[0] == nl_f_stall_bit)"
        )

    if combine:
        extra.append("  WIDE_FIFO_ALL: assert(" + " && ".join(f"({checks[p]})" for p in props) + ");")
    else:
        for p in props:
            extra.append(f"  {p}: assert({checks[p]});")
    extra.append("end")
    harness_text = "\n".join(extra)
    return aff.finish(rtl, extra), harness_text


def _dual_tracked_bit_model(rtl, meta):
    """Dual independent tracked-word proof across all W bits with unconstrained inputs.

    Selects two arbitrary symbolic 32-bit chunks (chunk_a, chunk_b) via
    (* anyconst *), tracking 64 independent bits simultaneously across every
    pair of bit positions in 0..W-1 with zero assumptions relating their input
    values to each other or to bit 0. Independent shadow registers follow the
    FIFO write/read/half-pipe control pulses, proving by unbounded 1-induction
    that no bit is dropped, aliased to another bit, or corrupted by any other
    bit across every slot, receive register, optional half-rate pipe and
    module output.
    """
    v = lambda i: f"nl_internal_v{i}"
    rst = [v(i) for i in meta["resets"]]
    rtl, extra = aff.clock_events(rtl, meta, True)
    fields = meta["fields"]
    nfields = len(fields)
    depth = meta["depth"]
    half_pipe = bool(meta.get("half_pipe"))
    chunk_w = max(1, (nfields - 1).bit_length())
    write = v(meta["write"])
    read = v(meta["read"])
    wi = v(meta["write_index"])
    ri = v(meta["read_index"])
    out_v = v(meta["out_valid_state"])
    half_full = v(meta["half_full"]) if half_pipe else None

    def pad32(expr, width):
        return f"{{{32 - width}'d0, {expr}}}" if width < 32 else expr

    in_chunks = [pad32(f"nl_stream_in_f{i}", f["width"]) for i, f in enumerate(fields)]
    out_chunks = [pad32(f"nl_stream_out_f{i}", f["width"]) for i, f in enumerate(fields)]
    recv_chunks = [pad32(v(f["received"]), f["width"]) for f in fields]
    half_chunks = [pad32(v(f["half_reg"]), f["width"]) for f in fields] if half_pipe else None

    extra += [
        "reg nl_f_init = 1'b1;",
        "always @(posedge nl_tick) nl_f_init <= 1'b0;",
        f"wire nl_reset_n = {rst[0]} || {rst[1]};",
        "always @* if (nl_f_init) assume(!nl_reset_n);",
    ]

    state_terms = []
    out_terms = []
    for tag in ("a", "b"):
        extra += [
            tf.anyconst_decl(f"nl_f_chunk_{tag}", chunk_w),
            f"always @* assume(nl_f_chunk_{tag} < {chunk_w}'d{nfields});",
            tf.mux_select(f"nl_f_in_word_{tag}", 32, f"nl_f_chunk_{tag}", in_chunks),
            tf.mux_select(f"nl_f_out_word_{tag}", 32, f"nl_f_chunk_{tag}", out_chunks),
            tf.mux_select(f"nl_f_recv_word_{tag}", 32, f"nl_f_chunk_{tag}", recv_chunks),
        ]
        for s in range(depth):
            s_chunks = [pad32(v(f["storage"][s]), f["width"]) for f in fields]
            extra.append(tf.mux_select(f"nl_f_slot{s}_word_{tag}", 32, f"nl_f_chunk_{tag}", s_chunks))
            extra.append(f"reg [31:0] nl_f_sh_slot{s}_{tag};")
        if half_pipe:
            extra.append(tf.mux_select(f"nl_f_half_word_{tag}", 32, f"nl_f_chunk_{tag}", half_chunks))
            extra.append(f"reg [31:0] nl_f_sh_half_{tag};")
        extra.append(f"reg [31:0] nl_f_sh_recv_{tag};")

        # Independent read-slot selector matching async_fifo.cpp (defaults to depth - 1).
        sel_expr = f"nl_f_sh_slot{depth - 1}_{tag}"
        for s in range(depth - 2, -1, -1):
            sel_expr = f"(({ri} == {s}) ? nl_f_sh_slot{s}_{tag} : {sel_expr})"
        extra.append(f"wire [31:0] nl_f_sh_sel_{tag} = {sel_expr};")

        # Sender-domain shadow slots.
        extra += [
            "always @(posedge nl_tick) begin",
            f"  if (!{rst[0]}) begin",
        ] + [f"    nl_f_sh_slot{s}_{tag} <= 32'd0;" for s in range(depth)] + [
            "  end else if (nl_step0) begin",
            f"    if ({write}) begin",
        ] + [
            f"      if ({wi} == {s}) nl_f_sh_slot{s}_{tag} <= nl_f_in_word_{tag};"
            for s in range(depth)
        ] + [
            "    end",
            "  end",
            "end",
        ]

        # Receiver-domain shadow receive register (and optional half-rate pipe register).
        extra += [
            "always @(posedge nl_tick) begin",
            f"  if (!{rst[1]}) begin",
            f"    nl_f_sh_recv_{tag} <= 32'd0;",
        ]
        if half_pipe:
            extra.append(f"    nl_f_sh_half_{tag} <= 32'd0;")
        extra += [
            "  end else if (nl_step1) begin",
            f"    if ({read}) nl_f_sh_recv_{tag} <= nl_f_sh_sel_{tag};",
        ]
        if half_pipe:
            extra.append(f"    if ({out_v} && !{half_full}) nl_f_sh_half_{tag} <= nl_f_sh_recv_{tag};")
        extra += [
            "  end",
            "end",
        ]

        for s in range(depth):
            state_terms.append(f"(nl_f_slot{s}_word_{tag} == nl_f_sh_slot{s}_{tag})")
        state_terms.append(f"(nl_f_recv_word_{tag} == nl_f_sh_recv_{tag})")
        if half_pipe:
            state_terms.append(f"(nl_f_half_word_{tag} == nl_f_sh_half_{tag})")
            out_terms.append(f"(nl_f_out_word_{tag} == nl_f_sh_half_{tag})")
        else:
            out_terms.append(f"(nl_f_out_word_{tag} == ({out_v} ? nl_f_sh_recv_{tag} : 32'd0))")

    extra += [
        "always @* if (!nl_f_init) begin",
        "  DUAL_BIT_STATE: assert(" + " && ".join(state_terms) + ");",
        "  DUAL_BIT_OUT: assert(" + " && ".join(out_terms) + ");",
        "end",
    ]
    harness_text = "\n".join(extra)
    return aff.finish(rtl, extra), harness_text


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--fixture", required=True)
    p.add_argument("--work", required=True)
    p.add_argument("--jobs", type=int, default=4)
    p.add_argument("--timeout", type=int, default=300)
    p.add_argument("--reuse", action="store_true",
                   help="reuse matching PROVED records from work/proof_records.json")
    args = p.parse_args()

    base = Path(args.work).resolve()
    base.mkdir(parents=True, exist_ok=True)
    existing_records = []
    if args.reuse and (base / "proof_records.json").is_file():
        existing_records = pr.load_records(base / "proof_records.json")
    work = Path(tempfile.mkdtemp(prefix="run-", dir=base))
    (base / "latest.txt").write_text(str(work) + "\n", encoding="utf-8")

    def generate(tag, depth, stages, bits, half_pipe, fault="none"):
        fdir = work / "fixtures" / tag
        fdir.mkdir(parents=True, exist_ok=True)
        subprocess.run(
            [args.fixture, str(fdir), "wide_crossing", str(depth), str(stages), str(bits),
             "1" if half_pipe else "0", fault],
            check=True,
            timeout=60,
        )
        rtl = afb.inline_synchronizers(
            (fdir / "generated.v").read_text(encoding="utf-8"),
            (fdir / "cells.v").read_text(encoding="utf-8"),
        )
        meta = json.loads((fdir / "bindings.json").read_text(encoding="utf-8"))
        return rtl, meta

    assumptions = [
        "joint reset assertion at tick 0 with arbitrary release order",
        "sender offers no write while sender reset is asserted",
        "nondeterministic sender and receiver clock steps covering 1:1.37, 2.5:1 and all async ratios",
        "per-bit sampling skew on every synchronizer first stage",
    ]
    dual_assumptions = [
        "joint reset assertion at tick 0",
        "two symbolic tracked bit indices carry unconstrained independent input streams",
        "nondeterministic sender and receiver clock steps covering 1:1.37, 2.5:1 and all async ratios",
    ]
    control_props = ("NO_OVERFLOW", "NO_UNDERFLOW", "SLOT_STABLE",
                     "GRAY_ONE_BIT_W", "GRAY_ONE_BIT_R", "RESET_CANCEL")

    tasks = []
    # 1. Async FIFO depths 10, 4, 3, 2 at 1184 and 592 bits (heaviest first to avoid pool tail).
    for depth, stages, order_mode, order_engine, order_depth in (
        (10, 2, "bmc", "abc bmc3", 18),
        (4, 2, "prove", "abc pdr", 20),
        (3, 2, "prove", "abc pdr", 20),
        (2, 2, "prove", "abc pdr", 20),
    ):
        for bits in (1184, 592):
            tag = f"fifo_w{bits}_d{depth}_n{stages}"
            rtl, meta = generate(tag, depth, stages, bits, False, "none")

            ctrl_rtl, ctrl_har = _bit0_model(rtl, meta, control_props, combine=True)
            tasks.append({
                "name": f"{tag}_control",
                "property": f"wide_crossing.control.w{bits}.d{depth}.n{stages}",
                "instance": {"kind": "async_fifo", "payload_bits": bits, "depth": depth,
                             "synchronizer_stages": stages, "half_pipe": False,
                             "clock_profiles": CLOCK_PROFILES},
                "top": meta["module"],
                "module_rtl": rtl,
                "harness_text": ctrl_har,
                "formal_rtl": ctrl_rtl,
                "assumptions": assumptions,
                "mode": "prove",
                "depth": 20,
                "engine": "abc pdr -l",
                "expect": "PASS",
                "record": True,
                "depends_on": [],
            })

            data_props = ("ORDER", "OUTPUT_QUALIFIED", "STALL_STABLE")
            ord_rtl, ord_har = _bit0_model(rtl, meta, data_props, combine=True)
            tasks.append({
                "name": f"{tag}_order_bit0",
                "property": f"wide_crossing.order_bit0.w{bits}.d{depth}.n{stages}",
                "instance": {"kind": "async_fifo", "payload_bits": bits, "depth": depth,
                             "synchronizer_stages": stages, "half_pipe": False,
                             "clock_profiles": CLOCK_PROFILES},
                "top": meta["module"],
                "module_rtl": rtl,
                "harness_text": ord_har,
                "formal_rtl": ord_rtl,
                "assumptions": assumptions,
                "mode": order_mode,
                "depth": order_depth,
                "engine": order_engine,
                "expect": "PASS",
                "record": True,
                "depends_on": [],
            })

            dual_rtl, dual_har = _dual_tracked_bit_model(rtl, meta)
            tasks.append({
                "name": f"{tag}_dual_tracked_bits",
                "property": f"wide_crossing.tracked_bit.w{bits}.d{depth}.n{stages}",
                "instance": {"kind": "async_fifo", "payload_bits": bits, "depth": depth,
                             "synchronizer_stages": stages, "half_pipe": False,
                             "clock_profiles": CLOCK_PROFILES},
                "top": meta["module"],
                "module_rtl": rtl,
                "harness_text": dual_har,
                "formal_rtl": dual_rtl,
                "assumptions": dual_assumptions,
                "mode": "prove",
                "depth": 1,
                "engine": "smtbmc z3",
                "expect": "PASS",
                "record": True,
                "depends_on": [f"{tag}_control", f"{tag}_order_bit0"],
            })

    # 2. Half-rate pipe after a crossing at 592 and 1184 bits (depths 2 and 4).
    for bits in (592, 1184):
        for depth in (2, 4):
            tag = f"half_w{bits}_d{depth}_n2"
            rtl, meta = generate(tag, depth, 2, bits, True, "none")

            half_props = control_props + ("ORDER", "STALL_STABLE")
            h_rtl, h_har = _bit0_model(rtl, meta, half_props, combine=True)
            tasks.append({
                "name": f"{tag}_bit0",
                "property": f"wide_crossing.half_pipe_bit0.w{bits}.d{depth}.n2",
                "instance": {"kind": "async_fifo_half_pipe", "payload_bits": bits, "depth": depth,
                             "synchronizer_stages": 2, "half_pipe": True,
                             "clock_profiles": CLOCK_PROFILES},
                "top": meta["module"],
                "module_rtl": rtl,
                "harness_text": h_har,
                "formal_rtl": h_rtl,
                "assumptions": assumptions,
                "mode": "prove",
                "depth": 20,
                "engine": "abc pdr",
                "expect": "PASS",
                "record": True,
                "depends_on": [],
            })

            dual_rtl, dual_har = _dual_tracked_bit_model(rtl, meta)
            tasks.append({
                "name": f"{tag}_dual_tracked_bits",
                "property": f"wide_crossing.half_pipe.w{bits}.d{depth}.n2",
                "instance": {"kind": "async_fifo_half_pipe", "payload_bits": bits, "depth": depth,
                             "synchronizer_stages": 2, "half_pipe": True,
                             "clock_profiles": CLOCK_PROFILES},
                "top": meta["module"],
                "module_rtl": rtl,
                "harness_text": dual_har,
                "formal_rtl": dual_rtl,
                "assumptions": dual_assumptions,
                "mode": "prove",
                "depth": 1,
                "engine": "smtbmc z3",
                "expect": "PASS",
                "record": True,
                "depends_on": [f"{tag}_bit0"],
            })

    # 3. Negative fault controls: bit-512 drop, bit-512-to-bit-0 alias and overflow fault.
    for tag, depth, bits, half_pipe, fault, kind, expect_assert in (
        ("neg_drop_high_bit_1184", 2, 1184, False, "drop_high_bit", "dual", "DUAL_BIT_OUT"),
        ("neg_alias_bit0_1184", 2, 1184, False, "alias_bit0", "dual", "DUAL_BIT_OUT"),
        ("neg_drop_high_bit_half", 2, 1184, True, "drop_high_bit", "dual", "DUAL_BIT_OUT"),
        ("neg_full_late_1184", 4, 1184, False, "full_late", "ctrl", "NO_OVERFLOW"),
    ):
        rtl, meta = generate(tag, depth, 2, bits, half_pipe, fault)
        if kind == "dual":
            m_rtl, m_har = _dual_tracked_bit_model(rtl, meta)
            m_engine, m_depth = "smtbmc z3", 12
        else:
            m_rtl, m_har = _bit0_model(rtl, meta, ("NO_OVERFLOW",), combine=False)
            m_engine, m_depth = "abc bmc3", 20
        tasks.append({
            "name": tag,
            "property": f"wide_crossing.fault.{tag}",
            "instance": {"kind": "fault", "payload_bits": bits, "depth": depth,
                         "half_pipe": half_pipe, "fault": fault},
            "top": meta["module"],
            "module_rtl": rtl,
            "harness_text": m_har,
            "formal_rtl": m_rtl,
            "assumptions": dual_assumptions if kind == "dual" else assumptions,
            "mode": "bmc",
            "depth": m_depth,
            "engine": m_engine,
            "expect": "FAIL",
            "expect_assert": expect_assert,
            "record": False,
            "depends_on": [],
        })

    # Precompute proof inputs for recordable tasks and run independent tasks first.
    rec_meta = {}
    for task in tasks:
        if task["record"]:
            stmt = pr.extract_assertions(task["harness_text"])
            rec_inputs = tf.build_proof_inputs(
                module_text=task["module_rtl"],
                harness_text=task["harness_text"],
                definition_text=json.dumps(task["instance"], sort_keys=True),
                repo_root=REPO,
                model_paths=MODEL_FILES,
                assumptions=task["assumptions"],
                mode=task["mode"],
                depth=task["depth"],
                engine=task["engine"],
                timeout=args.timeout,
            )
            rec_meta[task["name"]] = (stmt, rec_inputs)

    def run_task(task, deps=()):
        if task["record"] and args.reuse:
            stmt, rec_inputs = rec_meta[task["name"]]
            reused = pr.find_reusable(
                existing_records,
                property_name=task["property"],
                statement=stmt,
                instance=task["instance"],
                inputs=rec_inputs,
                depends=deps,
            )
            if reused is not None:
                res = {"status": "PASS", "rc": 0, "seconds": 0.0, "violated": [], "reused": True}
                return task, res, True, reused
        tdir = work / "tasks" / task["name"]
        res = tf.write_and_run_sby(
            tdir,
            task["top"],
            task["formal_rtl"],
            mode=task["mode"],
            depth=task["depth"],
            engine=task["engine"],
            timeout=args.timeout,
        )
        if task["expect"] == "PASS":
            ok = res["status"] == "PASS"
        else:
            ok = res["status"] == "FAIL" and task["expect_assert"] in res["violated"]
        rec = None
        if task["record"]:
            stmt, rec_inputs = rec_meta[task["name"]]
            rec = tf.make_proof_record(
                property_name=task["property"],
                statement=stmt,
                instance=task["instance"],
                module_text=task["module_rtl"],
                harness_text=task["harness_text"],
                definition_text=json.dumps(task["instance"], sort_keys=True),
                repo_root=REPO,
                model_paths=MODEL_FILES,
                assumptions=task["assumptions"],
                mode=task["mode"],
                depth=task["depth"],
                engine=task["engine"],
                timeout=args.timeout,
                run_result=res,
                depends=deps,
                inputs=rec_inputs,
            )
        return task, res, ok, rec

    indep_tasks = [t for t in tasks if not t["depends_on"]]
    dep_tasks = [t for t in tasks if t["depends_on"]]

    summary = []
    rec_by_name = {}
    records = []
    failed = []

    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        indep_outcomes = list(pool.map(lambda t: run_task(t, ()), indep_tasks))
        for task, res, ok, rec in indep_outcomes:
            summary.append({
                "name": task["name"],
                "mode": task["mode"],
                "engine": task["engine"],
                "expect": task["expect"],
                "status": res["status"],
                "violated": res["violated"],
                "seconds": res["seconds"],
                "reused": res.get("reused", False),
                "ok": ok,
            })
            print(
                f"WIDE_CROSSING {task['name']} mode={task['mode']} engine={task['engine']} "
                f"status={res['status']} violated={','.join(res['violated'])} "
                f"seconds={res['seconds']} {'OK' if ok else 'FAIL'}",
                flush=True,
            )
            if not ok:
                failed.append(task["name"])
            if rec is not None:
                rec_by_name[task["name"]] = rec
                records.append(rec)

        dep_outcomes = list(
            pool.map(
                lambda t: run_task(t, [rec_by_name[d] for d in t["depends_on"] if d in rec_by_name]),
                dep_tasks,
            )
        )
        for task, res, ok, rec in dep_outcomes:
            summary.append({
                "name": task["name"],
                "mode": task["mode"],
                "engine": task["engine"],
                "expect": task["expect"],
                "status": res["status"],
                "violated": res["violated"],
                "seconds": res["seconds"],
                "reused": res.get("reused", False),
                "ok": ok,
            })
            print(
                f"WIDE_CROSSING {task['name']} mode={task['mode']} engine={task['engine']} "
                f"status={res['status']} violated={','.join(res['violated'])} "
                f"seconds={res['seconds']} {'OK' if ok else 'FAIL'}",
                flush=True,
            )
            if not ok:
                failed.append(task["name"])
            if rec is not None:
                rec_by_name[task["name"]] = rec
                records.append(rec)

    records_path = work / "proof_records.json"
    pr.write_records(records_path, records)
    pr.write_records(base / "proof_records.json", records)
    rec_errors = pr.check_record_set(
        pr.load_records(records_path),
        required_properties=[t["property"] for t in tasks if t["record"]],
    )
    (work / "results.json").write_text(
        json.dumps({"tasks": summary, "record_errors": rec_errors}, indent=2) + "\n",
        encoding="utf-8",
    )
    if failed or rec_errors:
        for err in rec_errors:
            print("RECORD_ERROR:", err)
        return 1
    print(f"WIDE_CROSSING_FORMAL_PASS tasks={len(summary)} records={len(records)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
