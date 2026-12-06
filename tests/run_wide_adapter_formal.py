#!/usr/bin/env python3
"""Formal proofs for 64-byte and 128-byte transport adapters, switch outputs and half pipes.

Uses the tracked symbolic byte method (tracked_item_formal.py) on generated Verilog:
- Byte conservation (data, byte enable, data user bit), narrow metadata (address,
  extent/reach, ends, wrap_end) and packet boundaries (first/last/cut) for:
  - 128->64, 64->128, 64->32 and 32->64 request burst adapters
  - 128->64 and 64->32 response burst serializers
  - 64->128, 32->64, 32->128 and 4->128 single-stage response assemblers
- Stalled payload stability, byte provenance and reset safety for 4-input 64-byte and
  128-byte switch outputs and 64-byte and 128-byte half-rate link pipes.
- Isolated negative fault controls checking that each property fails when broken.
- Writes validated proof records with module and harness hashes, the SBY version and run options.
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
import proof_records as pr  # noqa: E402
import tracked_item_formal as tf  # noqa: E402

REPO = Path(__file__).resolve().parents[1]
MODEL_FILES = [
    REPO / "tests/tracked_item_formal.py",
    REPO / "tests/run_wide_adapter_formal.py",
    REPO / "tests/generate_wide_adapter_formal.cpp",
    REPO / "src/core/width_adapter.cpp",
    REPO / "src/core/link_pipeline.hpp",
    REPO / "src/core/treadle.hpp",
]


def _wire(idx):
    return f"nl_internal_v{idx}"


def _inject_block(rtl, block):
    marker = "endmodule\n`default_nettype wire\n"
    if rtl.endswith(marker):
        return rtl[: -len(marker)] + "\n" + block + "\n" + marker
    idx = rtl.rfind("endmodule")
    assert idx >= 0
    return rtl[:idx] + "\n" + block + "\n" + rtl[idx:]


def _input_signals(meta, side):
    return [
        p["name"]
        for p in meta["ports"]
        if p["input"] and p["endpoint"] == side and p["signal"] != "valid"
    ]


def build_req_serializer_harness(rtl, meta, wide_bytes, narrow_bytes):
    """Tracked symbolic byte and narrow-metadata harness for a 2:1 request serializer."""
    lw = wide_bytes // 4
    ln = narrow_bytes // 4
    k = narrow_bytes.bit_length() - 1
    slice_w = lw.bit_length() - 1
    slot_w = ln.bit_length() - 1
    b = meta["bindings"]
    started = _wire(b["ser.started"])
    group = _wire(b["ser.group"])
    low_used = _wire(b["ser.low_used"])
    high_used = _wire(b["ser.high_used"])

    in_sigs = _input_signals(meta, "wide")
    decls = [
        tf.anyconst_decl("nl_f_slice", slice_w),
        tf.anyconst_decl("nl_f_byte", 2),
        f"wire nl_f_hi = nl_f_slice[{slice_w - 1}];",
        f"wire [{slot_w - 1}:0] nl_f_slot = nl_f_slice[{slot_w - 1}:0];",
        tf.mux_select("nl_f_wdata", 32, "nl_f_slice", [f"nl_wide_data{i}" for i in range(lw)]),
        tf.mux_select("nl_f_wbe", 4, "nl_f_slice", [f"nl_wide_be{i}" for i in range(lw)]),
        tf.mux_select("nl_f_wusr", 4, "nl_f_slice", [f"nl_wide_data_user{i}" for i in range(lw)]),
        tf.mux_select("nl_f_ndata", 32, "nl_f_slot", [f"nl_narrow_data{i}" for i in range(ln)]),
        tf.mux_select("nl_f_nbe", 4, "nl_f_slot", [f"nl_narrow_be{i}" for i in range(ln)]),
        tf.mux_select("nl_f_nusr", 4, "nl_f_slot", [f"nl_narrow_data_user{i}" for i in range(ln)]),
        "wire [7:0] nl_f_wbyte = nl_f_wdata >> (nl_f_byte * 8);",
        "wire [7:0] nl_f_nbyte = nl_f_ndata >> (nl_f_byte * 8);",
        "wire nl_f_wbe_b = nl_f_wbe[nl_f_byte];",
        "wire nl_f_nbe_b = nl_f_nbe[nl_f_byte];",
        "wire nl_f_wusr_b = nl_f_wusr[nl_f_byte];",
        "wire nl_f_nusr_b = nl_f_nusr[nl_f_byte];",
        # Independently derive wide reach and expected narrow fragment metadata.
        f"wire [{k + 1}:0] nl_f_size_mask = ({k + 2}'d1 << nl_wide_size) - {k + 2}'d1;",
        f"wire [{k}:0] nl_f_first_last = nl_wide_address[{k}:0] | nl_f_size_mask[{k}:0];",
        f"wire [{k}:0] nl_f_reach = nl_f_first_last ^ nl_wide_extent;",
        f"wire nl_f_low_used = !nl_wide_address[{k}];",
        f"wire nl_f_high_used = nl_wide_address[{k}] || nl_f_reach[{k}];",
        "wire nl_f_split = nl_f_low_used && nl_f_high_used;",
        f"wire nl_f_second = nl_f_split && {group};",
        f"wire [31:0] nl_f_exp_naddr = nl_f_second ? {{nl_wide_address[31:{k + 1}], 1'b1, {{{k}{{1'b0}}}}}} : nl_wide_address;",
        f"wire [{k - 1}:0] nl_f_exp_nreach = (nl_f_split && !{group}) ? {{{k}{{1'b1}}}} : nl_f_reach[{k - 1}:0];",
        f"wire [{k - 1}:0] nl_f_exp_nfirst = nl_f_exp_naddr[{k - 1}:0] | nl_f_size_mask[{k - 1}:0];",
        f"wire [{k - 1}:0] nl_f_exp_next = nl_f_exp_nfirst ^ nl_f_exp_nreach;",
        "wire nl_f_exp_nends = &nl_f_exp_nreach;",
        f"wire nl_f_exp_nwe = nl_wide_wrap_end && !(nl_f_split && !{group});",
        "wire nl_f_out_hs = nl_reset_n && nl_narrow_valid && nl_narrow_ready;",
        "wire nl_f_wide_hs = nl_reset_n && nl_wide_valid && nl_wide_ready;",
        "reg nl_f_past = 1'b0;",
        "reg nl_f_seen_in = 1'b0;",
        "reg nl_f_seen_low = 1'b0;",
    ]

    assumptions = [
        "if (!nl_f_past) assume(!nl_reset_n);",
        "if (nl_f_past) begin",
        "  " + tf.legal_input_stability("nl_reset_n", "nl_wide_valid", "nl_wide_ready", in_sigs),
        "  if (nl_reset_n && nl_wide_valid) begin",
        f"    assume(nl_wide_size <= 3'd{k + 1});",
        f"    assume(nl_f_reach >= nl_wide_address[{k}:0]);",
        "  end",
        "end",
    ]

    assertions = [
        f"SER_STATE_INV: assert(!nl_reset_n || (nl_f_seen_low == {started}));",
        f"SER_STARTED_NEEDS_SPLIT: assert(!nl_reset_n || !{started} || (nl_wide_valid && {low_used} && {high_used}));",
        f"RESET_SAFETY: assert(nl_reset_n || (!nl_narrow_valid && !{started}));",
        f"RESET_IDLE: assert(!nl_reset_n || nl_f_seen_in || nl_wide_valid || (!nl_narrow_valid && !{started}));",
        f"BYTE_CONSERVATION: assert(!nl_f_out_hs || ({group} != nl_f_hi) || "
        f"(nl_f_nbyte == nl_f_wbyte && nl_f_nbe_b == nl_f_wbe_b && nl_f_nusr_b == nl_f_wusr_b));",
        f"PACKET_BOUNDARY: assert(!nl_f_out_hs || "
        f"(nl_narrow_last == (nl_wide_last && ({group} == nl_f_high_used)) && "
        f"nl_narrow_first == (nl_wide_first && !{started})));",
        "NARROW_META: assert(!nl_f_out_hs || "
        "(nl_narrow_address == nl_f_exp_naddr && nl_narrow_extent == nl_f_exp_next && "
        "nl_narrow_ends == nl_f_exp_nends && nl_narrow_wrap_end == nl_f_exp_nwe));",
        "SPLIT_COMPLETION: assert(!nl_f_wide_hs || !nl_f_split || nl_f_seen_low);",
    ]

    stall_check = (
        "if (nl_f_past && nl_reset_n && $past(nl_reset_n && nl_narrow_valid && !nl_narrow_ready)) begin\n"
        "  STALL_STABLE: assert(nl_narrow_valid && nl_narrow_last == $past(nl_narrow_last) && "
        "nl_narrow_first == $past(nl_narrow_first) && nl_narrow_error == $past(nl_narrow_error) && "
        "nl_narrow_address == $past(nl_narrow_address) && nl_narrow_extent == $past(nl_narrow_extent) && "
        "nl_narrow_ends == $past(nl_narrow_ends) && nl_narrow_wrap_end == $past(nl_narrow_wrap_end) && "
        "nl_f_nbyte == $past(nl_f_nbyte) && nl_f_nbe_b == $past(nl_f_nbe_b) && nl_f_nusr_b == $past(nl_f_nusr_b));\n"
        "end"
    )

    body = "\n".join(decls) + f"""
