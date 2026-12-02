#!/usr/bin/env python3
"""Bounded model check of liveness on a network with a modeled external bridge.

This harness runs SymbiYosys BMC (not an unbounded proof; unbounded smtbmc
k-induction and abc pdr do not converge on this lowered AXI4 bridge network
without manual internal DUT invariants).

Depth basis for default `--depth 30` with `--bound 10`:
- End-to-end write completion (`C_WRITE_DONE`) and 4-beat read completion
  (`C_READ_DONE`) through the bridge occur by cycles 21 and 22 (`buffered_cover`).
- Without admission reservation, filling the 4-beat bridge R buffer and the
  shared `ra -> rb` response link takes about 17 cycles, followed by 10 silent
  cycles before `PROGRESS` fails at cycle 27 (`no_reservation_cex`).
- Depth 30 checks 3 cycles past the unreserved deadlock witness and 8 cycles
  past full read/write completion within the solver time budget.  A BMC to
  depth D gives no guarantee past cycle D.
"""

import argparse
import json
from pathlib import Path
import re
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from async_fifo_formal import cover_locations  # noqa: E402
from endpoint_ports import endpoint_ports  # noqa: E402


P, Q, PICKS = 1, 1, 2
READS, WRITES = 2, 1
R_BUF_CAP, B_BUF_CAP = 4, 2


def bridge_definition(with_decl=False, buffered=True):
    cfg = {
        "schema_version": 10,
        "name": "bridge_live",
        "address_width": 32,
        "clock_gating": False,
        "arbitration": {"policy": "round_robin"},
        "reset_ports": [{"name": "reset_n"}],
        "test_ports": [{"name": "test"}],
        "clock_domains": [{
            "name": "main",
            "clock_port": "clk_main",
            "reset_port": "reset_n",
            "test_port": "test",
        }],
        "initiators": [
            {
                "name": "cpu",
                "clock_domain": "main",
                "protocol": "axi4",
                "data_width": 32,
                "max_outstanding": 2,
            },
            {
                "name": "bridge_out",
                "clock_domain": "main",
                "protocol": "axi4",
                "data_width": 32,
                "max_outstanding": 2,
            },
        ],
        "targets": [
            {
                "name": "bridge_in",
                "clock_domain": "main",
                "protocol": "axi4",
                "data_width": 32,
                "attributes": "amba",
                "max_outstanding": 2,
                "mappings": [{"base": "0x1000", "size": "0x1000"}],
            },
            {
                "name": "mem",
                "clock_domain": "main",
                "protocol": "axi4",
                "data_width": 32,
                "attributes": "amba",
                "max_outstanding": 2,
                "mappings": [{"base": "0x2000", "size": "0x1000"}],
            },
        ],
        "connectivity": {
            "cpu": ["bridge_in"],
            "bridge_out": ["mem"],
        },
        "topology": {
            "request": {
                "nodes": [{"name": "q"}],
                "links": [],
                "entries": [
                    {"endpoint": "cpu", "node": "q"},
                    {"endpoint": "bridge_out", "node": "q"},
                ],
                "exits": [
                    {"endpoint": "bridge_in", "node": "q"},
                    {"endpoint": "mem", "node": "q"},
                ],
            },
            "response": {
                "nodes": [{"name": "ra"}, {"name": "rb"}],
                "links": [{"from": "ra", "to": "rb"}],
                "entries": [
                    {"endpoint": "bridge_in", "node": "ra"},
                    {"endpoint": "mem", "node": "ra"},
                ],
                "exits": [
                    {"endpoint": "cpu", "node": "rb"},
                    {"endpoint": "bridge_out", "node": "rb"},
                ],
            },
        },
        "output": {"backend": "verilog", "language": "verilog_2001"},
    }
    cfg = endpoint_ports(cfg, id_width=1, len_width=4)
    if with_decl:
        rsp_wait = {
            "channel": {"initiator": "bridge_out", "direction": "response"},
            "waits_for": {"target": "bridge_in", "direction": "response"},
        }
        if buffered:
            rsp_wait["buffer"] = {
                "admission": "reserve_before_request",
                "release": "after_awaited_transfer",
            }
        cfg["external_components"] = [{
            "name": "bridge",
            "initiators": ["bridge_out"],
            "targets": ["bridge_in"],
            "waits": [
                {
                    "channel": {"target": "bridge_in", "direction": "request"},
                    "waits_for": {"initiator": "bridge_out", "direction": "request"},
                },
                rsp_wait,
            ],
        }]
    return cfg


