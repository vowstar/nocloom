#!/usr/bin/env python3
"""Generate an engine-neutral SV formal harness binding target_capacity_properties.sv
to a target_capacity_formal fixture emitted by nocloom_verif_fixture.
"""
import argparse
import json
import re
import subprocess
from pathlib import Path


def probe_map(component):
    return {p["signal"]: (p["name"], p["width"]) for p in component["ports"] if p["endpoint"] == "probe"}


def port_map(component):
    return {p["name"]: p for p in component["ports"]}


def pack_vec(entries, elem_w, width_check=None):
    parts = []
    for name, w in reversed(entries):
        if width_check is not None and w != width_check:
            raise ValueError(f"Probe {name} width {w} != expected {width_check}")
        parts.append(name)
    return "{" + ", ".join(parts) + "}"


def emit_harness(component, params, out_sv, legal_target=True, check_liveness=False,
                 check_order_step=False):
    legal_target = legal_target and not int(params.get("allow_illegal_target", 0))
    check_liveness = check_liveness or bool(int(params.get("check_liveness", 0)))
    pm = port_map(component)
    pr = probe_map(component)

    k = int(params.get("capacity", 32))
    split_r = int(params.get("split_reads", 0))
    split_w = int(params.get("split_writes", 0))
    split = 1 if (split_r > 0 or split_w > 0) else 0
    r_slots = split_r if split else k
    w_slots = split_w if split else k
    id_w = int(params.get("id_bits", 2))
    len_w = int(params.get("packet_len_bits", 4))
    data_w = int(params.get("data_bits", 32))
    ilv = int(params.get("interleave", 0))
    pooled_bits = int(params.get("pooled_id_bits", 0))
    pooled = 1 if (pooled_bits > 0 and id_w > 0) else 0
    separate = int(params.get("separate", 0))
    direct = 1 if (ilv and int(params.get("response_direct", 0))) else 0
    fused_merge = int(params.get("fused_merge", 0))
    timeout_cycles = int(params.get("timeout_cycles", 0))
    report_only = 1 if (timeout_cycles > 0 and int(params.get("timeout_error_on_expiry", 1)) == 0) else 0
    share_resp = 1 if (ilv and not separate) else 0
    wrap_reads = int(params.get("wrap_reads", 0))
    mixed_bursts = int(params.get("mixed_write_bursts", 0))
    multi_write = int(params.get("multi_write", 0)) or mixed_bursts
    legal_b = int(legal_target or int(params.get("legal_b", 0)))
    max_read_length = int(params.get("max_read_length", (1 << len_w) - 1))
    native_writes = int(params.get("native_writes", 0))
    # Without decode windows, the upstream error bit identifies local writes.
    # Separate response visibility exposes a held completion before it handshakes.
    check_mixed_b = not (pooled or share_resp or int(params.get("windowed", 0))
                         or native_writes or (multi_write and not mixed_bursts))
    read_size = params.get("read_size")

    key_w = max(1, id_w)
    phys_id_w = pooled_bits if pooled else key_w
    r_aw = 1 if r_slots <= 1 else (r_slots - 1).bit_length()
    w_aw = 1 if w_slots <= 1 else (w_slots - 1).bit_length()
    if not split:
        r_aw = w_aw = 1 if k <= 1 else (k - 1).bit_length()
    p_cw = k.bit_length()
    r_cw = r_slots.bit_length()
    w_cw = w_slots.bit_length()
    r_iw = max(1, (r_slots - 1).bit_length())
    w_iw = max(1, (w_slots - 1).bit_length())
    byte_sel_w = max(1, (data_w // 8 - 1).bit_length())

    use_keyed_w_cnt = 1 if "w.key0.count" in pr else 0
    w_num_cnt_keys = 0
    while f"w.key{w_num_cnt_keys}.count" in pr:
        w_num_cnt_keys += 1
    w_num_cnt_keys = max(1, w_num_cnt_keys)

    r_pool_slots = 0
    while f"r.id_pool{r_pool_slots}.count" in pr:
        r_pool_slots += 1
    w_pool_slots = 0
    while f"w.id_pool{w_pool_slots}.count" in pr:
        w_pool_slots += 1
    r_pool_slots = max(1, r_pool_slots)
    w_pool_slots = max(1, w_pool_slots)

    def req_probe(sig, exp_w=None, default=None):
        if sig in pr:
            name, w = pr[sig]
            if exp_w is not None and w != exp_w:
                raise ValueError(f"Probe {sig} ({name}) width {w} != expected {exp_w}")
            return name
        if default is not None:
            return default
        raise KeyError(f"Missing required probe {sig}")

    # Collect DUT inputs vs outputs for top module ports.
    top_inputs = []
    dut_decls = []
    dut_conns = []
    for p in component["ports"]:
        name, w = p["name"], p["width"]
        span = f"[{w - 1}:0] " if w > 1 else ""
        if p["input"]:
            top_inputs.append(f"  input logic {span}{name}")
            dut_conns.append(f".{name}({name})")
        else:
            dut_decls.append(f"  logic {span}{name};")
            dut_conns.append(f".{name}({name})")
    top_inputs.extend([
        "  input logic trk_pick",
        f"  input logic [{byte_sel_w - 1}:0] trk_byte_sel",
        f"  input logic [{len_w - 1}:0] trk_beat_sel",
        "  input logic fifo_pick_a",
        "  input logic fifo_pick_b",
        "  input logic g_pick_a",
        "  input logic g_pick_b",
    ])

    # Assemble packed row vectors with automatic width checks.
    r_state_e = [pr[f"r.row{i}.state"] for i in range(r_slots)]
    r_is_read_e = [pr[f"r.row{i}.is_read"] if not split else ("1'b1", 1) for i in range(r_slots)]
    r_key_e = [pr[f"r.row{i}.id"] if id_w else ("1'b0", 1) for i in range(r_slots)]
    r_ahead_e = [pr[f"r.row{i}.ahead"] for i in range(r_slots)]
    r_left_e = [pr[f"r.row{i}.left"] for i in range(r_slots)]

    w_pfx = "w.row" if split else "r.row"
    w_state_e = [pr[f"{w_pfx}{i}.state"] for i in range(w_slots)]
    w_is_read_e = [pr[f"{w_pfx}{i}.is_read"] if not split else ("1'b0", 1) for i in range(w_slots)]
    w_key_e = [pr[f"{w_pfx}{i}.id"] if id_w else ("1'b0", 1) for i in range(w_slots)]
    w_ahead_e = [pr[f"{w_pfx}{i}.ahead"] for i in range(w_slots)]
    r_order = [f"r.ord{i}" for i in range(r_slots)]
    w_order = ([f"w.ord{i}" for i in range(w_slots)] if split else list(reversed(r_order)))

    def order_field(order, field, width):
        return pack_vec([(req_probe(f"{entry}.{field}", width), width) for entry in order],
                        width, width)

    w_key_cnt_e = [pr[f"w.key{i}.count"] for i in range(w_num_cnt_keys)] if use_keyed_w_cnt else [(f"{w_cw}'d0", w_cw)]

    r_pool_cnt_e = [pr[f"r.id_pool{i}.count"] for i in range(r_pool_slots)] if pooled else [(f"{r_cw}'d0", r_cw)]
    r_pool_key_e = [pr[f"r.id_pool{i}.key"] for i in range(r_pool_slots)] if pooled else [(f"{key_w}'d0", key_w)]
    w_pool_cnt_e = [pr[f"w.id_pool{i}.count"] for i in range(w_pool_slots)] if pooled else [(f"{w_cw}'d0", w_cw)]
    w_pool_key_e = [pr[f"w.id_pool{i}.key"] for i in range(w_pool_slots)] if pooled else [(f"{key_w}'d0", key_w)]

    has_w_id = "nl_wreq_id" in pm
    has_r_id = "nl_rreq_id" in pm
    has_r_start_addr = "nl_rreq_start_address" in pm
    has_w_start_addr = "nl_wreq_start_address" in pm
    has_axi_id = "nl_axi_arid" in pm
    has_cut = "nl_hint_cut" in pm
    user_w = pm["nl_axi_ruser"]["width"] if "nl_axi_ruser" in pm else 1
    w_beat_max_size = (data_w // 8).bit_length() - 1
    wd_width = max(1, (timeout_cycles - 1).bit_length())
    wd_channels = ("aw", "w", "ar", "b", "r")
    wd_wait = [
        (req_probe(f"timeout.{ch}.waiting", 1, "1'b0"), 1) for ch in wd_channels
    ]
    wd_count = [
        (req_probe(f"timeout.{ch}.count", wd_width, f"{wd_width}'d0"), wd_width)
        for ch in wd_channels
    ]
    r_start = "nl_rreq_start_address" if has_r_start_addr else "nl_rreq_address"
    mixed_reads = fused_merge and "wrap_reads" not in params
    read_bursts = "(nl_rreq_burst == 2'd2)" if wrap_reads else "(nl_rreq_burst == 2'd1)"
    if mixed_reads:
        read_bursts = "((nl_rreq_burst == 2'd1) || (nl_rreq_burst == 2'd2))"
    w_start = (" && (nl_wreq_start_address == nl_wreq_address)" if has_w_start_addr else "")
    if multi_write and has_w_start_addr:
        w_start = " && (!nl_wreq_first || (nl_wreq_start_address == nl_wreq_address))"

    # Standard upstream request validity & valid/ready hold assumptions (engine-neutral SVA).
    env_lines = [
        "  default clocking cb @(posedge nl_clk); endclocking",
        "  default disable iff (!nl_reset_n);",
        "  // Upstream Weft request invariants (single-source protocol contract).",
        "  a_up_w_fixed: assume property (nl_wreq_valid |-> (nl_wreq_write == 1'b1) && (nl_wreq_source == 1'b0) && (nl_wreq_size <= 3'd" + str(w_beat_max_size) + ") && (nl_wreq_burst == 2'd1)" + w_start + ");",
        "  a_up_r_fixed: assume property (nl_rreq_valid |-> (nl_rreq_write == 1'b0) && (nl_rreq_source == 1'b1) && nl_rreq_first && nl_rreq_last && (nl_rreq_size <= 3'd" + str(w_beat_max_size) + ") && " + read_bursts + (" && (nl_rreq_start_address == nl_rreq_address)" if has_r_start_addr else "") + ");",
        "  a_up_w_hold: assume property (nl_wreq_valid && !nl_wreq_ready |=> nl_wreq_valid && $stable(nl_wreq_address) && $stable(nl_wreq_length) && $stable(nl_wreq_size) && $stable(nl_wreq_burst) && $stable(nl_wreq_error)" + (" && $stable(nl_wreq_start_address)" if has_w_start_addr else "") + (" && $stable(nl_wreq_id)" if has_w_id else "") + ");",
        "  a_up_r_hold: assume property (nl_rreq_valid && !nl_rreq_ready |=> nl_rreq_valid && $stable(nl_rreq_address) && $stable(nl_rreq_length) && $stable(nl_rreq_size) && $stable(nl_rreq_burst) && $stable(nl_rreq_error)" + (" && $stable(nl_rreq_start_address)" if has_r_start_addr else "") + (" && $stable(nl_rreq_id)" if has_r_id else "") + ");",
    ]
    if wrap_reads or mixed_reads:
        legal_lengths = " || ".join(f"(nl_rreq_length == {length})"
                                    for length in (1, 3, 7, 15) if length < 1 << len_w)
        env_lines.extend([
            f"  a_wrap_length: assume property (nl_rreq_valid && nl_rreq_burst == 2'd2 |-> {legal_lengths});",
            f"  a_wrap_address: assume property (nl_rreq_valid && nl_rreq_burst == 2'd2 |-> (({r_start} >> nl_rreq_size) << nl_rreq_size) == {r_start});",
        ])
    if max_read_length < (1 << len_w) - 1:
        env_lines.append(
            f"  a_read_length_bound: assume property (nl_rreq_valid |-> nl_rreq_length <= {max_read_length});")
    if "read_length" in params:
        length = int(params["read_length"])
        if not 0 <= length <= min(max_read_length, (1 << len_w) - 1) or (
                wrap_reads and length not in (1, 3, 7, 15)):
            raise ValueError("Read length is outside the selected burst domain")
        env_lines.append(f"  a_read_length: assume property (nl_rreq_valid |-> nl_rreq_length == {length});")
    if read_size is not None:
        env_lines.append(
            f"  a_read_size: assume property (nl_rreq_valid |-> nl_rreq_size == {int(read_size)});")
    if int(params.get("word_aligned_reads", 0)):
        env_lines.append(
            f"  a_read_word_alignment: assume property (nl_rreq_valid |-> {r_start}[{byte_sel_w - 1}:0] == '0);")
    if int(params.get("native_reads", 0)):
        env_lines.append("  a_read_native: assume property (!nl_rreq_valid || !nl_rreq_error);")
    if native_writes:
        if int(params.get("windowed", 0)):
            raise ValueError("Native write assumptions require a fixture without decode windows")
        env_lines.append("  a_write_native: assume property (!nl_wreq_valid || !nl_wreq_error);")
    if int(params.get("no_writes", 0)):
        env_lines.append("  a_no_writes: assume property (!nl_wreq_valid);")
    if int(params.get("no_reads", 0)):
        env_lines.append("  a_no_reads: assume property (!nl_rreq_valid);")
    if multi_write:
        w_addr_w = pm["nl_wreq_address"]["width"]
        env_lines.extend([
            f"  logic [{len_w - 1}:0] w_left, w_length;",
            f"  logic [{w_addr_w - 1}:0] w_addr;",
            "  always_ff @(posedge nl_clk or negedge nl_reset_n) begin",
            "    if (!nl_reset_n) begin w_left <= '0; w_length <= '0; w_addr <= '0; end",
            "    else if (nl_wreq_valid && nl_wreq_ready) begin",
            "      w_left <= nl_wreq_first ? nl_wreq_length : w_left - 1'b1;",
            "      w_length <= nl_wreq_length;",
            f"      w_addr <= nl_wreq_address + {w_addr_w}'d{data_w // 8};",
            "    end",
            "  end",
            f"  a_write_size: assume property (nl_wreq_valid |-> (nl_wreq_size == {w_beat_max_size})" + ("" if mixed_bursts else " && !nl_wreq_error") + ");",
            "  a_write_first: assume property (nl_wreq_valid |-> "
            "(nl_wreq_first == (w_left == '0)) && (!nl_wreq_first || nl_wreq_length inside {[1:3]}));",
            "  a_write_tail: assume property (nl_wreq_valid |-> (nl_wreq_last == (w_left == 1)));",
            "  a_write_next: assume property (nl_wreq_valid && !nl_wreq_first |-> "
            "nl_wreq_length == w_length && nl_wreq_address == w_addr);",
            "  a_write_hold_beat: assume property (nl_wreq_valid && !nl_wreq_ready |=> "
            "$stable({nl_wreq_first, nl_wreq_last, nl_wreq_data, nl_wreq_be}));",
            "  a_write_fair_continue: assume property (w_left != '0 |-> s_eventually nl_wreq_valid);",
        ])
        if mixed_bursts:
            env_lines.extend([
                "  logic write_error;",
                "  always_ff @(posedge nl_clk) if (nl_wreq_valid && nl_wreq_ready && nl_wreq_first) "
                "write_error <= nl_wreq_error;",
                "  a_write_error: assume property (nl_wreq_valid && !nl_wreq_first |-> "
                "nl_wreq_error == write_error);",
            ])
        if has_w_id:
            env_lines.extend([
                f"  logic [{id_w - 1}:0] w_id;",
                "  always_ff @(posedge nl_clk) if (nl_wreq_valid && nl_wreq_ready && nl_wreq_first) "
                "w_id <= nl_wreq_id;",
                "  a_write_id: assume property (nl_wreq_valid && !nl_wreq_first |-> nl_wreq_id == w_id);",
            ])
        if has_w_start_addr:
            env_lines.extend([
                f"  logic [{w_addr_w - 1}:0] w_start;",
                "  always_ff @(posedge nl_clk) if (nl_wreq_valid && nl_wreq_ready && nl_wreq_first) "
                "w_start <= nl_wreq_start_address;",
                "  a_write_start: assume property (nl_wreq_valid && !nl_wreq_first |-> "
                "nl_wreq_start_address == w_start);",
            ])
    else:
        env_lines.append("  a_up_w_beat: assume property (nl_wreq_valid |-> (nl_wreq_length == '0) && nl_wreq_first && nl_wreq_last);")
    if not separate:
        env_lines.append("  a_up_shared_req: assume property (!(nl_wreq_valid && nl_rreq_valid));")

    sv = f"""// SPDX-License-Identifier: Apache-2.0
// Auto-generated formal binding wrapper for {component['module']}.
module target_capacity_formal_top (
{",\n".join(top_inputs)}
);
{chr(10).join(dut_decls)}

  {component['module']} dut (
    {",\n    ".join(dut_conns)}
  );

{chr(10).join(env_lines)}

  target_capacity_properties #(
    .K({k}),
    .W_SLOTS({w_slots}),
    .R_SLOTS({r_slots}),
    .ID_W({max(1, id_w)}),
    .KEY_W({key_w}),
    .PHYS_ID_W({phys_id_w}),
    .LEN_W({len_w}),
    .DATA_W({data_w}),
    .BYTE_SEL_W({byte_sel_w}),
    .RUSER_W({user_w}),
    .SPLIT({split}),
    .ILV({ilv}),
    .DIRECT({direct}),
    .FUSED_MERGE({fused_merge}),
    .WRAP_READS({int(bool(wrap_reads or mixed_reads))}),
    .KEYED_R_PROGRESS({int("r.key0.in_prog" in pr)}),
    .POOLED({pooled}),
    .R_POOL_SLOTS({r_pool_slots}),
    .W_POOL_SLOTS({w_pool_slots}),
    .USE_KEYED_W_CNT({use_keyed_w_cnt}),
    .W_NUM_CNT_KEYS({w_num_cnt_keys}),
    .TIMEOUT_CYCLES({timeout_cycles}),
    .WD_W({wd_width}),
    .REPORT_ONLY({report_only}),
    .SHARE_RESP({share_resp}),
    .ENV_LEGAL_TARGET({1 if legal_target else 0}),
    .ENV_LEGAL_B({legal_b}),
    .CHECK_LIVENESS({int(check_liveness)}),
    .CHECK_ORDER_STEP({int(check_order_step)}),
    .MULTI_WRITE({int(bool(multi_write and not mixed_bursts))}),
    .NATIVE_WRITES({native_writes}),
    .CHECK_SHARED_ACCOUNT({int(params.get("shared_account", 0))}),
    .CHECK_LONG_READ({int(params.get("long_read", 0))}),
    .CHECK_MIXED_B({int(check_mixed_b)})
  ) u_props (
    .clk(nl_clk),
    .nl_reset_n(nl_reset_n),
    .nl_axi_awvalid(nl_axi_awvalid),
    .nl_axi_awready(nl_axi_awready),
    .nl_axi_awid({"nl_axi_awid" if has_axi_id else f"{phys_id_w}'d0"}),
    .nl_axi_wvalid(nl_axi_wvalid),
    .nl_axi_wready(nl_axi_wready),
    .nl_axi_wlast(nl_axi_wlast),
    .nl_axi_bvalid(nl_axi_bvalid),
    .nl_axi_bready(nl_axi_bready),
    .nl_axi_bid({"nl_axi_bid" if has_axi_id else f"{phys_id_w}'d0"}),
    .nl_axi_bresp(nl_axi_bresp[1:0]),
    .nl_axi_arvalid(nl_axi_arvalid),
    .nl_axi_arready(nl_axi_arready),
    .nl_axi_arid({"nl_axi_arid" if has_axi_id else f"{phys_id_w}'d0"}),
    .nl_axi_arlen(nl_axi_arlen),
    .nl_axi_arsize(nl_axi_arsize),
    .nl_axi_rvalid(nl_axi_rvalid),
    .nl_axi_rready(nl_axi_rready),
    .nl_axi_rid({"nl_axi_rid" if has_axi_id else f"{phys_id_w}'d0"}),
    .nl_axi_rlast(nl_axi_rlast),
    .nl_axi_rresp(nl_axi_rresp[1:0]),
    .nl_axi_rdata(nl_axi_rdata),
    .nl_axi_ruser({"nl_axi_ruser" if "nl_axi_ruser" in pm else "1'b0"}),
    .w_req_valid(nl_wreq_valid),
    .w_req_ready(nl_wreq_ready),
    .w_req_first(nl_wreq_first),
    .w_req_last(nl_wreq_last),
    .w_req_error(nl_wreq_error),
    .w_req_id({"nl_wreq_id" if has_w_id else "1'b0"}),
    .r_req_valid(nl_rreq_valid),
    .r_req_ready(nl_rreq_ready),
    .r_req_error(nl_rreq_error),
    .r_req_id({"nl_rreq_id" if has_r_id else "1'b0"}),
    .r_req_len(nl_rreq_length),
    .r_req_size(nl_rreq_size),
    .r_req_addr_low({r_start}[{len_w + byte_sel_w}:0]),
    .r_req_burst(nl_rreq_burst),
    .w_rsp_valid(nl_wrsp_valid),
    .w_rsp_ready(nl_wrsp_ready),
    .w_rsp_id({"nl_wrsp_id" if has_w_id else "1'b0"}),
    .w_rsp_code(nl_wrsp_result[1:0]),
    .r_rsp_valid(nl_rrsp_valid),
    .r_rsp_ready(nl_rrsp_ready),
    .r_rsp_id({"nl_rrsp_id" if has_r_id else "1'b0"}),
    .r_rsp_code(nl_rrsp_result[1:0]),
    .r_rsp_first(nl_rrsp_first),
    .r_rsp_last(nl_rrsp_last),
    .r_rsp_data(nl_rrsp_data),
    .r_rsp_user({"nl_rrsp_user" if "nl_rrsp_user" in pm else "1'b0"}),
    .r_rsp_cut({"nl_hint_cut" if has_cut else "1'b0"}),
    .trk_pick(trk_pick),
    .trk_byte_sel(trk_byte_sel),
    .trk_beat_sel(trk_beat_sel),
    .fifo_pick_a(fifo_pick_a),
    .fifo_pick_b(fifo_pick_b),
    .g_pick_a(g_pick_a),
    .g_pick_b(g_pick_b),
    .pool_count({req_probe("pool.count", p_cw, f"{p_cw}'d0")}),
    .pool_full({req_probe("pool.full", 1, "1'b0") if not split else "1'b0"}),
    .pool_nearly_full({req_probe("pool.nearly_full", 1, "1'b0") if (not split and k >= 2) else "1'b0"}),
    .write_pool_count({req_probe("pool.write_count", w_cw, f"{w_cw}'d0")}),
    .read_pool_count({req_probe("pool.read_count", r_cw, f"{r_cw}'d0")}),
    .read_pool_full({req_probe("pool.read_full", 1, "1'b0") if split else "1'b0"}),
    .write_pool_full({req_probe("pool.write_full", 1, "1'b0") if split else "1'b0"}),
    .read_release({req_probe("pool.read_release", 1)}),
    .read_release_row({req_probe("pool.read_release_row", r_iw)}),
    .write_release({req_probe("pool.write_release", 1)}),
    .write_release_has_row({req_probe("pool.write_release_has_row", 1)}),
    .r_live_count({req_probe("r.live_count", r_cw, f"{r_cw}'d0")}),
    .r_state({pack_vec(r_state_e, 3, 3)}),
    .r_is_read({pack_vec(r_is_read_e, 1, 1)}),
    .r_key({pack_vec(r_key_e, key_w, key_w)}),
    .r_ahead({pack_vec(r_ahead_e, r_aw, r_aw)}),
    .r_left({pack_vec(r_left_e, len_w, len_w)}),
    .w_state({pack_vec(w_state_e, 3, 3)}),
    .w_is_read({pack_vec(w_is_read_e, 1, 1)}),
    .w_key({pack_vec(w_key_e, key_w, key_w)}),
    .w_ahead({pack_vec(w_ahead_e, w_aw, w_aw)}),
    .r_order_row({order_field(r_order, "row", r_iw)}),
    .r_order_tag({order_field(r_order, "tag", 2)}),
    .w_order_row({order_field(w_order, "row", w_iw)}),
    .w_order_tag({order_field(w_order, "tag", 2)}),
    .w_order_key({order_field(w_order, "key", key_w) if id_w else "'0"}),
    .r_ord_admit_row({req_probe("r.ord_admit_row", r_iw)}),
    .r_ord_admit_is_local({req_probe("r.ord_admit_is_local", 1)}),
    .r_ord_retire_row({req_probe("r.ord_retire_row", r_iw)}),
    .r_ord_local_load({req_probe("r.ord_local_load", 1)}),
    .r_ord_local_row({req_probe("r.ord_local_row", r_iw)}),
    .w_ord_count({req_probe("w.ord_cnt", w_cw)}),
    .w_ord_admit_row({req_probe("w.ord_admit_row", w_iw)}),
    .w_ord_admit_key({req_probe("w.ord_admit_key", key_w) if id_w else "1'b0"}),
    .w_ord_admit_is_local({req_probe("w.ord_admit_is_local", 1)}),
    .w_ord_retire({req_probe("w.ord_retire", 1)}),
    .w_ord_retire_row({req_probe("w.ord_retire_row", w_iw)}),
    .ar_pending({req_probe("r.ar_pending", 1)}),
    .ar_blocked({req_probe("r.ar_blocked", 1)}),
    .ar_row({req_probe("r.ar_row", r_iw)}),
    .ar_id({req_probe("r.ar.id", key_w, f"{key_w}'d0")}),
    .buf_used({req_probe("r.buf.used", 2)}),
    .buf_enq({req_probe("r.buf.enq", 1)}),
    .buf_deq({req_probe("r.buf.deq", 1)}),
    .buf_tail_p0({req_probe("r.buf.tail_pending0", 1)}),
    .buf_tail_p1({req_probe("r.buf.tail_pending1", 1)}),
    .buf0_row({req_probe("r.buf0.row", r_iw)}),
    .buf1_row({req_probe("r.buf1.row", r_iw)}),
    .buf0_key({req_probe("r.buf0.id", key_w, f"{key_w}'d0")}),
    .buf1_key({req_probe("r.buf1.id", key_w, f"{key_w}'d0")}),
    .buf0_data({req_probe("r.buf0.data", data_w)}),
    .buf1_data({req_probe("r.buf1.data", data_w)}),
    .buf0_code({req_probe("r.buf0.code", 2)}),
    .buf1_code({req_probe("r.buf1.code", 2)}),
    .buf0_tail({req_probe("r.buf0.tail", 1)}),
    .buf1_tail({req_probe("r.buf1.tail", 1)}),
    .r_owed({req_probe("r.owed", r_cw)}),
    .local_valid({req_probe("r.local.valid", 1)}),
    .local_load_req({req_probe("r.local.load_req", 1)}),
    .local_turn({req_probe("r.local.turn", 1)}),
    .local_row({req_probe("r.local.row", r_iw)}),
    .local_left({req_probe("r.local.left", len_w)}),
    .local_first({req_probe("r.local.first", 1)}),
    .local_code({req_probe("r.local.code", 2)}),
    .out_stalled({req_probe("r.out_stalled", 1)}),
    .out_owner({req_probe("r.out_owner", 2 if share_resp else 1)}),
    .out_row({req_probe("r.out_row", r_iw)}),
    .burst_held({req_probe("r.burst_held", 1) if direct or not ilv else "1'b0"}),
    .r_receive({req_probe("r.receive", 1)}),
    .r_receive_tail({req_probe("r.receive_tail", 1)}),
    .r_receive_row({req_probe("r.receive_row", r_iw)}),
    .r_direct_offer({req_probe("r.direct_offer", 1)}),
    .h_push({req_probe("r.buf.push", 1)}),
    .h_pop({req_probe("r.buf.pop", 1)}),
    .r_pop_evt({req_probe("r.pop", 1)}),
    .r_accept_evt({req_probe("r.accept", 1)}),
    .w_busy({req_probe("w.busy", 1)}),
    .w_head_in({req_probe("w.head_in", 1, req_probe("w.head_beat_in", 1))}),
    .w_head_pending({req_probe("w.head_pending", 1)}),
    .w_accept_evt({req_probe("w.accept", 1)}),
    .w_push_evt({req_probe("w.push", 1)}),
    .w_refused_evt({req_probe("w.refused", 1)}),
    .b_parked({req_probe("w.b_parked", 1)}),
    .b_parked_phys({req_probe("w.b_parked_phys", phys_id_w) if pooled else f"{phys_id_w}'d0"}),
    .bhold_valid({req_probe("w.bhold.valid", 1)}),
    .bhold_has_row({req_probe("w.bhold.has_row", 1)}),
    .bhold_row({req_probe("w.bhold.row", w_iw)}),
    .w_b_fire_evt({req_probe("w.b_fire", 1)}),
    .w_tail_pending({req_probe("w.tail_pending", 1)}),
    .w_tail_slot({req_probe("w.tail_slot", w_iw)}),
    .timeout_failed({req_probe("timeout.failed", 1, "1'b0")}),
    .timeout_b_owed({req_probe("timeout.b_owed", 1, "1'b0")}),
    .timeout_waiting({pack_vec(wd_wait, 1, 1)}),
    .timeout_count({pack_vec(wd_count, wd_width, wd_width)}),
    .held_ar({req_probe("timeout.arvalid", 1, "1'b0")}),
    .held_aw({req_probe("timeout.awvalid", 1, "1'b0")}),
    .held_w({req_probe("timeout.wvalid", 1, "1'b0")}),
    .w_key_cnt({pack_vec(w_key_cnt_e, w_cw, w_cw)}),
    .r_id_pool_cnt({pack_vec(r_pool_cnt_e, r_cw, r_cw)}),
    .r_id_pool_key({pack_vec(r_pool_key_e, key_w, key_w)}),
    .w_id_pool_cnt({pack_vec(w_pool_cnt_e, w_cw, w_cw)}),
    .w_id_pool_key({pack_vec(w_pool_key_e, key_w, key_w)})
  );
endmodule
"""
    Path(out_sv).write_text(sv, encoding="utf-8")


MATRIX_CASES = (
    ("k32_shared_ilv", ["capacity=32", "id_bits=2", "interleave=1", "windowed=1"]),
    ("k32_split", ["capacity=32", "split_reads=20", "split_writes=12", "separate=1", "id_bits=2", "interleave=1"]),
    ("k32_non_ilv", ["capacity=32", "id_bits=2", "interleave=0", "windowed=1"]),
    ("k32_direct", ["capacity=32", "id_bits=0", "interleave=1", "response_direct=1"]),
    ("k32_pooled", ["capacity=32", "id_bits=2", "pooled_id_bits=1", "interleave=1"]),
    ("k32_timeout", ["capacity=32", "id_bits=2", "interleave=1", "timeout_cycles=16"]),
    ("k64_fused_merge", ["capacity=64", "id_bits=2", "interleave=1", "fused_merge=1", "data_bits=64", "read_cursor_bits=3", "response_user=1"]),
    ("k128_shared", ["capacity=128", "id_bits=2", "interleave=1"]),
    ("split_wrap_bytes", ["capacity=2", "split_reads=1", "split_writes=1", "id_bits=1",
                          "separate=1", "data_bits=64", "fused_merge=1", "read_cursor_bits=3",
                          "response_user=1", "wrap_reads=1"]),
    ("split_multibeat_write", ["capacity=2", "split_reads=1", "split_writes=1", "id_bits=1",
                               "separate=1", "multi_write=1"]),
    ("split_wrap_two_words", ["capacity=32", "split_reads=1", "split_writes=31", "id_bits=0",
                              "separate=1", "data_bits=64", "fused_merge=1", "read_cursor_bits=3",
                              "response_user=1", "wrap_reads=1", "read_size=1", "read_length=7",
                              "native_reads=1", "word_aligned_reads=1"]),
    *((f"shared_{k}_port_balance", [f"capacity={k}", "id_bits=2", "interleave=1",
                                    "shared_account=1"]) for k in (32, 64, 128)),
    ("shared_long_read", ["capacity=32", "id_bits=1", "separate=1", "interleave=1",
                          "packet_len_bits=8", "long_read=1"]),
    ("shared_long_timeout", ["capacity=32", "id_bits=1", "interleave=1", "timeout_cycles=1048576"]),
    ("split_illegal_return", ["capacity=4", "split_reads=2", "split_writes=2", "id_bits=1",
                              "separate=1", "interleave=1", "response_direct=1",
                              "max_read_length=3", "multi_write=1", "allow_illegal_target=1"]),
    ("split_read_write_progress", ["capacity=4", "split_reads=2", "split_writes=2", "id_bits=0",
                                   "separate=1", "interleave=1", "response_direct=1",
                                   "max_read_length=3", "multi_write=1", "check_liveness=1"]),
    ("split_halfword_wrap", ["capacity=4", "split_reads=2", "split_writes=2", "id_bits=0",
                             "separate=1", "fused_merge=1", "read_cursor_bits=2",
                             "response_user=1", "wrap_reads=1", "read_length=3",
                             "read_size=1", "word_aligned_reads=1", "multi_write=1"]),
    ("split_concurrent_ids", ["capacity=4", "split_reads=2", "split_writes=2", "id_bits=2",
                              "separate=1", "interleave=1", "pooled_id_bits=1",
                              "max_read_length=1", "multi_write=1"]),
    ("split_mixed_write_bursts", ["capacity=32", "split_reads=29", "split_writes=3", "id_bits=0",
                                  "separate=1", "interleave=1", "timeout_cycles=16",
                                  "mixed_write_bursts=1"]),
    ("split_two_write_rows", ["capacity=4", "split_reads=2", "split_writes=2", "id_bits=1",
                              "separate=1", "interleave=1", "timeout_cycles=16",
                              "max_read_length=3", "mixed_write_bursts=1"]),
    ("split_mixed_write_timeout", ["capacity=32", "split_reads=29", "split_writes=3", "id_bits=0",
                                   "separate=1", "interleave=1", "timeout_cycles=16"]),
)


def check_properties_labels(sv_path):
    text = sv_path.read_text(encoding="utf-8")
    for idx in range(1, 13):
        needle = f"p_j{idx}_"
        if needle not in text:
            raise AssertionError(f"Missing property group {needle} in {sv_path}")


def bind_source_wrap(fixture, out):
    checker = Path(__file__).with_name("source_wrap_properties.sv").read_text(encoding="utf-8")
    named_ports = set(re.findall(r"\.(nl_\w+)", checker))
    for mode in ("wrap", "wrap_split"):
        dut_dir = out / mode
        subprocess.run([fixture, str(dut_dir), mode], check=True)
        ports = [line.split() for line in (dut_dir / "ports.tsv").read_text().splitlines()]
        inputs = {name for name, _, is_input in ports if is_input == "1"}
        available = {name for name, _, _ in ports}
        if missing := (inputs - named_ports) | (named_ports - available):
            raise ValueError(f"Packetizer connections differ for {mode}: {sorted(missing)}")
        (dut_dir / "formal_top.sv").write_text(checker, encoding="utf-8")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--fixture", required=True, help="Path to nocloom_verif_fixture")
    ap.add_argument("--packetizer-fixture", help="Emit both source WRAP proof inputs with --check-matrix")
    ap.add_argument("--out-dir", required=True, help="Directory for emitted RTL and binding wrapper")
    ap.add_argument("--param", action="append", default=[], help="key=value fixture parameter")
    ap.add_argument("--allow-illegal-target", action="store_true")
    ap.add_argument("--liveness", action="store_true")
    ap.add_argument("--order-step", action="store_true")
    ap.add_argument("--check-matrix", action="store_true",
                    help="Bind all representative target capacity cones and validate J1..J12 labels")
    args = ap.parse_args()

    out = Path(args.out_dir)
    out.mkdir(parents=True, exist_ok=True)
    if args.check_matrix:
        props_sv = Path(__file__).resolve().parent / "target_capacity_properties.sv"
        check_properties_labels(props_sv)
        if args.packetizer_fixture:
            bind_source_wrap(args.packetizer_fixture, out)
        for name, plist in MATRIX_CASES:
            sub = out / name
            sub.mkdir(parents=True, exist_ok=True)
            params = dict(kv.split("=", 1) for kv in plist)
            cmd = [args.fixture, "target_capacity_formal", str(sub)]
            for kv in plist:
                cmd.extend(["--param", kv])
            subprocess.run(cmd, check=True)
            meta = json.loads((sub / "ports.json").read_text(encoding="utf-8"))
            comp = meta[0] if isinstance(meta, list) else meta
            emit_harness(comp, params, sub / "formal_top.sv",
                         legal_target=not args.allow_illegal_target,
                         check_liveness=args.liveness,
                         check_order_step=args.order_step)
            print(f"BOUND {name}: {comp['module']} ({len(comp['ports'])} ports)")
        print(f"PASS target_capacity_formal_bind ({len(MATRIX_CASES)} cones)")
        return

    params = {}
    for kv in args.param:
        k, v = kv.split("=", 1)
        params[k] = v
    cmd = [args.fixture, "target_capacity_formal", str(out)]
    for kv in args.param:
        cmd.extend(["--param", kv])
    subprocess.run(cmd, check=True)
    meta = json.loads((out / "ports.json").read_text(encoding="utf-8"))
    comp = meta[0] if isinstance(meta, list) else meta
    emit_harness(comp, params, out / "formal_top.sv",
                 legal_target=not args.allow_illegal_target,
                 check_liveness=args.liveness,
                 check_order_step=args.order_step)
    print(f"BOUND {comp['module']} -> {out / 'formal_top.sv'}")


if __name__ == "__main__":
    main()