always @(posedge nl_clk) begin
  nl_f_past <= 1'b1;
  if (!nl_reset_n) begin
    nl_f_seen_in <= 1'b0;
    nl_f_seen_low <= 1'b0;
  end else begin
    if (nl_wide_valid) nl_f_seen_in <= 1'b1;
    if (nl_f_out_hs) begin
      if (nl_wide_ready) nl_f_seen_low <= 1'b0;
      else nl_f_seen_low <= 1'b1;
    end
  end
end
always @(posedge nl_clk) begin
  {chr(10).join("  " + a for a in assumptions)}
  if (nl_f_past) begin
    {chr(10).join("    " + a for a in assertions)}
    {stall_check}
  end
end
"""
    assumption_list = [
        "reset asserted at cycle 0",
        "wide input holds valid and payload while stalled",
        f"wide request run satisfies size <= {k + 1} and reach >= address[{k}:0]",
    ]
    return _inject_block(rtl, body), body, assumption_list


def build_req_deserializer_harness(rtl, meta, wide_bytes, narrow_bytes):
    """Tracked symbolic byte harness for a 1:2 request deserializer."""
    lw = wide_bytes // 4
    ln = narrow_bytes // 4
    k = narrow_bytes.bit_length() - 1
    slice_w = lw.bit_length() - 1
    slot_w = ln.bit_length() - 1
    b = meta["bindings"]
    have_low = _wire(b["des.have_low"])
    first_saved = _wire(b["des.first_saved"])
    low_accept = _wire(b["des.low_accept"])
    wide_accept = _wire(b["des.wide_accept"])
    stored_data_regs = [_wire(b[f"des.lane_data{j}"]) for j in range(ln)]
    stored_be_regs = [_wire(b[f"des.lane_be{j}"]) for j in range(ln)]

    in_sigs = _input_signals(meta, "narrow")
    decls = [
        tf.anyconst_decl("nl_f_slice", slice_w),
        tf.anyconst_decl("nl_f_byte", 2),
        f"wire nl_f_hi = nl_f_slice[{slice_w - 1}];",
        f"wire [{slot_w - 1}:0] nl_f_slot = nl_f_slice[{slot_w - 1}:0];",
        tf.mux_select("nl_f_ndata", 32, "nl_f_slot", [f"nl_narrow_data{i}" for i in range(ln)]),
        tf.mux_select("nl_f_nbe", 4, "nl_f_slot", [f"nl_narrow_be{i}" for i in range(ln)]),
        tf.mux_select("nl_f_nusr", 4, "nl_f_slot", [f"nl_narrow_data_user{i}" for i in range(ln)]),
        tf.mux_select("nl_f_wdata", 32, "nl_f_slice", [f"nl_wide_data{i}" for i in range(lw)]),
        tf.mux_select("nl_f_wbe", 4, "nl_f_slice", [f"nl_wide_be{i}" for i in range(lw)]),
        tf.mux_select("nl_f_wusr", 4, "nl_f_slice", [f"nl_wide_data_user{i}" for i in range(lw)]),
        tf.mux_select("nl_f_reg_data", 36, "nl_f_slot", stored_data_regs),
        tf.mux_select("nl_f_reg_be", 4, "nl_f_slot", stored_be_regs),
        "wire [7:0] nl_f_nbyte = nl_f_ndata >> (nl_f_byte * 8);",
        "wire [7:0] nl_f_wbyte = nl_f_wdata >> (nl_f_byte * 8);",
        "wire [7:0] nl_f_rbyte = nl_f_reg_data[31:0] >> (nl_f_byte * 8);",
        "wire nl_f_rusr = nl_f_reg_data[32 + nl_f_byte];",
        "wire nl_f_nbe_b = nl_f_nbe[nl_f_byte];",
        "wire nl_f_wbe_b = nl_f_wbe[nl_f_byte];",
        "wire nl_f_rbe_b = nl_f_reg_be[nl_f_byte];",
        "wire nl_f_nusr_b = nl_f_nusr[nl_f_byte];",
        "wire nl_f_wusr_b = nl_f_wusr[nl_f_byte];",
        "reg nl_f_past = 1'b0;",
        "reg nl_f_seen_in = 1'b0;",
        "reg nl_f_stored = 1'b0;",
        "reg nl_f_first_s = 1'b0;",
        "reg [7:0] nl_f_byte_s = 8'd0;",
        "reg nl_f_be_s = 1'b0;",
        "reg nl_f_usr_s = 1'b0;",
        "wire nl_f_out_hs = nl_reset_n && nl_wide_valid && nl_wide_ready;",
    ]

    assumptions = [
        "if (!nl_f_past) assume(!nl_reset_n);",
        "if (nl_f_past) begin",
        "  " + tf.legal_input_stability("nl_reset_n", "nl_narrow_valid", "nl_narrow_ready", in_sigs),
        "  if (nl_reset_n && nl_narrow_valid) begin",
        f"    if ({have_low}) assume(nl_narrow_address[{k}] == 1'b1);",
        "  end",
        "end",
    ]

    in_low_expr = f"(!nl_narrow_address[{k}])"
    exp_byte = f"(nl_f_hi ? ((nl_f_stored || !{in_low_expr}) ? nl_f_nbyte : 8'd0) : (nl_f_stored ? nl_f_byte_s : ({in_low_expr} ? nl_f_nbyte : 8'd0)))"
    exp_be = f"(nl_f_hi ? ((nl_f_stored || !{in_low_expr}) ? nl_f_nbe_b : 1'b0) : (nl_f_stored ? nl_f_be_s : ({in_low_expr} ? nl_f_nbe_b : 1'b0)))"
    exp_usr = f"(nl_f_hi ? ((nl_f_stored || !{in_low_expr}) ? nl_f_nusr_b : 1'b0) : (nl_f_stored ? nl_f_usr_s : ({in_low_expr} ? nl_f_nusr_b : 1'b0)))"
    exp_first = "(nl_f_stored ? nl_f_first_s : nl_narrow_first)"

    assertions = [
        f"DES_STATE_INV: assert(!nl_reset_n || (nl_f_stored == {have_low}));",
        f"DES_SHADOW_INV: assert(!nl_reset_n || !{have_low} || "
        f"(nl_f_byte_s == nl_f_rbyte && nl_f_be_s == nl_f_rbe_b && nl_f_usr_s == nl_f_rusr && nl_f_first_s == {first_saved}));",
        f"RESET_SAFETY: assert(nl_reset_n || (!nl_wide_valid && !{have_low}));",
        f"RESET_IDLE: assert(!nl_reset_n || nl_f_seen_in || nl_narrow_valid || (!nl_wide_valid && !{have_low}));",
        f"BYTE_CONSERVATION: assert(!nl_f_out_hs || "
        f"(nl_f_wbyte == {exp_byte} && nl_f_wbe_b == {exp_be} && nl_f_wusr_b == {exp_usr}));",
        f"PACKET_BOUNDARY: assert(!nl_f_out_hs || (nl_wide_last == nl_narrow_last && nl_wide_first == {exp_first}));",
        f"LOW_STORE_NOT_LAST: assert(!nl_reset_n || !{low_accept} || !nl_narrow_last);",
    ]

    stall_check = (
        "if (nl_f_past && nl_reset_n && $past(nl_reset_n && nl_wide_valid && !nl_wide_ready)) begin\n"
        "  STALL_STABLE: assert(nl_wide_valid && nl_wide_last == $past(nl_wide_last) && "
        "nl_wide_first == $past(nl_wide_first) && nl_wide_error == $past(nl_wide_error) && "
        "nl_wide_address == $past(nl_wide_address) && nl_wide_extent == $past(nl_wide_extent) && "
        "nl_f_wbyte == $past(nl_f_wbyte) && nl_f_wbe_b == $past(nl_f_wbe_b) && nl_f_wusr_b == $past(nl_f_wusr_b));\n"
        "end"
    )

    body = "\n".join(decls) + f"""