def render_harness(mapping, bound, cover_mode):
    ports = {p["name"]: p["width"] for p in mapping["ports"]}
    bi_idw = ports["nl_t_bridge_in_arid"]
    mem_idw = ports["nl_t_mem_arid"]
    cpu_idw = ports["nl_i_cpu_arid"]
    bo_idw = ports["nl_i_bridge_out_arid"]

    wire_decls = "\n".join(
        f"wire [{w - 1}:0] {name};"
        for name, w in ports.items()
        if name not in ("clk_main", "reset_n", "test")
    )
    port_conns = ",\n".join(
        f"  .{name}({name})"
        for name in ports
        if name not in ("clk_main", "reset_n", "test")
    )
    fire_terms = [
        f"({p[:-5]}valid && {p[:-5]}ready)"
        for p in ports
        if p.endswith("valid") and (p[:-5] + "ready") in ports
    ]
    quiet_bits = max(1, bound.bit_length())

    cover_block = ""
    if cover_mode:
        cover_block = """
// A legal directed witness showing end-to-end read and write completion through the bridge.
always @* if (reset_n) begin
  assume (cpu_new_ar && cpu_new_aw && cpu_want_w && cpu_want_r && cpu_want_b);
  assume (cpu_ar_len_new == 1'b1 && cpu_new_id == 0);
  assume (br_want_r && br_want_b);
  assume (mem_want_ar && mem_want_aw && mem_want_w && mem_want_rv && mem_want_bv);
end
reg saw_read_done = 0, saw_write_done = 0;
always @(posedge clk_main) if (reset_n) begin
  if (nl_i_cpu_rvalid && nl_i_cpu_rready && nl_i_cpu_rlast) saw_read_done <= 1'b1;
  if (nl_i_cpu_bvalid && nl_i_cpu_bready) saw_write_done <= 1'b1;
  C_READ_DONE: cover (saw_read_done);
  C_WRITE_DONE: cover (saw_write_done);
end
"""

    return f"""`default_nettype none
module nl_bridge_live(input wire clk_main);
reg started = 0;
always @(posedge clk_main) started <= 1'b1;
wire reset_n = started;

{wire_decls}

{mapping['module']} u_dut (
  .clk_main(clk_main),
  .reset_n(reset_n),
  .test(1'b0),
{port_conns}
);

// ---------------------------------------------------------------------------
// CPU initiator environment: up to {READS} reads (1 or 2 beats) and {WRITES}
// single-beat write to bridge_in (0x1000), obeying F1 and F2.
// ---------------------------------------------------------------------------
(* anyseq *) wire cpu_new_ar, cpu_new_aw, cpu_want_w, cpu_want_r, cpu_want_b;
(* anyseq *) wire cpu_ar_len_new;
(* anyseq *) wire [{cpu_idw - 1}:0] cpu_new_id;

reg cpu_ar_v = 0, cpu_aw_v = 0, cpu_w_v = 0;
reg cpu_ar_len = 0;
reg [{cpu_idw - 1}:0] cpu_ar_id = 0, cpu_aw_id = 0;
reg [2:0] cpu_ar_sent = 0, cpu_aw_sent = 0, cpu_w_owed = 0;
reg [1:0] cpu_r_wait = 0, cpu_b_wait = 0, cpu_w_wait = 0;

wire cpu_ar_go = reset_n && !cpu_ar_v && cpu_new_ar && (cpu_ar_sent < {READS});
wire cpu_aw_go = reset_n && !cpu_aw_v && cpu_new_aw && (cpu_aw_sent < {WRITES});

assign nl_i_cpu_arvalid = cpu_ar_v;
assign nl_i_cpu_araddr  = 32'h0000_1000;
assign nl_i_cpu_arlen   = cpu_ar_len ? 4'd3 : 4'd0;
assign nl_i_cpu_arsize  = 3'd2;
assign nl_i_cpu_arburst = 2'b01;
assign nl_i_cpu_arlock  = 1'b0;
assign nl_i_cpu_arcache = 4'd3;
assign nl_i_cpu_arprot  = 3'd0;
assign nl_i_cpu_arid    = cpu_ar_id;

assign nl_i_cpu_awvalid = cpu_aw_v;
assign nl_i_cpu_awaddr  = 32'h0000_1000;
assign nl_i_cpu_awlen   = 4'd0;
assign nl_i_cpu_awsize  = 3'd2;
assign nl_i_cpu_awburst = 2'b01;
assign nl_i_cpu_awlock  = 1'b0;
assign nl_i_cpu_awcache = 4'd3;
assign nl_i_cpu_awprot  = 3'd0;
assign nl_i_cpu_awid    = cpu_aw_id;

assign nl_i_cpu_wvalid  = cpu_w_v;
assign nl_i_cpu_wdata   = 32'd0;
assign nl_i_cpu_wstrb   = 4'hf;
assign nl_i_cpu_wlast   = 1'b1;

assign nl_i_cpu_rready  = cpu_want_r || (cpu_r_wait == {P});
assign nl_i_cpu_bready  = cpu_want_b || (cpu_b_wait == {P});

always @(posedge clk_main) begin
  if (!reset_n) begin
    cpu_ar_v <= 0; cpu_aw_v <= 0; cpu_w_v <= 0;
    cpu_ar_sent <= 0; cpu_aw_sent <= 0; cpu_w_owed <= 0;
    cpu_r_wait <= 0; cpu_b_wait <= 0; cpu_w_wait <= 0;
  end else begin
    if (cpu_ar_go) begin
      cpu_ar_v <= 1'b1;
      cpu_ar_len <= cpu_ar_len_new;
      cpu_ar_id <= cpu_new_id;
      cpu_ar_sent <= cpu_ar_sent + 3'd1;
    end else if (nl_i_cpu_arready) begin
      cpu_ar_v <= 1'b0;
    end

    if (cpu_aw_go) begin
      cpu_aw_v <= 1'b1;
      cpu_aw_id <= cpu_new_id;
      cpu_aw_sent <= cpu_aw_sent + 3'd1;
    end else if (nl_i_cpu_awready) begin
      cpu_aw_v <= 1'b0;
    end

    cpu_w_owed <= cpu_w_owed + (nl_i_cpu_awvalid && nl_i_cpu_awready) - (nl_i_cpu_wvalid && nl_i_cpu_wready);
    if (cpu_w_v && nl_i_cpu_wready) cpu_w_v <= 1'b0;
    else if (!cpu_w_v && cpu_w_owed != 0 && (cpu_want_w || cpu_w_wait == {P})) cpu_w_v <= 1'b1;

    cpu_w_wait <= (cpu_w_owed != 0 && !cpu_w_v) ? (cpu_w_wait + 2'd1) : 2'd0;
    cpu_r_wait <= nl_i_cpu_rready ? 2'd0 : (cpu_r_wait + 2'd1);
    cpu_b_wait <= nl_i_cpu_bready ? 2'd0 : (cpu_b_wait + 2'd1);
  end
end

// ---------------------------------------------------------------------------
// External bridge model (bridge_in target -> bridge_out initiator).
// Keeps Wait 1 on AR/AW/W and models a {R_BUF_CAP}-beat R buffer and
// {B_BUF_CAP}-entry B buffer. Under NO_RESERVATION the admission reservation
// check is removed, allowing the buffer to fill and stall bridge_out RREADY.
// ---------------------------------------------------------------------------
reg br_ar_v = 0, br_aw_v = 0, br_w_v = 0;
reg [3:0] br_ar_len = 0;
reg [1:0] br_aw_open = 0;

reg [{bi_idw - 1}:0] br_rid_q [0:3];
reg [1:0] br_rid_head = 0, br_rid_tail = 0;
reg [2:0] br_rid_cnt = 0;

reg [{bi_idw - 1}:0] br_bid_q [0:3];
reg [1:0] br_bid_head = 0, br_bid_tail = 0;
reg [2:0] br_bid_cnt = 0;

reg br_rfifo_last [0:{R_BUF_CAP - 1}];
reg [1:0] br_rfifo_head = 0, br_rfifo_tail = 0;
reg [3:0] br_r_occ = 0, br_r_res = 0;

reg [2:0] br_b_occ = 0, br_b_res = 0;

(* anyseq *) wire br_want_r, br_want_b;
reg br_bi_rv = 0, br_bi_bv = 0;
reg [1:0] br_bi_r_wait = 0, br_bi_b_wait = 0;

wire [3:0] bi_ar_beats = {{1'b0, nl_t_bridge_in_arlen[2:0]}} + 4'd1;
`ifdef NO_RESERVATION
wire br_r_room = 1'b1;
wire br_b_room = 1'b1;
`else
wire br_r_room = nl_t_bridge_in_arvalid && ((br_r_res + br_r_occ + bi_ar_beats) <= 4'd{R_BUF_CAP});
wire br_b_room = (br_b_res + br_b_occ + 3'd1) <= 3'd{B_BUF_CAP};
`endif

assign nl_t_bridge_in_arready = reset_n && !br_ar_v && (br_rid_cnt < 3'd4) && br_r_room;
assign nl_t_bridge_in_awready = reset_n && !br_aw_v && (br_bid_cnt < 3'd4) && br_b_room;
assign nl_t_bridge_in_wready  = reset_n && !br_w_v;

assign nl_i_bridge_out_arvalid = br_ar_v;
assign nl_i_bridge_out_araddr  = 32'h0000_2000;
assign nl_i_bridge_out_arlen   = br_ar_len;
assign nl_i_bridge_out_arsize  = 3'd2;
assign nl_i_bridge_out_arburst = 2'b01;
assign nl_i_bridge_out_arlock  = 1'b0;
assign nl_i_bridge_out_arcache = 4'd3;
assign nl_i_bridge_out_arprot  = 3'd0;
assign nl_i_bridge_out_arid    = {bo_idw}'d0;

assign nl_i_bridge_out_awvalid = br_aw_v;
assign nl_i_bridge_out_awaddr  = 32'h0000_2000;
assign nl_i_bridge_out_awlen   = 4'd0;
assign nl_i_bridge_out_awsize  = 3'd2;
assign nl_i_bridge_out_awburst = 2'b01;
assign nl_i_bridge_out_awlock  = 1'b0;
assign nl_i_bridge_out_awcache = 4'd3;
assign nl_i_bridge_out_awprot  = 3'd0;
assign nl_i_bridge_out_awid    = {bo_idw}'d0;

assign nl_i_bridge_out_wvalid  = br_w_v && (br_aw_open != 0);
assign nl_i_bridge_out_wdata   = 32'd0;
assign nl_i_bridge_out_wstrb   = 4'hf;
assign nl_i_bridge_out_wlast   = 1'b1;

assign nl_i_bridge_out_rready  = reset_n && (br_r_occ < 4'd{R_BUF_CAP});
assign nl_i_bridge_out_bready  = reset_n && (br_b_occ < 3'd{B_BUF_CAP});

assign nl_t_bridge_in_rvalid   = br_bi_rv;
assign nl_t_bridge_in_rid      = br_rid_q[br_rid_head];
assign nl_t_bridge_in_rdata    = 32'd0;
assign nl_t_bridge_in_rresp    = 2'd0;
assign nl_t_bridge_in_rlast    = br_rfifo_last[br_rfifo_head];

assign nl_t_bridge_in_bvalid   = br_bi_bv;
assign nl_t_bridge_in_bid      = br_bid_q[br_bid_head];
assign nl_t_bridge_in_bresp    = 2'd0;

wire bi_ar_fire = nl_t_bridge_in_arvalid && nl_t_bridge_in_arready;
wire bo_ar_fire = nl_i_bridge_out_arvalid && nl_i_bridge_out_arready;
wire bi_aw_fire = nl_t_bridge_in_awvalid && nl_t_bridge_in_awready;
wire bo_aw_fire = nl_i_bridge_out_awvalid && nl_i_bridge_out_awready;
wire bi_w_fire  = nl_t_bridge_in_wvalid && nl_t_bridge_in_wready;
wire bo_w_fire  = nl_i_bridge_out_wvalid && nl_i_bridge_out_wready;
wire bo_r_fire  = nl_i_bridge_out_rvalid && nl_i_bridge_out_rready;
wire bi_r_fire  = nl_t_bridge_in_rvalid && nl_t_bridge_in_rready;
wire bo_b_fire  = nl_i_bridge_out_bvalid && nl_i_bridge_out_bready;
wire bi_b_fire  = nl_t_bridge_in_bvalid && nl_t_bridge_in_bready;

integer bi_ix;
initial begin
  for (bi_ix = 0; bi_ix < 4; bi_ix = bi_ix + 1) begin
    br_rid_q[bi_ix] = 0;
    br_bid_q[bi_ix] = 0;
  end
  for (bi_ix = 0; bi_ix < {R_BUF_CAP}; bi_ix = bi_ix + 1) br_rfifo_last[bi_ix] = 0;
end

`ifndef NO_RESERVATION
always @* if (reset_n) begin
  BUF_R_FITS: assert (!nl_i_bridge_out_rvalid || nl_i_bridge_out_rready);
  BUF_B_FITS: assert (!nl_i_bridge_out_bvalid || nl_i_bridge_out_bready);
end
`endif

always @(posedge clk_main) begin
  if (!reset_n) begin
    br_ar_v <= 0; br_aw_v <= 0; br_w_v <= 0; br_aw_open <= 0;
    br_rid_head <= 0; br_rid_tail <= 0; br_rid_cnt <= 0;
    br_bid_head <= 0; br_bid_tail <= 0; br_bid_cnt <= 0;
    br_rfifo_head <= 0; br_rfifo_tail <= 0; br_r_occ <= 0; br_r_res <= 0;
    br_b_occ <= 0; br_b_res <= 0;
    br_bi_rv <= 0; br_bi_bv <= 0; br_bi_r_wait <= 0; br_bi_b_wait <= 0;
  end else begin
    if (bi_ar_fire) begin
      br_ar_v <= 1'b1;
      br_ar_len <= nl_t_bridge_in_arlen;
      br_rid_q[br_rid_tail] <= nl_t_bridge_in_arid;
      br_rid_tail <= br_rid_tail + 2'd1;
    end else if (bo_ar_fire) begin
      br_ar_v <= 1'b0;
    end

    if (bi_aw_fire) begin
      br_aw_v <= 1'b1;
      br_bid_q[br_bid_tail] <= nl_t_bridge_in_awid;
      br_bid_tail <= br_bid_tail + 2'd1;
    end else if (bo_aw_fire) begin
      br_aw_v <= 1'b0;
    end
    br_aw_open <= br_aw_open + (bo_aw_fire ? 2'd1 : 2'd0) - (bo_w_fire ? 2'd1 : 2'd0);

    if (bi_w_fire) br_w_v <= 1'b1;
    else if (bo_w_fire) br_w_v <= 1'b0;

    if (bi_r_fire && nl_t_bridge_in_rlast) br_rid_head <= br_rid_head + 2'd1;
    br_rid_cnt <= br_rid_cnt + (bi_ar_fire ? 3'd1 : 3'd0) - ((bi_r_fire && nl_t_bridge_in_rlast) ? 3'd1 : 3'd0);

    if (bi_b_fire) br_bid_head <= br_bid_head + 2'd1;
    br_bid_cnt <= br_bid_cnt + (bi_aw_fire ? 3'd1 : 3'd0) - (bi_b_fire ? 3'd1 : 3'd0);

    if (bo_r_fire) begin
      br_rfifo_last[br_rfifo_tail] <= nl_i_bridge_out_rlast;
      br_rfifo_tail <= br_rfifo_tail + 2'd1;
    end
    if (bi_r_fire) br_rfifo_head <= br_rfifo_head + 2'd1;
    br_r_res <= br_r_res + (bi_ar_fire ? bi_ar_beats : 4'd0) - (bo_r_fire ? 4'd1 : 4'd0);
    br_r_occ <= br_r_occ + (bo_r_fire ? 4'd1 : 4'd0) - (bi_r_fire ? 4'd1 : 4'd0);

    br_b_res <= br_b_res + (bi_aw_fire ? 3'd1 : 3'd0) - (bo_b_fire ? 3'd1 : 3'd0);
    br_b_occ <= br_b_occ + (bo_b_fire ? 3'd1 : 3'd0) - (bi_b_fire ? 3'd1 : 3'd0);

    if (bi_r_fire) br_bi_rv <= 1'b0;
    else if (!br_bi_rv && br_r_occ != 0 && (br_want_r || br_bi_r_wait == {Q})) br_bi_rv <= 1'b1;
    br_bi_r_wait <= (!br_bi_rv && br_r_occ != 0) ? (br_bi_r_wait + 2'd1) : 2'd0;

    if (bi_b_fire) br_bi_bv <= 1'b0;
    else if (!br_bi_bv && br_b_occ != 0 && (br_want_b || br_bi_b_wait == {Q})) br_bi_bv <= 1'b1;
    br_bi_b_wait <= (!br_bi_bv && br_b_occ != 0) ? (br_bi_b_wait + 2'd1) : 2'd0;
  end
end

// ---------------------------------------------------------------------------
// Memory target environment (mem): up to 2 open reads and 2 open writes,
// obeying F3 and F4.
// ---------------------------------------------------------------------------
(* anyseq *) wire mem_want_ar, mem_want_aw, mem_want_w, mem_want_rv, mem_want_bv;
(* anyseq *) wire mem_pick;
reg [1:0] mem_open = 0;
reg [{mem_idw - 1}:0] mem_rid [0:1];
reg [3:0] mem_left [0:1];
reg [1:0] mem_born [0:1];
reg [1:0] mem_passed [0:1];
reg [1:0] mem_clock = 0;
reg mem_rv = 0, mem_bv = 0, mem_cur = 0;
reg [1:0] mem_rv_wait = 0, mem_bv_wait = 0, mem_ar_wait = 0, mem_aw_wait = 0, mem_w_wait = 0;
reg [{mem_idw - 1}:0] mem_awq [0:2];
reg [{mem_idw - 1}:0] mem_bidq [0:2];
reg [{mem_idw - 1}:0] mem_bid_head = 0;
reg [2:0] mem_aw_n = 0, mem_b_n = 0;

integer mem_ix;
initial begin
  for (mem_ix = 0; mem_ix < 2; mem_ix = mem_ix + 1) begin
    mem_rid[mem_ix] = 0; mem_left[mem_ix] = 0; mem_born[mem_ix] = 0; mem_passed[mem_ix] = 0;
  end
  for (mem_ix = 0; mem_ix < 3; mem_ix = mem_ix + 1) begin
    mem_awq[mem_ix] = 0; mem_bidq[mem_ix] = 0;
  end
end

wire mem_room = ~&mem_open;
wire mem_free = !mem_open[0] ? 1'b0 : 1'b1;
reg [1:0] mem_may;
always @* begin
  mem_may = mem_open;
  if (mem_open[0] && mem_open[1] && mem_rid[0] == mem_rid[1]) begin
    if (mem_born[0] < mem_born[1]) mem_may[1] = 1'b0;
    else mem_may[0] = 1'b0;
  end
end

assign nl_t_mem_arready = mem_room && (mem_want_ar || mem_ar_wait == {P});
assign nl_t_mem_awready = (mem_aw_n < 3) && (mem_want_aw || mem_aw_wait == {P});
assign nl_t_mem_wready  = (mem_aw_n != 0) && (mem_want_w || mem_w_wait == {P});
assign nl_t_mem_rvalid  = mem_rv;
assign nl_t_mem_rid     = mem_rid[mem_cur];
assign nl_t_mem_rlast   = (mem_left[mem_cur] == 0);
assign nl_t_mem_rresp   = 2'd0;
assign nl_t_mem_rdata   = 32'd0;
assign nl_t_mem_bvalid  = mem_bv;
assign nl_t_mem_bid     = mem_bid_head;
assign nl_t_mem_bresp   = 2'd0;

wire mem_ar_take = nl_t_mem_arvalid && nl_t_mem_arready;
wire mem_r_done  = mem_rv && nl_t_mem_rready;
wire mem_new_pick = (!mem_rv || mem_r_done) && (mem_want_rv || mem_rv_wait == {Q});

always @* if (reset_n && mem_new_pick && |mem_may) assume (mem_may[mem_pick]);
always @* if (reset_n && mem_new_pick) begin
  assume (!(mem_may[0] && mem_passed[0] >= {PICKS}) || mem_pick == 1'b0);
  assume (!(mem_may[1] && mem_passed[1] >= {PICKS}) || mem_pick == 1'b1);
end

always @(posedge clk_main) begin
  if (!reset_n) begin
    mem_open <= 0; mem_rv <= 0; mem_bv <= 0; mem_aw_n <= 0; mem_b_n <= 0; mem_clock <= 0;
    mem_rv_wait <= 0; mem_bv_wait <= 0; mem_ar_wait <= 0; mem_aw_wait <= 0; mem_w_wait <= 0;
  end else begin
    if (mem_ar_take) begin
      mem_open[mem_free] <= 1'b1;
      mem_rid[mem_free]  <= nl_t_mem_arid;
      mem_left[mem_free] <= nl_t_mem_arlen;
      mem_born[mem_free] <= mem_clock;
      mem_clock <= mem_clock + 2'd1;
    end
    if (mem_r_done) begin
      mem_rv <= 1'b0;
      if (mem_left[mem_cur] == 0) mem_open[mem_cur] <= 1'b0;
      else mem_left[mem_cur] <= mem_left[mem_cur] - 4'd1;
    end
    if (mem_new_pick && mem_may[mem_pick] && !(mem_r_done && mem_pick == mem_cur && mem_left[mem_cur] == 0)) begin
      mem_rv <= 1'b1;
      mem_cur <= mem_pick;
      if (mem_may[0] && mem_pick != 1'b0) mem_passed[0] <= mem_passed[0] + 2'd1;
      if (mem_may[1] && mem_pick != 1'b1) mem_passed[1] <= mem_passed[1] + 2'd1;
      mem_passed[mem_pick] <= 2'd0;
    end
    mem_rv_wait <= (|mem_open && !mem_rv) ? (mem_rv_wait == {Q} ? 2'd{Q} : mem_rv_wait + 2'd1) : 2'd0;
    mem_ar_wait <= (nl_t_mem_arvalid && !nl_t_mem_arready && mem_room) ? mem_ar_wait + 2'd1 : 2'd0;
    mem_aw_wait <= (nl_t_mem_awvalid && !nl_t_mem_awready && mem_aw_n < 3) ? mem_aw_wait + 2'd1 : 2'd0;
    mem_w_wait  <= (nl_t_mem_wvalid && !nl_t_mem_wready && mem_aw_n != 0) ? mem_w_wait + 2'd1 : 2'd0;

    if (nl_t_mem_awvalid && nl_t_mem_awready) begin
      mem_awq[0] <= nl_t_mem_awid;
      mem_awq[1] <= mem_awq[0];
      mem_awq[2] <= mem_awq[1];
    end
    mem_aw_n <= mem_aw_n + (nl_t_mem_awvalid && nl_t_mem_awready) - (nl_t_mem_wvalid && nl_t_mem_wready && nl_t_mem_wlast);
    if (nl_t_mem_wvalid && nl_t_mem_wready && nl_t_mem_wlast) begin
      mem_bidq[0] <= mem_awq[mem_aw_n - 1];
      mem_bidq[1] <= mem_bidq[0];
      mem_bidq[2] <= mem_bidq[1];
    end
    mem_b_n <= mem_b_n + (nl_t_mem_wvalid && nl_t_mem_wready && nl_t_mem_wlast) - (mem_bv && nl_t_mem_bready);
    if (mem_bv && nl_t_mem_bready) mem_bv <= 1'b0;
    else if (!mem_bv && mem_b_n != 0 && (mem_want_bv || mem_bv_wait == {Q})) begin
      mem_bv <= 1'b1;
      mem_bid_head <= mem_bidq[mem_b_n - 1];
    end
    mem_bv_wait <= (mem_b_n != 0 && !mem_bv) ? mem_bv_wait + 2'd1 : 2'd0;
  end
end

// ---------------------------------------------------------------------------
// Bounded progress monitor: while any request is open, some handshake fires
// within {bound} cycles.
// ---------------------------------------------------------------------------
wire any_fire = {' || '.join(fire_terms)};
reg [3:0] cpu_open = 0, bo_open = 0;
always @(posedge clk_main) if (reset_n) begin
  cpu_open <= cpu_open + (nl_i_cpu_arvalid && nl_i_cpu_arready) + (nl_i_cpu_awvalid && nl_i_cpu_awready)
              - (nl_i_cpu_rvalid && nl_i_cpu_rready && nl_i_cpu_rlast) - (nl_i_cpu_bvalid && nl_i_cpu_bready);
  bo_open  <= bo_open + bo_ar_fire + bo_aw_fire
              - (bo_r_fire && nl_i_bridge_out_rlast) - bo_b_fire;
end
wire pending = (cpu_open != 0) || (bo_open != 0);

reg [{quiet_bits - 1}:0] quiet = 0;
always @(posedge clk_main)
  quiet <= (!reset_n || any_fire || !pending) ? 0 : (quiet < {bound} ? quiet + 1 : quiet);
always @* if (reset_n) PROGRESS: assert (quiet < {bound});
{cover_block}
endmodule
"""