always @(posedge nl_clk) begin
  nl_f_past <= 1'b1;
  if (!nl_reset_n) begin
    nl_f_seen_in <= 1'b0;
    nl_f_stored <= 1'b0;
    nl_f_first_s <= 1'b0;
    nl_f_byte_s <= 8'd0;
    nl_f_be_s <= 1'b0;
    nl_f_usr_s <= 1'b0;
  end else begin
    if (nl_narrow_valid) nl_f_seen_in <= 1'b1;
    if ({low_accept}) begin
      nl_f_stored <= 1'b1;
      nl_f_first_s <= nl_narrow_first;
      nl_f_byte_s <= nl_f_nbyte;
      nl_f_be_s <= nl_f_nbe_b;
      nl_f_usr_s <= nl_f_nusr_b;
    end else if ({wide_accept}) begin
      nl_f_stored <= 1'b0;
    end
  end
end
always @(posedge nl_clk) begin
  {chr(10).join("  " + a for a in assumptions)}
  if (nl_f_past) begin
    {chr(10).join("    " + a for a in assertions)}
    {stall_check}
  end
end
"""
    assumption_list = [
        "reset asserted at cycle 0",
        "narrow input holds valid and payload while stalled",
        f"completing fragment after a stored low half starts in the high half (address[{k}] == 1)",
    ]
    return _inject_block(rtl, body), body, assumption_list


def build_rsp_serializer_harness(rtl, meta, wide_bytes, narrow_bytes):
    """Tracked symbolic byte and narrow-metadata harness for a 2:1 response serializer."""
    lw = wide_bytes // 4
    ln = narrow_bytes // 4
    k = narrow_bytes.bit_length() - 1
    slice_w = lw.bit_length() - 1
    slot_w = ln.bit_length() - 1
    b = meta["bindings"]
    started = _wire(b["ser.started"])
    group = _wire(b["ser.group"])
    low_used = _wire(b["ser.low_used"])
    high_used = _wire(b["ser.high_used"])

    in_sigs = _input_signals(meta, "wide")
    decls = [
        tf.anyconst_decl("nl_f_slice", slice_w),
        tf.anyconst_decl("nl_f_byte", 2),
        f"wire nl_f_hi = nl_f_slice[{slice_w - 1}];",
        f"wire [{slot_w - 1}:0] nl_f_slot = nl_f_slice[{slot_w - 1}:0];",
        tf.mux_select("nl_f_wdata", 32, "nl_f_slice", [f"nl_wide_data{i}" for i in range(lw)]),
        tf.mux_select("nl_f_wusr", 4, "nl_f_slice", [f"nl_wide_data_user{i}" for i in range(lw)]),
        tf.mux_select("nl_f_ndata", 32, "nl_f_slot", [f"nl_narrow_data{i}" for i in range(ln)]),
        tf.mux_select("nl_f_nusr", 4, "nl_f_slot", [f"nl_narrow_data_user{i}" for i in range(ln)]),
        "wire [7:0] nl_f_wbyte = nl_f_wdata >> (nl_f_byte * 8);",
        "wire [7:0] nl_f_nbyte = nl_f_ndata >> (nl_f_byte * 8);",
        "wire nl_f_wusr_b = nl_f_wusr[nl_f_byte];",
        "wire nl_f_nusr_b = nl_f_nusr[nl_f_byte];",
        f"wire nl_f_low_used = !nl_wide_address[{k}];",
        f"wire nl_f_high_used = nl_wide_address[{k}] || nl_wide_reach[{k}];",
        "wire nl_f_split = nl_f_low_used && nl_f_high_used;",
        f"wire nl_f_second = nl_f_split && {group};",
        f"wire [31:0] nl_f_exp_naddr = nl_f_second ? {{nl_wide_address[31:{k + 1}], 1'b1, {{{k}{{1'b0}}}}}} : nl_wide_address;",
        f"wire [{k - 1}:0] nl_f_exp_nreach = (nl_f_split && !{group}) ? {{{k}{{1'b1}}}} : nl_wide_reach[{k - 1}:0];",
        f"wire nl_f_exp_nwe = nl_wide_wrap_end && !(nl_f_split && !{group});",
        "wire nl_f_out_hs = nl_reset_n && nl_narrow_valid && nl_narrow_ready;",
        "wire nl_f_wide_hs = nl_reset_n && nl_wide_valid && nl_wide_ready;",
        "reg nl_f_past = 1'b0;",
        "reg nl_f_seen_in = 1'b0;",
        "reg nl_f_seen_low = 1'b0;",
    ]

    assumptions = [
        "if (!nl_f_past) assume(!nl_reset_n);",
        "if (nl_f_past) begin",
        "  " + tf.legal_input_stability("nl_reset_n", "nl_wide_valid", "nl_wide_ready", in_sigs),
        "  if (nl_reset_n && nl_wide_valid) begin",
        f"    assume(nl_wide_reach >= nl_wide_address[{k}:0]);",
        "  end",
        "end",
    ]

    assertions = [
        f"SER_STATE_INV: assert(!nl_reset_n || (nl_f_seen_low == {started}));",
        f"SER_STARTED_NEEDS_SPLIT: assert(!nl_reset_n || !{started} || (nl_wide_valid && {low_used} && {high_used}));",
        f"RESET_SAFETY: assert(nl_reset_n || (!nl_narrow_valid && !{started}));",
        f"RESET_IDLE: assert(!nl_reset_n || nl_f_seen_in || nl_wide_valid || (!nl_narrow_valid && !{started}));",
        f"BYTE_CONSERVATION: assert(!nl_f_out_hs || ({group} != nl_f_hi) || "
        "(nl_f_nbyte == nl_f_wbyte && nl_f_nusr_b == nl_f_wusr_b));",
        f"PACKET_BOUNDARY: assert(!nl_f_out_hs || "
        f"(nl_narrow_last == (nl_wide_last && ({group} == nl_f_high_used)) && "
        f"nl_narrow_cut == (nl_wide_cut && ({group} == nl_f_high_used)) && "
        f"nl_narrow_first == (nl_wide_first && !{started})));",
        "NARROW_META: assert(!nl_f_out_hs || "
        "(nl_narrow_address == nl_f_exp_naddr && nl_narrow_reach == nl_f_exp_nreach && "
        "nl_narrow_wrap_end == nl_f_exp_nwe && nl_narrow_result == nl_wide_result && "
        "nl_narrow_error == nl_wide_error));",
        "SPLIT_COMPLETION: assert(!nl_f_wide_hs || !nl_f_split || nl_f_seen_low);",
    ]

    stall_check = (
        "if (nl_f_past && nl_reset_n && $past(nl_reset_n && nl_narrow_valid && !nl_narrow_ready)) begin\n"
        "  STALL_STABLE: assert(nl_narrow_valid && nl_narrow_last == $past(nl_narrow_last) && "
        "nl_narrow_first == $past(nl_narrow_first) && nl_narrow_cut == $past(nl_narrow_cut) && "
        "nl_narrow_error == $past(nl_narrow_error) && nl_narrow_result == $past(nl_narrow_result) && "
        "nl_narrow_address == $past(nl_narrow_address) && nl_narrow_reach == $past(nl_narrow_reach) && "
        "nl_narrow_wrap_end == $past(nl_narrow_wrap_end) && nl_f_nbyte == $past(nl_f_nbyte) && "
        "nl_f_nusr_b == $past(nl_f_nusr_b));\n"
        "end"
    )

    body = "\n".join(decls) + f"""