def run_sby_case(name, design_text, mapping, work_root, mode, depth, bound, defines, want, limit):
    work = work_root / name
    work.mkdir(parents=True)
    (work / "design.v").write_text(design_text, encoding="utf-8")
    top = render_harness(mapping, bound, cover_mode=(mode == "cover"))
    (work / "top.sv").write_text("".join(f"`define {d}\n" for d in defines) + top, encoding="utf-8")

    engine = "smtbmc --unroll z3" if mode == "cover" else "abc bmc3"
    options = "aigsmt z3\n" if mode == "bmc" else ""
    prep = "prep -top nl_bridge_live" + (" -flatten\nopt_clean -purge" if mode == "cover" else "")
    (work / "task.sby").write_text(
        f"[options]\nmode {mode}\ndepth {depth}\n{options}\n"
        f"[engines]\n{engine}\n\n"
        f"[script]\nread_verilog -formal design.v\nread -formal top.sv\n{prep}\n\n"
        "[files]\ndesign.v\ntop.sv\n",
        encoding="utf-8",
    )
    t0 = time.monotonic()
    r = subprocess.run(["sby", "task.sby"], cwd=work, capture_output=True, text=True, timeout=limit)
    took = time.monotonic() - t0
    log = r.stdout + r.stderr
    (work / "sby.log").write_text(log, encoding="utf-8")
    got = "pass" if r.returncode == 0 else "fail" if r.returncode == 2 else f"error{r.returncode}"

    if mode == "cover" and want == "pass" and got == "pass":
        labels = {"nl_bridge_live." + m for m in re.findall(r"\b(\w+):\s*cover\s*\(", top)}
        reached = cover_locations(r.stdout, True)
        if not labels or reached != labels:
            got = f"missing_cover({sorted(labels - reached)})"
    if want == "fail" and got == "fail":
        if "Assert failed in nl_bridge_live: top.sv" not in log and "PROGRESS" not in log:
            got = "unrelated_failure"

    print(f"FORMAL {name}: want={want} got={got} depth={depth} {took:.1f}s", flush=True)
    if got != want:
        raise AssertionError(f"{name}: expected {want}, got {got}\n{log[-1200:]}")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--cli", type=Path, required=True)
    ap.add_argument("--work", type=Path, required=True)
    ap.add_argument("--only", default="")
    ap.add_argument("--bound", type=int, default=10)
    ap.add_argument("--depth", type=int, default=30)
    ap.add_argument("--limit", type=int, default=600)
    args = ap.parse_args()

    run_root = args.work.resolve() / f"run-{time.time_ns()}"
    run_root.mkdir(parents=True, exist_ok=True)

    # Coupling checks on the declared network (buffered accepted, unbuffered rejected).
    buf_yaml = run_root / "buffered.yaml"
    unbuf_yaml = run_root / "unbuffered.yaml"
    plain_yaml = run_root / "plain.yaml"
    buf_yaml.write_text(json.dumps(bridge_definition(True, True), indent=2) + "\n", encoding="utf-8")
    unbuf_yaml.write_text(json.dumps(bridge_definition(True, False), indent=2) + "\n", encoding="utf-8")
    plain_yaml.write_text(json.dumps(bridge_definition(False, False), indent=2) + "\n", encoding="utf-8")

    r_buf = subprocess.run([str(args.cli), "validate", str(buf_yaml)], capture_output=True, text=True, timeout=60)
    if r_buf.returncode != 0:
        raise AssertionError(f"Buffered bridge definition was rejected:\n{r_buf.stderr}")
    r_unbuf = subprocess.run([str(args.cli), "validate", str(unbuf_yaml)], capture_output=True, text=True, timeout=60)
    if r_unbuf.returncode == 0 or "NCL_COMPONENT_WAIT_CYCLE" not in r_unbuf.stderr:
        raise AssertionError(f"Unbuffered bridge definition was not rejected with NCL_COMPONENT_WAIT_CYCLE:\n{r_unbuf.stderr}")

    gen = run_root / "gen"
    subprocess.run([str(args.cli), "generate", str(plain_yaml), "--out-dir", str(gen)],
                   check=True, capture_output=True, text=True, timeout=60)
    mapping = json.loads(next(gen.glob("*.map.json")).read_text(encoding="utf-8"))
    design = (gen / f"{mapping['module']}.v").read_text(encoding="utf-8")
    for cell in sorted(gen.glob("nocloom_*.v")):
        if cell.name != f"{mapping['module']}.v":
            design += "\n" + cell.read_text(encoding="utf-8")

    cases = [
        ("buffered_bmc", "bmc", args.depth, [], "pass"),
        ("buffered_cover", "cover", args.depth, [], "pass"),
        ("no_reservation_cex", "bmc", args.depth, ["NO_RESERVATION"], "fail"),
    ]
    for name, mode, depth, defines, want in cases:
        if args.only and not re.search(args.only, name):
            continue
        run_sby_case(name, design, mapping, run_root, mode, depth, args.bound, defines, want, args.limit)

    print("COMPONENT_WAIT_FORMAL OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