always @(posedge nl_clk) begin
  nl_f_past <= 1'b1;
  if (!nl_reset_n) begin
    nl_f_seen_in <= 1'b0;
    nl_f_seen_low <= 1'b0;
  end else begin
    if (nl_wide_valid) nl_f_seen_in <= 1'b1;
    if (nl_f_out_hs) begin
      if (nl_wide_ready) nl_f_seen_low <= 1'b0;
      else nl_f_seen_low <= 1'b1;
    end
  end
end
always @(posedge nl_clk) begin
  {chr(10).join("  " + a for a in assumptions)}
  if (nl_f_past) begin
    {chr(10).join("    " + a for a in assertions)}
    {stall_check}
  end
end
"""
    assumption_list = [
        "reset asserted at cycle 0",
        "wide response input holds valid and payload while stalled",
        f"wide response run satisfies reach >= address[{k}:0]",
    ]
    return _inject_block(rtl, body), body, assumption_list


def build_rsp_assembler_harness(rtl, meta, wide_bytes, narrow_bytes):
    """Tracked symbolic byte harness for an arbitrary-ratio response assembler (up to 32:1)."""
    lw = wide_bytes // 4
    ln = narrow_bytes // 4
    groups = wide_bytes // narrow_bytes
    n = narrow_bytes.bit_length() - 1
    j = groups.bit_length() - 1
    slice_w = lw.bit_length() - 1
    slot_w = ln.bit_length() - 1
    b = meta["bindings"]
    have = _wire(b["des.have_low"])
    first_saved = _wire(b["des.first_saved"])
    start_reg = _wire(b["des.control.start"])
    res_reg = _wire(b["des.control.result"])
    err_reg = _wire(b["des.err_accum"])
    flush = _wire(b["des.flush"])
    store = _wire(b["des.low_accept"])
    leave = _wire(b["des.wide_accept"])

    stored_count = (groups - 1) * ln
    stored_regs = [_wire(b[f"des.lane_data{idx}"]) for idx in range(stored_count)]
    in_sigs = _input_signals(meta, "narrow")

    decls = [
        tf.anyconst_decl("nl_f_slice", slice_w),
        tf.anyconst_decl("nl_f_byte", 2),
    ]
    if slot_w == 0:
        decls += [
            f"wire [{j - 1}:0] nl_f_grp = nl_f_slice;",
            "wire [31:0] nl_f_ndata = nl_narrow_data0;",
            "wire [3:0] nl_f_nusr = nl_narrow_data_user0;",
        ]
    else:
        decls += [
            f"wire [{j - 1}:0] nl_f_grp = nl_f_slice[{slice_w - 1}:{slot_w}];",
            f"wire [{slot_w - 1}:0] nl_f_slot = nl_f_slice[{slot_w - 1}:0];",
            tf.mux_select("nl_f_ndata", 32, "nl_f_slot", [f"nl_narrow_data{i}" for i in range(ln)]),
            tf.mux_select("nl_f_nusr", 4, "nl_f_slot", [f"nl_narrow_data_user{i}" for i in range(ln)]),
        ]
    reg_mux_items = stored_regs + ["36'd0"] * ln
    decls += [
        tf.mux_select("nl_f_wdata", 32, "nl_f_slice", [f"nl_wide_data{i}" for i in range(lw)]),
        tf.mux_select("nl_f_wusr", 4, "nl_f_slice", [f"nl_wide_data_user{i}" for i in range(lw)]),
        tf.mux_select("nl_f_reg_data", 36, "nl_f_slice", reg_mux_items),
        "wire [7:0] nl_f_nbyte = nl_f_ndata >> (nl_f_byte * 8);",
        "wire [7:0] nl_f_wbyte = nl_f_wdata >> (nl_f_byte * 8);",
        "wire [7:0] nl_f_rbyte = nl_f_reg_data[31:0] >> (nl_f_byte * 8);",
        "wire nl_f_rusr = nl_f_reg_data[32 + nl_f_byte];",
        "wire nl_f_nusr_b = nl_f_nusr[nl_f_byte];",
        "wire nl_f_wusr_b = nl_f_wusr[nl_f_byte];",
        f"wire [{j - 1}:0] nl_f_pos = nl_narrow_address[{n + j - 1}:{n}];",
        f"wire [{j - 1}:0] nl_f_first_grp = nl_f_start_s[{n + j - 1}:{n}];",
        "reg nl_f_past = 1'b0;",
        "reg nl_f_seen_in = 1'b0;",
        "reg nl_f_have = 1'b0;",
        "reg nl_f_first_s = 1'b0;",
        f"reg [{n + j - 1}:0] nl_f_start_s = {n + j}'d0;",
        f"reg [{j - 1}:0] nl_f_last_pos = {j}'d0;",
        "reg [1:0] nl_f_res_s = 2'd0;",
        "reg nl_f_err_s = 1'b0;",
        "reg [7:0] nl_f_byte_s = 8'd0;",
        "reg nl_f_usr_s = 1'b0;",
        "wire nl_f_out_hs = nl_reset_n && nl_wide_valid && nl_wide_ready;",
        "wire nl_f_in_saved_range = nl_f_have && (nl_f_grp >= nl_f_first_grp) && (nl_f_grp <= nl_f_last_pos);",
        "wire nl_f_differs = nl_f_have && ((nl_f_res_s != nl_narrow_result) || (nl_f_err_s != nl_narrow_error));",
        "wire nl_f_exp_err = nl_f_differs ? nl_f_err_s : nl_narrow_error;",
        "wire [1:0] nl_f_exp_res = nl_f_differs ? nl_f_res_s : nl_narrow_result;",
        "wire nl_f_exp_failed = nl_f_exp_err || (nl_f_exp_res != 2'd0);",
        "wire nl_f_take_cur = !nl_f_differs && (nl_f_pos == nl_f_grp);",
        "wire nl_f_take_saved = nl_f_have && (nl_f_grp >= nl_f_first_grp) && (nl_f_grp < nl_f_pos);",
        "wire [7:0] nl_f_raw_byte = nl_f_take_cur ? nl_f_nbyte : (nl_f_take_saved ? nl_f_byte_s : 8'd0);",
        "wire nl_f_raw_usr = nl_f_take_cur ? nl_f_nusr_b : (nl_f_take_saved ? nl_f_usr_s : 1'b0);",
        "wire [7:0] nl_f_exp_byte = nl_f_exp_failed ? 8'd0 : nl_f_raw_byte;",
        f"wire [{j - 1}:0] nl_f_below = nl_f_pos - {j}'d1;",
        f"wire [{n + j - 1}:0] nl_f_exp_reach = nl_f_differs ? {{nl_f_below, {{{n}{{1'b1}}}}}} : {{nl_f_pos, nl_narrow_reach}};",
        f"wire [31:0] nl_f_exp_addr = nl_f_have ? {{nl_narrow_address[31:{n + j}], nl_f_start_s}} : nl_narrow_address;",
        "wire nl_f_exp_first = nl_f_have ? nl_f_first_s : nl_narrow_first;",
        "wire nl_f_exp_last = nl_narrow_last && !nl_f_differs;",
        "wire nl_f_exp_cut = nl_narrow_cut && !nl_f_differs;",
        "wire nl_f_exp_we = nl_narrow_wrap_end || nl_f_differs;",
    ]

    assumptions = [
        "if (!nl_f_past) assume(!nl_reset_n);",
        "if (nl_f_past) begin",
        "  " + tf.legal_input_stability("nl_reset_n", "nl_narrow_valid", "nl_narrow_ready", in_sigs),
        "  if (nl_reset_n && nl_narrow_valid) begin",
        # Contiguous ascending narrow words within a single wide-word response run.
        f"    if ({have}) assume(nl_f_pos == (nl_f_last_pos + {j}'d1));",
        "  end",
        "end",
    ]

    assertions = [
        f"ASM_STATE_INV: assert(!nl_reset_n || (nl_f_have == {have} && (!{have} || "
        f"(nl_f_first_s == {first_saved} && nl_f_start_s == {start_reg} && "
        f"nl_f_res_s == {res_reg} && nl_f_err_s == {err_reg} && "
        f"nl_f_last_pos >= nl_f_first_grp && nl_f_last_pos < {j}'d{groups - 1}))));",
        f"ASM_SHADOW_INV: assert(!nl_reset_n || !nl_f_in_saved_range || "
        "(nl_f_byte_s == nl_f_rbyte && nl_f_usr_s == nl_f_rusr));",
        f"ASM_FLUSH_MATCH: assert(!nl_reset_n || (nl_f_differs == {flush}));",
        f"RESET_SAFETY: assert(nl_reset_n || (!nl_wide_valid && !{have}));",
        f"RESET_IDLE: assert(!nl_reset_n || nl_f_seen_in || nl_narrow_valid || (!nl_wide_valid && !{have}));",
        "BYTE_CONSERVATION: assert(!nl_f_out_hs || "
        "(nl_f_wbyte == nl_f_exp_byte && nl_f_wusr_b == nl_f_raw_usr));",
        "PACKET_BOUNDARY: assert(!nl_f_out_hs || "
        "(nl_wide_first == nl_f_exp_first && nl_wide_last == nl_f_exp_last && "
        "nl_wide_cut == nl_f_exp_cut && nl_wide_wrap_end == nl_f_exp_we && "
        "nl_wide_address == nl_f_exp_addr && nl_wide_reach == nl_f_exp_reach && "
        "nl_wide_result == nl_f_exp_res && nl_wide_error == nl_f_exp_err));",
    ]

    stall_check = (
        "if (nl_f_past && nl_reset_n && $past(nl_reset_n && nl_wide_valid && !nl_wide_ready)) begin\n"
        "  STALL_STABLE: assert(nl_wide_valid && nl_wide_last == $past(nl_wide_last) && "
        "nl_wide_first == $past(nl_wide_first) && nl_wide_cut == $past(nl_wide_cut) && "
        "nl_wide_error == $past(nl_wide_error) && nl_wide_result == $past(nl_wide_result) && "
        "nl_wide_address == $past(nl_wide_address) && nl_wide_reach == $past(nl_wide_reach) && "
        "nl_wide_wrap_end == $past(nl_wide_wrap_end) && nl_f_wbyte == $past(nl_f_wbyte) && "
        "nl_f_wusr_b == $past(nl_f_wusr_b));\n"
        "end"
    )

    body = "\n".join(decls) + f"""
always @(posedge nl_clk) begin
  nl_f_past <= 1'b1;
  if (!nl_reset_n) begin
    nl_f_seen_in <= 1'b0;
    nl_f_have <= 1'b0;
    nl_f_first_s <= 1'b0;
    nl_f_start_s <= {n + j}'d0;
    nl_f_last_pos <= {j}'d0;
    nl_f_res_s <= 2'd0;
    nl_f_err_s <= 1'b0;
    nl_f_byte_s <= 8'd0;
    nl_f_usr_s <= 1'b0;
  end else begin
    if (nl_narrow_valid) nl_f_seen_in <= 1'b1;
    if ({store}) begin
      if (!nl_f_have) begin
        nl_f_first_s <= nl_narrow_first;
        nl_f_start_s <= nl_narrow_address[{n + j - 1}:0];
      end
      nl_f_have <= 1'b1;
      nl_f_last_pos <= nl_f_pos;
      nl_f_res_s <= nl_narrow_result;
      nl_f_err_s <= nl_narrow_error;
      if (nl_f_pos == nl_f_grp) begin
        nl_f_byte_s <= nl_f_nbyte;
        nl_f_usr_s <= nl_f_nusr_b;
      end
    end else if ({leave}) begin
      nl_f_have <= 1'b0;
    end
  end
end
always @(posedge nl_clk) begin
  {chr(10).join("  " + a for a in assumptions)}
  if (nl_f_past) begin
    {chr(10).join("    " + a for a in assertions)}
    {stall_check}
  end
end
"""
    assumption_list = [
        "reset asserted at cycle 0",
        "narrow response input holds valid and payload while stalled",
        "narrow words stored in one wide response run arrive at consecutive ascending group positions",
    ]
    return _inject_block(rtl, body), body, assumption_list


def build_half_pipe_harness(rtl, meta, word_bytes):
    """Tracked symbolic byte, stall stability and reset safety harness for a wide half pipe."""
    slices = word_bytes // 4
    slice_w = slices.bit_length() - 1
    full = _wire(meta["bindings"]["pipe.full"])
    in_sigs = _input_signals(meta, "in")
    decls = [
        tf.anyconst_decl("nl_f_slice", slice_w),
        tf.anyconst_decl("nl_f_byte", 2),
        tf.mux_select("nl_f_idata", 32, "nl_f_slice", [f"nl_in_data{i}" for i in range(slices)]),
        tf.mux_select("nl_f_ibe", 4, "nl_f_slice", [f"nl_in_be{i}" for i in range(slices)]),
        tf.mux_select("nl_f_iusr", 4, "nl_f_slice", [f"nl_in_data_user{i}" for i in range(slices)]),
        tf.mux_select("nl_f_odata", 32, "nl_f_slice", [f"nl_out_data{i}" for i in range(slices)]),
        tf.mux_select("nl_f_obe", 4, "nl_f_slice", [f"nl_out_be{i}" for i in range(slices)]),
        tf.mux_select("nl_f_ousr", 4, "nl_f_slice", [f"nl_out_data_user{i}" for i in range(slices)]),
        "wire [7:0] nl_f_ibyte = nl_f_idata >> (nl_f_byte * 8);",
        "wire [7:0] nl_f_obyte = nl_f_odata >> (nl_f_byte * 8);",
        "wire nl_f_ibe_b = nl_f_ibe[nl_f_byte];",
        "wire nl_f_obe_b = nl_f_obe[nl_f_byte];",
        "wire nl_f_iusr_b = nl_f_iusr[nl_f_byte];",
        "wire nl_f_ousr_b = nl_f_ousr[nl_f_byte];",
        "reg nl_f_past = 1'b0, nl_f_seen_in = 1'b0, nl_f_occ = 1'b0;",
        "reg [7:0] nl_f_sbyte = 8'd0; reg nl_f_sbe = 1'b0, nl_f_susr = 1'b0, nl_f_slast = 1'b0;",
        "reg [7:0] nl_f_shdr = 8'd0;",
    ]
    body = "\n".join(decls) + f"""
always @(posedge nl_clk) begin
  nl_f_past <= 1'b1;
  if (!nl_reset_n) begin
    nl_f_seen_in <= 1'b0;
    nl_f_occ <= 1'b0;
    nl_f_sbyte <= 8'd0; nl_f_sbe <= 1'b0; nl_f_susr <= 1'b0; nl_f_slast <= 1'b0; nl_f_shdr <= 8'd0;
  end else begin
    if (nl_in_valid) nl_f_seen_in <= 1'b1;
    if (nl_in_valid && nl_in_ready) begin
      nl_f_occ <= 1'b1;
      nl_f_sbyte <= nl_f_ibyte; nl_f_sbe <= nl_f_ibe_b; nl_f_susr <= nl_f_iusr_b;
      nl_f_slast <= nl_in_last; nl_f_shdr <= nl_in_header;
    end else if (nl_out_valid && nl_out_ready) begin
      nl_f_occ <= 1'b0;
    end
  end
end
always @(posedge nl_clk) begin
  if (!nl_f_past) assume(!nl_reset_n);
  if (nl_f_past) begin
    {tf.legal_input_stability("nl_reset_n", "nl_in_valid", "nl_in_ready", in_sigs)}
    PIPE_OCC_INV: assert(!nl_reset_n || nl_f_occ == {full});
    RESET_SAFETY: assert(nl_reset_n || (!nl_out_valid && !{full}));
    RESET_IDLE: assert(!nl_reset_n || nl_f_seen_in || (!nl_out_valid && !{full}));
    BYTE_CONSERVATION: assert(!nl_reset_n || !nl_out_valid ||
      (nl_f_obyte == nl_f_sbyte && nl_f_obe_b == nl_f_sbe && nl_f_ousr_b == nl_f_susr &&
       nl_out_last == nl_f_slast && nl_out_header == nl_f_shdr));
    if (nl_reset_n && $past(nl_reset_n && nl_out_valid && !nl_out_ready)) begin
      STALL_STABLE: assert(nl_out_valid && nl_out_last == $past(nl_out_last) &&
        nl_out_header == $past(nl_out_header) && nl_f_obyte == $past(nl_f_obyte) &&
        nl_f_obe_b == $past(nl_f_obe_b) && nl_f_ousr_b == $past(nl_f_ousr_b));
    end
  end
end
"""
    assumptions = [
        "reset asserted at cycle 0",
        "pipe input holds valid and payload while stalled",
    ]
    return _inject_block(rtl, body), body, assumptions


def build_switch_output_harness(rtl, meta, word_bytes, inputs):
    """Provenance, stalled payload stability and reset safety harness for an N-input switch output."""
    slices = word_bytes // 4
    slice_w = slices.bit_length() - 1
    b = meta["bindings"]
    out_full = _wire(b["out.full"])
    sink_valid = _wire(b["sink.valid"])
    sink_ready = _wire(b["sink.ready"])
    grants = [_wire(b[f"arb.grant{i}"]) for i in range(inputs)]
    occ_terms = [out_full, _wire(b["arb.held"])]
    for i in range(inputs):
        for key, idx in sorted(b.items()):
            if key.startswith(f"in{i}.ctrl"):
                occ_terms.append(_wire(idx))
    any_occ = " || ".join(occ_terms)
    any_in_valid = " || ".join(f"nl_in{i}_valid" for i in range(inputs))
    decls = [
        tf.anyconst_decl("nl_f_slice", slice_w),
        tf.anyconst_decl("nl_f_byte", 2),
        tf.mux_select("nl_f_odata", 32, "nl_f_slice", [f"nl_out_data{i}" for i in range(slices)]),
        tf.mux_select("nl_f_obe", 4, "nl_f_slice", [f"nl_out_be{i}" for i in range(slices)]),
        "wire [7:0] nl_f_obyte = nl_f_odata >> (nl_f_byte * 8);",
        "wire nl_f_obe_b = nl_f_obe[nl_f_byte];",
    ]
    for i in range(inputs):
        decls += [
            tf.mux_select(
                f"nl_f_sdata{i}", 32, "nl_f_slice",
                [_wire(b[f"in{i}.sdata{k}"]) for k in range(slices)],
            ),
            tf.mux_select(
                f"nl_f_sbe{i}", 4, "nl_f_slice",
                [_wire(b[f"in{i}.sbe{k}"]) for k in range(slices)],
            ),
            f"wire [7:0] nl_f_sbyte{i} = nl_f_sdata{i} >> (nl_f_byte * 8);",
            f"wire nl_f_sbe_b{i} = nl_f_sbe{i}[nl_f_byte];",
        ]
    # Selected byte from the unique granted input slice when the output register loads.
    sel_byte_expr = "8'd0"
    sel_be_expr = "1'b0"
    for i in reversed(range(inputs)):
        sel_byte_expr = f"({grants[i]} ? nl_f_sbyte{i} : {sel_byte_expr})"
        sel_be_expr = f"({grants[i]} ? nl_f_sbe_b{i} : {sel_be_expr})"
    grant_sum = " + ".join(f"{{2'd0, {g}}}" for g in grants)
    decls += [
        f"wire [7:0] nl_f_mux_byte = {sel_byte_expr};",
        f"wire nl_f_mux_be = {sel_be_expr};",
        f"wire [2:0] nl_f_grant_cnt = {grant_sum};",
        "reg nl_f_past = 1'b0, nl_f_seen_in = 1'b0;",
        "reg [7:0] nl_f_exp_byte = 8'd0; reg nl_f_exp_be = 1'b0;",
    ]
    in_stabilities = [
        tf.legal_input_stability("nl_reset_n", f"nl_in{i}_valid", f"nl_in{i}_ready",
                                 _input_signals(meta, f"in{i}"))
        for i in range(inputs)
    ]
    body = "\n".join(decls) + f"""
always @(posedge nl_clk) begin
  nl_f_past <= 1'b1;
  if (!nl_reset_n) begin
    nl_f_seen_in <= 1'b0;
    nl_f_exp_byte <= 8'd0;
    nl_f_exp_be <= 1'b0;
  end else begin
    if ({any_in_valid}) nl_f_seen_in <= 1'b1;
    if ({sink_valid} && {sink_ready}) begin
      nl_f_exp_byte <= nl_f_mux_byte;
      nl_f_exp_be <= nl_f_mux_be;
    end
  end
end
always @(posedge nl_clk) begin
  if (!nl_f_past) assume(!nl_reset_n);
  if (nl_f_past) begin
    {chr(10).join("    " + s for s in in_stabilities)}
    RESET_SAFETY: assert(nl_reset_n || (!nl_out_valid && !({any_occ})));
    RESET_IDLE: assert(!nl_reset_n || nl_f_seen_in || (!nl_out_valid && !({any_occ})));
    ARB_ONEHOT: assert(!nl_reset_n || (nl_f_grant_cnt <= 3'd1));
    BYTE_PROVENANCE: assert(!nl_reset_n || !nl_out_valid ||
      (nl_f_obyte == nl_f_exp_byte && nl_f_obe_b == nl_f_exp_be));
    if (nl_reset_n && $past(nl_reset_n && nl_out_valid && !nl_out_ready)) begin
      STALL_STABLE: assert(nl_out_valid && nl_out_last == $past(nl_out_last) &&
        nl_f_obyte == $past(nl_f_obyte) && nl_f_obe_b == $past(nl_f_obe_b));
    end
  end
end
"""
    assumptions = [
        "reset asserted at cycle 0",
        f"all {inputs} switch inputs hold valid and payload while stalled",
    ]
    return _inject_block(rtl, body), body, assumptions


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--fixture", required=True)
    p.add_argument("--work", required=True)
    p.add_argument("--jobs", type=int, default=4)
    p.add_argument("--timeout", type=int, default=180)
    p.add_argument("--reuse", action="store_true",
                   help="reuse matching PROVED records from work/proof_records.json")
    p.add_argument("--smoke", action="store_true",
                   help="run a fast subset covering 128B request/response adapters and fault controls")
    args = p.parse_args()

    base = Path(args.work).resolve()
    base.mkdir(parents=True, exist_ok=True)
    existing_records = []
    if args.reuse and (base / "proof_records.json").is_file():
        existing_records = pr.load_records(base / "proof_records.json")
    work = Path(tempfile.mkdtemp(prefix="run-", dir=base))
    (base / "latest.txt").write_text(str(work) + "\n", encoding="utf-8")

    tasks = []
    req_hops = [(128, 64)] if args.smoke else [(128, 64), (64, 32)]
    for wide, narrow in req_hops:
        tag = f"req_{wide}x{narrow}"
        fdir = work / "fixtures" / tag
        subprocess.run([args.fixture, "adapter", str(wide), str(narrow), str(fdir)],
                       check=True, timeout=60)
        meta = json.loads((fdir / "bindings.json").read_text(encoding="utf-8"))
        ser_rtl = (fdir / "serializer.v").read_text(encoding="utf-8")
        des_rtl = (fdir / "deserializer.v").read_text(encoding="utf-8")
        ser_full, ser_har, ser_asm = build_req_serializer_harness(
            ser_rtl, meta["serializer"], wide, narrow
        )
        des_full, des_har, des_asm = build_req_deserializer_harness(
            des_rtl, meta["deserializer"], wide, narrow
        )
        tasks.append({
            "name": f"{tag}_ser",
            "property": f"wide_adapter.req.serializer.{wide}x{narrow}",
            "instance": {"kind": "req_serializer", "wide_bytes": wide, "narrow_bytes": narrow,
                         "ratio": "2:1", "payload_bits": wide * 10},
            "top": meta["serializer"]["module"],
            "module_rtl": ser_rtl,
            "harness_text": ser_har,
            "formal_rtl": ser_full,
            "assumptions": ser_asm,
            "mode": "prove",
            "depth": 2,
            "engine": "smtbmc z3",
            "expect": "PASS",
            "record": True,
        })
        tasks.append({
            "name": f"{tag}_des",
            "property": f"wide_adapter.req.deserializer.{narrow}x{wide}",
            "instance": {"kind": "req_deserializer", "wide_bytes": wide, "narrow_bytes": narrow,
                         "ratio": "1:2", "payload_bits": wide * 10},
            "top": meta["deserializer"]["module"],
            "module_rtl": des_rtl,
            "harness_text": des_har,
            "formal_rtl": des_full,
            "assumptions": des_asm,
            "mode": "prove",
            "depth": 2,
            "engine": "smtbmc z3",
            "expect": "PASS",
            "record": True,
        })

    # Response 2:1 serializers and single-stage response assemblers (up to 32:1).
    rsp_pairs = [(128, 64), (128, 4)] if args.smoke else [(128, 64), (64, 32), (128, 32), (128, 4)]
    for wide, narrow in rsp_pairs:
        tag = f"rsp_{wide}x{narrow}"
        fdir = work / "fixtures" / tag
        subprocess.run([args.fixture, "response_adapter", str(wide), str(narrow), str(fdir)],
                       check=True, timeout=60)
        meta = json.loads((fdir / "bindings.json").read_text(encoding="utf-8"))
        if wide == 2 * narrow:
            ser_rtl = (fdir / "serializer.v").read_text(encoding="utf-8")
            ser_full, ser_har, ser_asm = build_rsp_serializer_harness(
                ser_rtl, meta["serializer"], wide, narrow
            )
            tasks.append({
                "name": f"{tag}_ser",
                "property": f"wide_adapter.rsp.serializer.{wide}x{narrow}",
                "instance": {"kind": "rsp_serializer", "wide_bytes": wide, "narrow_bytes": narrow,
                             "ratio": "2:1", "payload_bits": wide * 9},
                "top": meta["serializer"]["module"],
                "module_rtl": ser_rtl,
                "harness_text": ser_har,
                "formal_rtl": ser_full,
                "assumptions": ser_asm,
                "mode": "prove",
                "depth": 2,
                "engine": "smtbmc z3",
                "expect": "PASS",
                "record": True,
            })
        des_rtl = (fdir / "deserializer.v").read_text(encoding="utf-8")
        des_full, des_har, des_asm = build_rsp_assembler_harness(
            des_rtl, meta["deserializer"], wide, narrow
        )
        tasks.append({
            "name": f"{tag}_asm",
            "property": f"wide_adapter.rsp.assembler.{narrow}x{wide}",
            "instance": {"kind": "rsp_assembler", "wide_bytes": wide, "narrow_bytes": narrow,
                         "ratio": f"1:{wide // narrow}", "payload_bits": wide * 9},
            "top": meta["deserializer"]["module"],
            "module_rtl": des_rtl,
            "harness_text": des_har,
            "formal_rtl": des_full,
            "assumptions": des_asm,
            "mode": "prove",
            "depth": 2,
            "engine": "smtbmc z3",
            "expect": "PASS",
            "record": True,
        })

    # Half-rate pipes and 4-input switch outputs at 64 and 128 bytes.
    widths = [128] if args.smoke else [64, 128]
    for wbytes in widths:
        pdir = work / "fixtures" / f"half_{wbytes}"
        subprocess.run([args.fixture, "half_pipe", str(wbytes), str(pdir)], check=True, timeout=60)
        pmeta = json.loads((pdir / "bindings.json").read_text(encoding="utf-8"))
        prtl = (pdir / "module.v").read_text(encoding="utf-8")
        pfull, phar, pasm = build_half_pipe_harness(prtl, pmeta, wbytes)
        tasks.append({
            "name": f"half_pipe_{wbytes}",
            "property": f"wide_pipe.half.{wbytes}B",
            "instance": {"kind": "half_pipe", "word_bytes": wbytes, "payload_bits": wbytes * 10},
            "top": pmeta["module"],
            "module_rtl": prtl,
            "harness_text": phar,
            "formal_rtl": pfull,
            "assumptions": pasm,
            "mode": "prove",
            "depth": 4,
            "engine": "smtbmc z3",
            "expect": "PASS",
            "record": True,
        })

        sdir = work / "fixtures" / f"switch_{wbytes}"
        subprocess.run([args.fixture, "switch_output", str(wbytes), str(sdir), "4"],
                       check=True, timeout=60)
        smeta = json.loads((sdir / "bindings.json").read_text(encoding="utf-8"))
        srtl = (sdir / "module.v").read_text(encoding="utf-8")
        sfull, shar, sasm = build_switch_output_harness(srtl, smeta, wbytes, 4)
        tasks.append({
            "name": f"switch_output_{wbytes}",
            "property": f"wide_switch.output.{wbytes}B",
            "instance": {"kind": "switch_output", "word_bytes": wbytes, "inputs": 4,
                         "payload_bits": wbytes * 9},
            "top": smeta["module"],
            "module_rtl": srtl,
            "harness_text": shar,
            "formal_rtl": sfull,
            "assumptions": sasm,
            "mode": "prove",
            "depth": 4,
            "engine": "smtbmc z3",
            "expect": "PASS",
            "record": True,
        })

    # Designated negative fault controls (request + response).
    neg_controls = [
        ("adapter", "drop_high_data", "serializer", "BYTE_CONSERVATION"),
        ("adapter", "copy_first_be", "serializer", "BYTE_CONSERVATION"),
        ("adapter", "bad_second_addr", "serializer", "NARROW_META"),
        ("adapter", "swap_des_halves", "deserializer", "BYTE_CONSERVATION"),
        ("response_adapter", "rsp_drop_high_reach", "serializer", "SPLIT_COMPLETION"),
        ("response_adapter", "swap_rsp_groups", "deserializer", "BYTE_CONSERVATION"),
    ]
    for mode_arg, fault, side, expect_assert in neg_controls:
        fdir = work / "fixtures" / f"neg_{fault}"
        subprocess.run([args.fixture, mode_arg, "128", "64", str(fdir), fault],
                       check=True, timeout=60)
        meta = json.loads((fdir / "bindings.json").read_text(encoding="utf-8"))
        if mode_arg == "adapter" and side == "serializer":
            rtl = (fdir / "serializer.v").read_text(encoding="utf-8")
            full, har, asm = build_req_serializer_harness(rtl, meta["serializer"], 128, 64)
            top = meta["serializer"]["module"]
        elif mode_arg == "adapter":
            rtl = (fdir / "deserializer.v").read_text(encoding="utf-8")
            full, har, asm = build_req_deserializer_harness(rtl, meta["deserializer"], 128, 64)
            top = meta["deserializer"]["module"]
        elif side == "serializer":
            rtl = (fdir / "serializer.v").read_text(encoding="utf-8")
            full, har, asm = build_rsp_serializer_harness(rtl, meta["serializer"], 128, 64)
            top = meta["serializer"]["module"]
        else:
            rtl = (fdir / "deserializer.v").read_text(encoding="utf-8")
            full, har, asm = build_rsp_assembler_harness(rtl, meta["deserializer"], 128, 64)
            top = meta["deserializer"]["module"]
        tasks.append({
            "name": f"fault_{fault}",
            "property": f"wide_adapter.fault.{fault}",
            "instance": {"kind": side, "wide_bytes": 128, "narrow_bytes": 64, "fault": fault},
            "top": top,
            "module_rtl": rtl,
            "harness_text": har,
            "formal_rtl": full,
            "assumptions": asm,
            "mode": "bmc",
            "depth": 6,
            "engine": "smtbmc z3",
            "expect": "FAIL",
            "expect_assert": expect_assert,
            "record": False,
        })

    def run_one(task):
        rec_inputs = None
        stmt = None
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
            if args.reuse:
                reused = pr.find_reusable(
                    existing_records,
                    property_name=task["property"],
                    statement=stmt,
                    instance=task["instance"],
                    inputs=rec_inputs,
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
                inputs=rec_inputs,
            )
        return task, res, ok, rec

    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        outcomes = list(pool.map(run_one, tasks))

    summary = []
    records = []
    failed = []
    for task, res, ok, rec in outcomes:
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
        if rec is not None:
            records.append(rec)
        print(
            f"WIDE_FORMAL {task['name']} mode={task['mode']} status={res['status']} "
            f"violated={','.join(res['violated'])} seconds={res['seconds']} {'OK' if ok else 'FAIL'}",
            flush=True,
        )
        if not ok:
            failed.append(task["name"])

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
    print(f"WIDE_ADAPTER_FORMAL_PASS tasks={len(summary)} records={len(records)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
