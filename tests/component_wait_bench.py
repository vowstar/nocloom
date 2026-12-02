#!/usr/bin/env python3
"""Exercise declared external component waits in RTL simulation and check view coupling."""

import argparse
import json
from pathlib import Path
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import sim_engine  # noqa: E402
from sim_engine import Simulation, generated_rtl  # noqa: E402


def base_definition(name, topology, external_components=None):
    cfg = {
        "schema_version": 10,
        "name": name,
        "address_width": 32,
        "clock_gating": False,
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
                "id_width": 2,
                "len_width": 8,
                "max_outstanding": 4,
            },
            {
                "name": "bridge_out",
                "clock_domain": "main",
                "protocol": "axi4",
                "data_width": 32,
                "id_width": 2,
                "len_width": 8,
                "max_outstanding": 4,
            },
        ],
        "targets": [
            {
                "name": "bridge_in",
                "clock_domain": "main",
                "protocol": "axi4",
                "data_width": 32,
                "id_width": 4,
                "len_width": 8,
                "attributes": "amba",
                "max_outstanding": 4,
                "mappings": [{"base": "0x10000", "size": "0x10000"}],
            },
            {
                "name": "mem",
                "clock_domain": "main",
                "protocol": "axi4",
                "data_width": 32,
                "id_width": 4,
                "len_width": 8,
                "attributes": "amba",
                "max_outstanding": 4,
                "mappings": [{"base": "0x20000", "size": "0x10000"}],
            },
        ],
        "connectivity": {
            "cpu": ["bridge_in"],
            "bridge_out": ["mem"],
        },
        "topology": topology,
        "output": {"backend": "verilog", "language": "verilog_2001"},
    }
    if external_components is not None:
        cfg["external_components"] = external_components
    return cfg


def bridge_declaration(buffered):
    rsp_wait = {
        "channel": {"initiator": "bridge_out", "direction": "response"},
        "waits_for": {"target": "bridge_in", "direction": "response"},
    }
    if buffered:
        rsp_wait["buffer"] = {
            "admission": "reserve_before_request",
            "release": "after_awaited_transfer",
        }
    return [{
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


TOPOLOGY_SHARED_REQ = {
    "request": {
        "nodes": [{"name": "qa"}, {"name": "qb"}],
        "links": [{"from": "qa", "to": "qb"}],
        "entries": [
            {"endpoint": "cpu", "node": "qa"},
            {"endpoint": "bridge_out", "node": "qa"},
        ],
        "exits": [
            {"endpoint": "bridge_in", "node": "qb"},
            {"endpoint": "mem", "node": "qb"},
        ],
    },
    "response": "mirror",
}

TOPOLOGY_SEPARATE_REQ = {
    "request": {
        "nodes": [{"name": "qa"}, {"name": "qb"}, {"name": "qc"}],
        "links": [
            {"from": "qa", "to": "qb"},
            {"from": "qa", "to": "qc"},
            {"from": "qc", "to": "qb"},
        ],
        "entries": [
            {"endpoint": "cpu", "node": "qa"},
            {"endpoint": "bridge_out", "node": "qa"},
        ],
        "exits": [
            {"endpoint": "bridge_in", "node": "qb"},
            {"endpoint": "mem", "node": "qb"},
        ],
    },
    "response": {
        "nodes": [{"name": "ra"}, {"name": "rb"}, {"name": "rc"}],
        "links": [
            {"from": "ra", "to": "rb"},
            {"from": "ra", "to": "rc"},
            {"from": "rc", "to": "rb"},
        ],
        "entries": [
            {"endpoint": "bridge_in", "node": "ra"},
            {"endpoint": "mem", "node": "ra"},
        ],
        "exits": [
            {"endpoint": "cpu", "node": "rb"},
            {"endpoint": "bridge_out", "node": "rb"},
        ],
    },
    "routes": [
        {
            "initiator": "cpu",
            "target": "bridge_in",
            "request": ["qa", "qc", "qb"],
            "response": ["ra", "rc", "rb"],
        },
        {
            "initiator": "bridge_out",
            "target": "mem",
            "request": ["qa", "qb"],
            "response": ["ra", "rb"],
        },
    ],
}

TOPOLOGY_SHARED_RSP = {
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
}


CASES = [
    {
        "name": "shared_req_hang",
        "topology": TOPOLOGY_SHARED_REQ,
        "buffered": True,
        "expect_accept": False,
        "expect_complete": False,
    },
    {
        "name": "separate_req_pass",
        "topology": TOPOLOGY_SEPARATE_REQ,
        "buffered": False,
        "expect_accept": True,
        "expect_complete": True,
    },
    {
        "name": "shared_rsp_hang",
        "topology": TOPOLOGY_SHARED_RSP,
        "buffered": False,
        "expect_accept": False,
        "expect_complete": False,
    },
    {
        "name": "shared_rsp_buffered_pass",
        "topology": TOPOLOGY_SHARED_RSP,
        "buffered": True,
        "expect_accept": True,
        "expect_complete": True,
    },
]


def render_tb(module_name, ports, buffered):
    t_idw = ports["nl_t_bridge_in_awid"]
    mem_idw = ports["nl_t_mem_awid"]
    buf_flag = 1 if buffered else 0
    return f"""`timescale 1ns/1ps
module tb;
localparam integer BUFFERED = {buf_flag};
localparam integer T_IDW = {t_idw};
localparam integer MEM_IDW = {mem_idw};
localparam integer NUM_BURSTS = 2;
localparam integer BURST_BEATS = 256;
localparam integer R_BUF_CAP = 256;
localparam integer B_BUF_CAP = 8;
localparam integer WATCHDOG_LIMIT = 2000;

reg clk_main = 0;
reg reset_n = 0;
always #5 clk_main = ~clk_main;

// CPU initiator wires
reg         cpu_awvalid = 0;
wire        cpu_awready;
reg  [31:0] cpu_awaddr = 0;
reg  [7:0]  cpu_awlen = 0;
reg  [2:0]  cpu_awsize = 3'd2;
reg  [1:0]  cpu_awburst = 2'b01;
reg  [1:0]  cpu_awid = 0;

reg         cpu_wvalid = 0;
wire        cpu_wready;
reg  [31:0] cpu_wdata = 0;
reg  [3:0]  cpu_wstrb = 4'hf;
reg         cpu_wlast = 0;

wire        cpu_bvalid;
reg         cpu_bready = 0;
wire [1:0]  cpu_bid;
wire [1:0]  cpu_bresp;

reg         cpu_arvalid = 0;
wire        cpu_arready;
reg  [31:0] cpu_araddr = 0;
reg  [7:0]  cpu_arlen = 0;
reg  [2:0]  cpu_arsize = 3'd2;
reg  [1:0]  cpu_arburst = 2'b01;
reg  [1:0]  cpu_arid = 0;

wire        cpu_rvalid;
reg         cpu_rready = 0;
wire [1:0]  cpu_rid;
wire [31:0] cpu_rdata;
wire [1:0]  cpu_rresp;
wire        cpu_rlast;

// Bridge initiator wires (bridge_out)
wire        bo_awvalid;
wire        bo_awready;
wire [31:0] bo_awaddr;
wire [7:0]  bo_awlen;
wire [2:0]  bo_awsize;
wire [1:0]  bo_awburst;
wire [1:0]  bo_awid;

wire        bo_wvalid;
wire        bo_wready;
wire [31:0] bo_wdata;
wire [3:0]  bo_wstrb;
wire        bo_wlast;

wire        bo_bvalid;
wire        bo_bready;
wire [1:0]  bo_bid;
wire [1:0]  bo_bresp;

wire        bo_arvalid;
wire        bo_arready;
wire [31:0] bo_araddr;
wire [7:0]  bo_arlen;
wire [2:0]  bo_arsize;
wire [1:0]  bo_arburst;
wire [1:0]  bo_arid;

wire        bo_rvalid;
wire        bo_rready;
wire [1:0]  bo_rid;
wire [31:0] bo_rdata;
wire [1:0]  bo_rresp;
wire        bo_rlast;

// Bridge target wires (bridge_in)
wire                bi_awvalid;
wire                bi_awready;
wire [31:0]         bi_awaddr;
wire [7:0]          bi_awlen;
wire [2:0]          bi_awsize;
wire [1:0]          bi_awburst;
wire [T_IDW-1:0]    bi_awid;
wire                bi_awlock;
wire [3:0]          bi_awcache;
wire [2:0]          bi_awprot;

wire                bi_wvalid;
wire                bi_wready;
wire [31:0]         bi_wdata;
wire [3:0]          bi_wstrb;
wire                bi_wlast;

wire                bi_bvalid;
wire                bi_bready;
wire [T_IDW-1:0]    bi_bid;
wire [1:0]          bi_bresp;

wire                bi_arvalid;
wire                bi_arready;
wire [31:0]         bi_araddr;
wire [7:0]          bi_arlen;
wire [2:0]          bi_arsize;
wire [1:0]          bi_arburst;
wire [T_IDW-1:0]    bi_arid;
wire                bi_arlock;
wire [3:0]          bi_arcache;
wire [2:0]          bi_arprot;

wire                bi_rvalid;
wire                bi_rready;
wire [T_IDW-1:0]    bi_rid;
wire [31:0]         bi_rdata;
wire [1:0]          bi_rresp;
wire                bi_rlast;

// Memory target wires (mem)
wire                mem_awvalid;
wire                mem_awready;
wire [31:0]         mem_awaddr;
wire [7:0]          mem_awlen;
wire [2:0]          mem_awsize;
wire [1:0]          mem_awburst;
wire [MEM_IDW-1:0]  mem_awid;
wire                mem_awlock;
wire [3:0]          mem_awcache;
wire [2:0]          mem_awprot;

wire                mem_wvalid;
wire                mem_wready;
wire [31:0]         mem_wdata;
wire [3:0]          mem_wstrb;
wire                mem_wlast;

wire                mem_bvalid;
wire                mem_bready;
wire [MEM_IDW-1:0]  mem_bid;
wire [1:0]          mem_bresp;

wire                mem_arvalid;
wire                mem_arready;
wire [31:0]         mem_araddr;
wire [7:0]          mem_arlen;
wire [2:0]          mem_arsize;
wire [1:0]          mem_arburst;
wire [MEM_IDW-1:0]  mem_arid;
wire                mem_arlock;
wire [3:0]          mem_arcache;
wire [2:0]          mem_arprot;

wire                mem_rvalid;
wire                mem_rready;
wire [MEM_IDW-1:0]  mem_rid;
wire [31:0]         mem_rdata;
wire [1:0]          mem_rresp;
wire                mem_rlast;

{module_name} u_dut (
  .clk_main(clk_main),
  .reset_n(reset_n),
  .test(1'b0),

  .nl_i_cpu_awvalid(cpu_awvalid),
  .nl_i_cpu_awready(cpu_awready),
  .nl_i_cpu_awaddr(cpu_awaddr),
  .nl_i_cpu_awlen(cpu_awlen),
  .nl_i_cpu_awsize(cpu_awsize),
  .nl_i_cpu_awburst(cpu_awburst),
  .nl_i_cpu_awid(cpu_awid),
  .nl_i_cpu_awlock(1'b0),
  .nl_i_cpu_awcache(4'd3),
  .nl_i_cpu_awprot(3'd0),
  .nl_i_cpu_wvalid(cpu_wvalid),
  .nl_i_cpu_wready(cpu_wready),
  .nl_i_cpu_wdata(cpu_wdata),
  .nl_i_cpu_wstrb(cpu_wstrb),
  .nl_i_cpu_wlast(cpu_wlast),
  .nl_i_cpu_bvalid(cpu_bvalid),
  .nl_i_cpu_bready(cpu_bready),
  .nl_i_cpu_bid(cpu_bid),
  .nl_i_cpu_bresp(cpu_bresp),
  .nl_i_cpu_arvalid(cpu_arvalid),
  .nl_i_cpu_arready(cpu_arready),
  .nl_i_cpu_araddr(cpu_araddr),
  .nl_i_cpu_arlen(cpu_arlen),
  .nl_i_cpu_arsize(cpu_arsize),
  .nl_i_cpu_arburst(cpu_arburst),
  .nl_i_cpu_arid(cpu_arid),
  .nl_i_cpu_arlock(1'b0),
  .nl_i_cpu_arcache(4'd3),
  .nl_i_cpu_arprot(3'd0),
  .nl_i_cpu_rvalid(cpu_rvalid),
  .nl_i_cpu_rready(cpu_rready),
  .nl_i_cpu_rid(cpu_rid),
  .nl_i_cpu_rdata(cpu_rdata),
  .nl_i_cpu_rresp(cpu_rresp),
  .nl_i_cpu_rlast(cpu_rlast),

  .nl_i_bridge_out_awvalid(bo_awvalid),
  .nl_i_bridge_out_awready(bo_awready),
  .nl_i_bridge_out_awaddr(bo_awaddr),
  .nl_i_bridge_out_awlen(bo_awlen),
  .nl_i_bridge_out_awsize(bo_awsize),
  .nl_i_bridge_out_awburst(bo_awburst),
  .nl_i_bridge_out_awid(bo_awid),
  .nl_i_bridge_out_awlock(1'b0),
  .nl_i_bridge_out_awcache(4'd3),
  .nl_i_bridge_out_awprot(3'd0),
  .nl_i_bridge_out_wvalid(bo_wvalid),
  .nl_i_bridge_out_wready(bo_wready),
  .nl_i_bridge_out_wdata(bo_wdata),
  .nl_i_bridge_out_wstrb(bo_wstrb),
  .nl_i_bridge_out_wlast(bo_wlast),
  .nl_i_bridge_out_bvalid(bo_bvalid),
  .nl_i_bridge_out_bready(bo_bready),
  .nl_i_bridge_out_bid(bo_bid),
  .nl_i_bridge_out_bresp(bo_bresp),
  .nl_i_bridge_out_arvalid(bo_arvalid),
  .nl_i_bridge_out_arready(bo_arready),
  .nl_i_bridge_out_araddr(bo_araddr),
  .nl_i_bridge_out_arlen(bo_arlen),
  .nl_i_bridge_out_arsize(bo_arsize),
  .nl_i_bridge_out_arburst(bo_arburst),
  .nl_i_bridge_out_arid(bo_arid),
  .nl_i_bridge_out_arlock(1'b0),
  .nl_i_bridge_out_arcache(4'd3),
  .nl_i_bridge_out_arprot(3'd0),
  .nl_i_bridge_out_rvalid(bo_rvalid),
  .nl_i_bridge_out_rready(bo_rready),
  .nl_i_bridge_out_rid(bo_rid),
  .nl_i_bridge_out_rdata(bo_rdata),
  .nl_i_bridge_out_rresp(bo_rresp),
  .nl_i_bridge_out_rlast(bo_rlast),

  .nl_t_bridge_in_awvalid(bi_awvalid),
  .nl_t_bridge_in_awready(bi_awready),
  .nl_t_bridge_in_awaddr(bi_awaddr),
  .nl_t_bridge_in_awlen(bi_awlen),
  .nl_t_bridge_in_awsize(bi_awsize),
  .nl_t_bridge_in_awburst(bi_awburst),
  .nl_t_bridge_in_awid(bi_awid),
  .nl_t_bridge_in_awlock(bi_awlock),
  .nl_t_bridge_in_awcache(bi_awcache),
  .nl_t_bridge_in_awprot(bi_awprot),
  .nl_t_bridge_in_wvalid(bi_wvalid),
  .nl_t_bridge_in_wready(bi_wready),
  .nl_t_bridge_in_wdata(bi_wdata),
  .nl_t_bridge_in_wstrb(bi_wstrb),
  .nl_t_bridge_in_wlast(bi_wlast),
  .nl_t_bridge_in_bvalid(bi_bvalid),
  .nl_t_bridge_in_bready(bi_bready),
  .nl_t_bridge_in_bid(bi_bid),
  .nl_t_bridge_in_bresp(bi_bresp),
  .nl_t_bridge_in_arvalid(bi_arvalid),
  .nl_t_bridge_in_arready(bi_arready),
  .nl_t_bridge_in_araddr(bi_araddr),
  .nl_t_bridge_in_arlen(bi_arlen),
  .nl_t_bridge_in_arsize(bi_arsize),
  .nl_t_bridge_in_arburst(bi_arburst),
  .nl_t_bridge_in_arid(bi_arid),
  .nl_t_bridge_in_arlock(bi_arlock),
  .nl_t_bridge_in_arcache(bi_arcache),
  .nl_t_bridge_in_arprot(bi_arprot),
  .nl_t_bridge_in_rvalid(bi_rvalid),
  .nl_t_bridge_in_rready(bi_rready),
  .nl_t_bridge_in_rid(bi_rid),
  .nl_t_bridge_in_rdata(bi_rdata),
  .nl_t_bridge_in_rresp(bi_rresp),
  .nl_t_bridge_in_rlast(bi_rlast),

  .nl_t_mem_awvalid(mem_awvalid),
  .nl_t_mem_awready(mem_awready),
  .nl_t_mem_awaddr(mem_awaddr),
  .nl_t_mem_awlen(mem_awlen),
  .nl_t_mem_awsize(mem_awsize),
  .nl_t_mem_awburst(mem_awburst),
  .nl_t_mem_awid(mem_awid),
  .nl_t_mem_awlock(mem_awlock),
  .nl_t_mem_awcache(mem_awcache),
  .nl_t_mem_awprot(mem_awprot),
  .nl_t_mem_wvalid(mem_wvalid),
  .nl_t_mem_wready(mem_wready),
  .nl_t_mem_wdata(mem_wdata),
  .nl_t_mem_wstrb(mem_wstrb),
  .nl_t_mem_wlast(mem_wlast),
  .nl_t_mem_bvalid(mem_bvalid),
  .nl_t_mem_bready(mem_bready),
  .nl_t_mem_bid(mem_bid),
  .nl_t_mem_bresp(mem_bresp),
  .nl_t_mem_arvalid(mem_arvalid),
  .nl_t_mem_arready(mem_arready),
  .nl_t_mem_araddr(mem_araddr),
  .nl_t_mem_arlen(mem_arlen),
  .nl_t_mem_arsize(mem_arsize),
  .nl_t_mem_arburst(mem_arburst),
  .nl_t_mem_arid(mem_arid),
  .nl_t_mem_arlock(mem_arlock),
  .nl_t_mem_arcache(mem_arcache),
  .nl_t_mem_arprot(mem_arprot),
  .nl_t_mem_rvalid(mem_rvalid),
  .nl_t_mem_rready(mem_rready),
  .nl_t_mem_rid(mem_rid),
  .nl_t_mem_rdata(mem_rdata),
  .nl_t_mem_rresp(mem_rresp),
  .nl_t_mem_rlast(mem_rlast)
);

// Deterministic LFSR for random RREADY/BREADY stalls and 1..8 cycle target delays.
reg [15:0] lfsr = 16'hACE1;
always @(posedge clk_main) begin
  if (!reset_n) lfsr <= 16'hACE1;
  else lfsr <= {{lfsr[14:0], lfsr[15] ^ lfsr[13] ^ lfsr[12] ^ lfsr[10]}};
end

function [31:0] beat_pattern;
  input integer burst;
  input integer beat;
  begin
    beat_pattern = 32'hA500_0000 ^ (burst << 12) ^ beat;
  end
endfunction

// ---------------------------------------------------------------------------
// Bridge model: keeps Wait 1 (bridge_in.req waits for bridge_out.req), and
// Wait 2 (bridge_out.rsp waits for bridge_in.rsp when BUFFERED==0, or uses a
// reserving response buffer of R_BUF_CAP beats and B_BUF_CAP entries when
// BUFFERED==1).
// ---------------------------------------------------------------------------
reg        br_aw_v = 0;
reg [31:0] br_aw_addr = 0;
reg [7:0]  br_aw_len = 0;
reg [2:0]  br_aw_size = 0;
reg [1:0]  br_aw_burst = 0;
reg [3:0]  br_aw_open = 0;

reg        br_w_v = 0;
reg [31:0] br_w_data = 0;
reg [3:0]  br_w_strb = 0;
reg        br_w_last = 0;

reg        br_ar_v = 0;
reg [31:0] br_ar_addr = 0;
reg [7:0]  br_ar_len = 0;
reg [2:0]  br_ar_size = 0;
reg [1:0]  br_ar_burst = 0;

reg [T_IDW-1:0] br_bid_fifo [0:7];
reg [2:0] br_bid_head = 0, br_bid_tail = 0;
reg [3:0] br_bid_cnt = 0;

reg [T_IDW-1:0] br_rid_fifo [0:7];
reg [2:0] br_rid_head = 0, br_rid_tail = 0;
reg [3:0] br_rid_cnt = 0;

// Unbuffered response holding registers
reg        br_b_hold_v = 0;
reg [1:0]  br_b_hold_resp = 0;
reg        br_r_hold_v = 0;
reg [31:0] br_r_hold_data = 0;
reg [1:0]  br_r_hold_resp = 0;
reg        br_r_hold_last = 0;

// Buffered response FIFOs and reservation counters
reg [1:0]  br_bfifo_resp [0:B_BUF_CAP-1];
reg [2:0]  br_bfifo_head = 0, br_bfifo_tail = 0;
reg [3:0]  br_b_occ = 0, br_b_res = 0;

reg [31:0] br_rfifo_data [0:R_BUF_CAP-1];
reg [1:0]  br_rfifo_resp [0:R_BUF_CAP-1];
reg        br_rfifo_last [0:R_BUF_CAP-1];
reg [7:0]  br_rfifo_head = 0, br_rfifo_tail = 0;
reg [9:0]  br_r_occ = 0, br_r_res = 0;

wire [9:0] bi_ar_beats = {{2'b0, bi_arlen}} + 10'd1;
wire br_b_room = (BUFFERED == 0) ? 1'b1 : ((br_b_res + br_b_occ + 4'd1) <= B_BUF_CAP);
wire br_r_room = (BUFFERED == 0) ? 1'b1 : (bi_arvalid && ((br_r_res + br_r_occ + bi_ar_beats) <= R_BUF_CAP));

assign bi_awready = reset_n && !br_aw_v && (br_bid_cnt < 4'd8) && br_b_room;
assign bi_wready  = reset_n && !br_w_v;
assign bi_arready = reset_n && !br_ar_v && (br_rid_cnt < 4'd8) && br_r_room;

assign bo_awvalid = br_aw_v;
assign bo_awaddr  = 32'h0002_0000 | (br_aw_addr & 32'h0000_ffff);
assign bo_awlen   = br_aw_len;
assign bo_awsize  = br_aw_size;
assign bo_awburst = br_aw_burst;
assign bo_awid    = 2'd0;

assign bo_wvalid  = br_w_v && (br_aw_open != 0);
assign bo_wdata   = br_w_data;
assign bo_wstrb   = br_w_strb;
assign bo_wlast   = br_w_last;

assign bo_arvalid = br_ar_v;
assign bo_araddr  = 32'h0002_0000 | (br_ar_addr & 32'h0000_ffff);
assign bo_arlen   = br_ar_len;
assign bo_arsize  = br_ar_size;
assign bo_arburst = br_ar_burst;
assign bo_arid    = 2'd0;

assign bo_bready = reset_n && ((BUFFERED != 0) ? (br_b_occ < B_BUF_CAP) : !br_b_hold_v);
assign bo_rready = reset_n && ((BUFFERED != 0) ? (br_r_occ < R_BUF_CAP) : !br_r_hold_v);

assign bi_bvalid = (BUFFERED != 0) ? (br_b_occ != 0) : br_b_hold_v;
assign bi_bid    = br_bid_fifo[br_bid_head];
assign bi_bresp  = (BUFFERED != 0) ? br_bfifo_resp[br_bfifo_head] : br_b_hold_resp;

assign bi_rvalid = (BUFFERED != 0) ? (br_r_occ != 0) : br_r_hold_v;
assign bi_rid    = br_rid_fifo[br_rid_head];
assign bi_rdata  = (BUFFERED != 0) ? br_rfifo_data[br_rfifo_head] : br_r_hold_data;
assign bi_rresp  = (BUFFERED != 0) ? br_rfifo_resp[br_rfifo_head] : br_r_hold_resp;
assign bi_rlast  = (BUFFERED != 0) ? br_rfifo_last[br_rfifo_head] : br_r_hold_last;

wire bi_aw_fire = bi_awvalid && bi_awready;
wire bo_aw_fire = bo_awvalid && bo_awready;
wire bi_w_fire  = bi_wvalid && bi_wready;
wire bo_w_fire  = bo_wvalid && bo_wready;
wire bi_ar_fire = bi_arvalid && bi_arready;
wire bo_ar_fire = bo_arvalid && bo_arready;
wire bo_b_fire  = bo_bvalid && bo_bready;
wire bi_b_fire  = bi_bvalid && bi_bready;
wire bo_r_fire  = bo_rvalid && bo_rready;
wire bi_r_fire  = bi_rvalid && bi_rready;

always @(posedge clk_main) begin
  if (!reset_n) begin
    br_aw_v <= 0; br_aw_open <= 0;
    br_w_v <= 0; br_ar_v <= 0;
    br_bid_head <= 0; br_bid_tail <= 0; br_bid_cnt <= 0;
    br_rid_head <= 0; br_rid_tail <= 0; br_rid_cnt <= 0;
    br_b_hold_v <= 0; br_r_hold_v <= 0;
    br_bfifo_head <= 0; br_bfifo_tail <= 0; br_b_occ <= 0; br_b_res <= 0;
    br_rfifo_head <= 0; br_rfifo_tail <= 0; br_r_occ <= 0; br_r_res <= 0;
  end else begin
    if (BUFFERED != 0) begin
      if (bo_rvalid && !bo_rready) begin
        $display("ASSERT_FAIL: buffered bridge stalled bridge_out R channel");
        $finish;
      end
      if (bo_bvalid && !bo_bready) begin
        $display("ASSERT_FAIL: buffered bridge stalled bridge_out B channel");
        $finish;
      end
    end

    if (bi_aw_fire) begin
      br_aw_v <= 1'b1;
      br_aw_addr <= bi_awaddr;
      br_aw_len <= bi_awlen;
      br_aw_size <= bi_awsize;
      br_aw_burst <= bi_awburst;
      br_bid_fifo[br_bid_tail] <= bi_awid;
      br_bid_tail <= br_bid_tail + 3'd1;
    end else if (bo_aw_fire) begin
      br_aw_v <= 1'b0;
    end
    br_aw_open <= br_aw_open + (bo_aw_fire ? 4'd1 : 4'd0) - ((bo_w_fire && bo_wlast) ? 4'd1 : 4'd0);

    if (bi_w_fire) begin
      br_w_v <= 1'b1;
      br_w_data <= bi_wdata;
      br_w_strb <= bi_wstrb;
      br_w_last <= bi_wlast;
    end else if (bo_w_fire) begin
      br_w_v <= 1'b0;
    end

    if (bi_ar_fire) begin
      br_ar_v <= 1'b1;
      br_ar_addr <= bi_araddr;
      br_ar_len <= bi_arlen;
      br_ar_size <= bi_arsize;
      br_ar_burst <= bi_arburst;
      br_rid_fifo[br_rid_tail] <= bi_arid;
      br_rid_tail <= br_rid_tail + 3'd1;
    end else if (bo_ar_fire) begin
      br_ar_v <= 1'b0;
    end

    if (bi_b_fire) br_bid_head <= br_bid_head + 3'd1;
    br_bid_cnt <= br_bid_cnt + (bi_aw_fire ? 4'd1 : 4'd0) - (bi_b_fire ? 4'd1 : 4'd0);

    if (bi_r_fire && bi_rlast) br_rid_head <= br_rid_head + 3'd1;
    br_rid_cnt <= br_rid_cnt + (bi_ar_fire ? 4'd1 : 4'd0) - ((bi_r_fire && bi_rlast) ? 4'd1 : 4'd0);

    if (BUFFERED == 0) begin
      if (bo_b_fire) begin
        br_b_hold_v <= 1'b1;
        br_b_hold_resp <= bo_bresp;
      end else if (bi_b_fire) begin
        br_b_hold_v <= 1'b0;
      end
      if (bo_r_fire) begin
        br_r_hold_v <= 1'b1;
        br_r_hold_data <= bo_rdata;
        br_r_hold_resp <= bo_rresp;
        br_r_hold_last <= bo_rlast;
      end else if (bi_r_fire) begin
        br_r_hold_v <= 1'b0;
      end
    end else begin
      if (bo_b_fire) begin
        br_bfifo_resp[br_bfifo_tail] <= bo_bresp;
        br_bfifo_tail <= br_bfifo_tail + 3'd1;
      end
      if (bi_b_fire) br_bfifo_head <= br_bfifo_head + 3'd1;
      br_b_res <= br_b_res + (bi_aw_fire ? 4'd1 : 4'd0) - (bo_b_fire ? 4'd1 : 4'd0);
      br_b_occ <= br_b_occ + (bo_b_fire ? 4'd1 : 4'd0) - (bi_b_fire ? 4'd1 : 4'd0);

      if (bo_r_fire) begin
        br_rfifo_data[br_rfifo_tail] <= bo_rdata;
        br_rfifo_resp[br_rfifo_tail] <= bo_rresp;
        br_rfifo_last[br_rfifo_tail] <= bo_rlast;
        br_rfifo_tail <= br_rfifo_tail + 8'd1;
      end
      if (bi_r_fire) br_rfifo_head <= br_rfifo_head + 8'd1;
      br_r_res <= br_r_res + (bi_ar_fire ? bi_ar_beats : 10'd0) - (bo_r_fire ? 10'd1 : 10'd0);
      br_r_occ <= br_r_occ + (bo_r_fire ? 10'd1 : 10'd0) - (bi_r_fire ? 10'd1 : 10'd0);
    end
  end
end

// ---------------------------------------------------------------------------
// Memory target model (mem): answers writes and reads after 1..8 cycles.
// ---------------------------------------------------------------------------
reg [31:0] mem_ram [0:1023];
integer init_i;
initial for (init_i = 0; init_i < 1024; init_i = init_i + 1) mem_ram[init_i] = 32'd0;

reg [31:0]          mw_addr_q [0:7];
reg [MEM_IDW-1:0]   mw_id_q   [0:7];
reg [2:0]           mw_head = 0, mw_tail = 0;
reg [3:0]           mw_cnt = 0;
reg [9:0]           mw_beat_idx = 0;

reg [MEM_IDW-1:0]   mb_id_q [0:7];
reg [3:0]           mb_delay_q [0:7];
reg [2:0]           mb_head = 0, mb_tail = 0;
reg [3:0]           mb_cnt = 0;

reg [31:0]          mr_addr_q [0:7];
reg [7:0]           mr_len_q  [0:7];
reg [MEM_IDW-1:0]   mr_id_q   [0:7];
reg [3:0]           mr_delay_q [0:7];
reg [2:0]           mr_head = 0, mr_tail = 0;
reg [3:0]           mr_cnt = 0;
reg [9:0]           mr_beat_idx = 0;

assign mem_awready = reset_n && (mw_cnt < 4'd6) && (mb_cnt < 4'd6);
assign mem_wready  = reset_n && (mw_cnt != 0);
assign mem_bvalid  = reset_n && (mb_cnt != 0) && (mb_delay_q[mb_head] == 0);
assign mem_bid     = mb_id_q[mb_head];
assign mem_bresp   = 2'b00;

assign mem_arready = reset_n && (mr_cnt < 4'd6);
assign mem_rvalid  = reset_n && (mr_cnt != 0) && (mr_delay_q[mr_head] == 0);
assign mem_rid     = mr_id_q[mr_head];
assign mem_rdata   = mem_ram[(mr_addr_q[mr_head][11:2] + mr_beat_idx) & 10'h3ff];
assign mem_rresp   = 2'b00;
assign mem_rlast   = (mr_beat_idx == {{2'b0, mr_len_q[mr_head]}});

wire mem_aw_fire = mem_awvalid && mem_awready;
wire mem_w_fire  = mem_wvalid && mem_wready;
wire mem_b_fire  = mem_bvalid && mem_bready;
wire mem_ar_fire = mem_arvalid && mem_arready;
wire mem_r_fire  = mem_rvalid && mem_rready;

always @(posedge clk_main) begin
  if (!reset_n) begin
    mw_head <= 0; mw_tail <= 0; mw_cnt <= 0; mw_beat_idx <= 0;
    mb_head <= 0; mb_tail <= 0; mb_cnt <= 0;
    mr_head <= 0; mr_tail <= 0; mr_cnt <= 0; mr_beat_idx <= 0;
  end else begin
    if (mem_aw_fire) begin
      mw_addr_q[mw_tail] <= mem_awaddr;
      mw_id_q[mw_tail] <= mem_awid;
      mw_tail <= mw_tail + 3'd1;
    end
    if (mem_w_fire) begin
      mem_ram[(mw_addr_q[mw_head][11:2] + mw_beat_idx) & 10'h3ff] <= mem_wdata;
      if (mem_wlast) begin
        mw_head <= mw_head + 3'd1;
        mw_beat_idx <= 0;
        mb_id_q[mb_tail] <= mw_id_q[mw_head];
        mb_delay_q[mb_tail] <= 4'd1 + {{1'b0, lfsr[2:0]}};
        mb_tail <= mb_tail + 3'd1;
      end else begin
        mw_beat_idx <= mw_beat_idx + 10'd1;
      end
    end
    mw_cnt <= mw_cnt + (mem_aw_fire ? 4'd1 : 4'd0) - ((mem_w_fire && mem_wlast) ? 4'd1 : 4'd0);

    if (mb_cnt != 0 && mb_delay_q[mb_head] != 0)
      mb_delay_q[mb_head] <= mb_delay_q[mb_head] - 4'd1;
    if (mem_b_fire) mb_head <= mb_head + 3'd1;
    mb_cnt <= mb_cnt + ((mem_w_fire && mem_wlast) ? 4'd1 : 4'd0) - (mem_b_fire ? 4'd1 : 4'd0);

    if (mem_ar_fire) begin
      mr_addr_q[mr_tail] <= mem_araddr;
      mr_len_q[mr_tail] <= mem_arlen;
      mr_id_q[mr_tail] <= mem_arid;
      mr_delay_q[mr_tail] <= 4'd1 + {{1'b0, lfsr[5:3]}};
      mr_tail <= mr_tail + 3'd1;
    end
    if (mr_cnt != 0 && mr_delay_q[mr_head] != 0)
      mr_delay_q[mr_head] <= mr_delay_q[mr_head] - 4'd1;
    if (mem_r_fire) begin
      if (mem_rlast) begin
        mr_head <= mr_head + 3'd1;
        mr_beat_idx <= 0;
      end else begin
        mr_beat_idx <= mr_beat_idx + 10'd1;
      end
    end
    mr_cnt <= mr_cnt + (mem_ar_fire ? 4'd1 : 4'd0) - ((mem_r_fire && mem_rlast) ? 4'd1 : 4'd0);
  end
end

// ---------------------------------------------------------------------------
// CPU stimulus, scoreboard, and 2000-cycle watchdog.
// Sends NUM_BURSTS 256-beat writes to bridge_in, then reads them back through
// bridge_in and checks every beat. Holds RREADY and BREADY low at random.
// ---------------------------------------------------------------------------
integer wr_aw_sent = 0;
integer wr_burst_idx = 0;
integer wr_beat_idx = 0;
integer wr_b_done = 0;
integer rd_ar_sent = 0;
integer rd_burst_idx = 0;
integer rd_beat_idx = 0;
integer rd_done = 0;
integer total_beats_checked = 0;
integer open_reqs = 0;
integer quiet_cycles = 0;
integer total_cycles = 0;
integer cpu_r_stalls = 0;
integer max_r_occ = 0;

wire cpu_aw_fire = cpu_awvalid && cpu_awready;
wire cpu_w_fire  = cpu_wvalid && cpu_wready;
wire cpu_b_fire  = cpu_bvalid && cpu_bready;
wire cpu_ar_fire = cpu_arvalid && cpu_arready;
wire cpu_r_fire  = cpu_rvalid && cpu_rready;

wire any_hs = cpu_aw_fire || cpu_w_fire || cpu_b_fire || cpu_ar_fire || cpu_r_fire ||
              bo_aw_fire  || bo_w_fire  || bo_b_fire  || bo_ar_fire  || bo_r_fire  ||
              bi_aw_fire  || bi_w_fire  || bi_b_fire  || bi_ar_fire  || bi_r_fire  ||
              mem_aw_fire || mem_w_fire || mem_b_fire || mem_ar_fire || mem_r_fire;

initial begin
  reset_n = 0;
  repeat (4) @(posedge clk_main);
  reset_n = 1;
end

always @(posedge clk_main) begin
  if (!reset_n) begin
    cpu_awvalid <= 0; cpu_wvalid <= 0; cpu_arvalid <= 0;
    cpu_bready <= 0; cpu_rready <= 0;
    wr_aw_sent <= 0; wr_burst_idx <= 0; wr_beat_idx <= 0; wr_b_done <= 0;
    rd_ar_sent <= 0; rd_burst_idx <= 0; rd_beat_idx <= 0; rd_done <= 0;
    total_beats_checked <= 0; open_reqs <= 0; quiet_cycles <= 0; total_cycles <= 0;
    cpu_r_stalls <= 0; max_r_occ <= 0;
  end else begin
    total_cycles <= total_cycles + 1;
    if (cpu_rvalid && !cpu_rready) cpu_r_stalls <= cpu_r_stalls + 1;
    if (BUFFERED != 0 && br_r_occ > max_r_occ) max_r_occ <= br_r_occ;
    cpu_bready <= lfsr[0];
    cpu_rready <= lfsr[1];

    // Write address channel: issue NUM_BURSTS 256-beat writes.
    if (!cpu_awvalid && wr_aw_sent < NUM_BURSTS) begin
      cpu_awvalid <= 1'b1;
      cpu_awaddr  <= 32'h0001_0000 + (wr_aw_sent * BURST_BEATS * 4);
      cpu_awlen   <= 8'd255;
      cpu_awid    <= wr_aw_sent[1:0];
    end else if (cpu_aw_fire) begin
      if (wr_aw_sent + 1 < NUM_BURSTS) begin
        cpu_awvalid <= 1'b1;
        cpu_awaddr  <= 32'h0001_0000 + ((wr_aw_sent + 1) * BURST_BEATS * 4);
        cpu_awlen   <= 8'd255;
        cpu_awid    <= (wr_aw_sent + 1);
      end else begin
        cpu_awvalid <= 1'b0;
      end
      wr_aw_sent <= wr_aw_sent + 1;
    end

    // Write data channel: stream 256 beats per issued write.
    if (!cpu_wvalid && wr_burst_idx < wr_aw_sent) begin
      cpu_wvalid <= 1'b1;
      cpu_wdata  <= beat_pattern(wr_burst_idx, 0);
      cpu_wlast  <= 1'b0;
      wr_beat_idx <= 0;
    end else if (cpu_w_fire) begin
      if (wr_beat_idx + 1 < BURST_BEATS) begin
        cpu_wdata <= beat_pattern(wr_burst_idx, wr_beat_idx + 1);
        cpu_wlast <= (wr_beat_idx + 1 == BURST_BEATS - 1);
        wr_beat_idx <= wr_beat_idx + 1;
      end else begin
        wr_burst_idx <= wr_burst_idx + 1;
        wr_beat_idx <= 0;
        if (wr_burst_idx + 1 < wr_aw_sent) begin
          cpu_wvalid <= 1'b1;
          cpu_wdata  <= beat_pattern(wr_burst_idx + 1, 0);
          cpu_wlast  <= 1'b0;
        end else begin
          cpu_wvalid <= 1'b0;
          cpu_wlast  <= 1'b0;
        end
      end
    end

    // Write response check.
    if (cpu_b_fire) begin
      if (cpu_bresp !== 2'b00 || cpu_bid !== wr_b_done[1:0]) begin
        $display("CHECK_FAIL: B mismatch got id=%0d resp=%0d exp_id=%0d", cpu_bid, cpu_bresp, wr_b_done[1:0]);
        $finish;
      end
      wr_b_done <= wr_b_done + 1;
    end

    // Read address channel: after writes finish, issue NUM_BURSTS 256-beat reads.
    if (wr_b_done == NUM_BURSTS) begin
      if (!cpu_arvalid && rd_ar_sent < NUM_BURSTS) begin
        cpu_arvalid <= 1'b1;
        cpu_araddr  <= 32'h0001_0000 + (rd_ar_sent * BURST_BEATS * 4);
        cpu_arlen   <= 8'd255;
        cpu_arid    <= rd_ar_sent[1:0];
      end else if (cpu_ar_fire) begin
        if (rd_ar_sent + 1 < NUM_BURSTS) begin
          cpu_arvalid <= 1'b1;
          cpu_araddr  <= 32'h0001_0000 + ((rd_ar_sent + 1) * BURST_BEATS * 4);
          cpu_arlen   <= 8'd255;
          cpu_arid    <= (rd_ar_sent + 1);
        end else begin
          cpu_arvalid <= 1'b0;
        end
        rd_ar_sent <= rd_ar_sent + 1;
      end
    end

    // Read response scoreboard.
    if (cpu_r_fire) begin
      if (cpu_rresp !== 2'b00 || cpu_rid !== rd_burst_idx[1:0] ||
          cpu_rdata !== beat_pattern(rd_burst_idx, rd_beat_idx) ||
          cpu_rlast !== (rd_beat_idx == BURST_BEATS - 1)) begin
        $display("CHECK_FAIL: R mismatch burst=%0d beat=%0d got_data=%08x exp=%08x id=%0d last=%0d",
                 rd_burst_idx, rd_beat_idx, cpu_rdata, beat_pattern(rd_burst_idx, rd_beat_idx),
                 cpu_rid, cpu_rlast);
        $finish;
      end
      total_beats_checked <= total_beats_checked + 1;
      if (cpu_rlast) begin
        rd_burst_idx <= rd_burst_idx + 1;
        rd_beat_idx <= 0;
        rd_done <= rd_done + 1;
      end else begin
        rd_beat_idx <= rd_beat_idx + 1;
      end
    end

    // Open request counter & watchdog.
    open_reqs <= open_reqs + (cpu_aw_fire ? 1 : 0) + (cpu_ar_fire ? 1 : 0)
                           - (cpu_b_fire ? 1 : 0) - ((cpu_r_fire && cpu_rlast) ? 1 : 0);

    if (any_hs || open_reqs == 0) begin
      quiet_cycles <= 0;
    end else begin
      quiet_cycles <= quiet_cycles + 1;
      if (quiet_cycles + 1 >= WATCHDOG_LIMIT) begin
        $display("WATCHDOG_HANG quiet=%0d open=%0d writes=%0d reads=%0d cycles=%0d",
                 quiet_cycles + 1, open_reqs, wr_b_done, rd_done, total_cycles);
        $finish;
      end
    end

    if (wr_b_done == NUM_BURSTS && rd_done == NUM_BURSTS && open_reqs == 0) begin
      if (cpu_r_stalls == 0) begin
        $display("CHECK_FAIL: cpu RREADY never stalled an R beat");
        $finish;
      end
      if (BUFFERED != 0 && max_r_occ < 2) begin
        $display("CHECK_FAIL: buffered bridge never accumulated beats (max_r_occ=%0d)", max_r_occ);
        $finish;
      end
      $display("NOCLOOM_PASS writes=%0d reads=%0d beats=%0d stalls=%0d max_r_occ=%0d cycles=%0d",
               wr_b_done, rd_done, total_beats_checked, cpu_r_stalls, max_r_occ, total_cycles);
      $finish;
    end

    if (total_cycles > 40000) begin
      $display("CHECK_FAIL: simulation cycle limit reached writes=%0d reads=%0d open=%0d",
               wr_b_done, rd_done, open_reqs);
      $finish;
    end
  end
end
endmodule
"""


def run_case(case, args, run_root):
    name = case["name"]
    work = run_root / name
    work.mkdir(parents=True)

    decl_cfg = base_definition(name, case["topology"], bridge_declaration(case["buffered"]))
    plain_cfg = base_definition(name, case["topology"], None)

    decl_yaml = work / "with_decl.yaml"
    plain_yaml = work / "plain.yaml"
    decl_yaml.write_text(json.dumps(decl_cfg, indent=2) + "\n", encoding="utf-8")
    plain_yaml.write_text(json.dumps(plain_cfg, indent=2) + "\n", encoding="utf-8")

    # Coupling step 1: ask the generator whether the endpoint wait view accepts
    # the declared network.
    val = subprocess.run(
        [str(args.cli), "validate", str(decl_yaml)],
        capture_output=True, text=True, timeout=60,
    )
    view_accepted = (val.returncode == 0)

    # Generate RTL without external_components (declarations never alter RTL).
    plain_gen = work / "gen_plain"
    subprocess.run(
        [str(args.cli), "generate", str(plain_yaml), "--out-dir", str(plain_gen)],
        check=True, capture_output=True, text=True, timeout=60,
    )
    mapping = json.loads(next(plain_gen.glob("*.map.json")).read_text(encoding="utf-8"))
    module_name = mapping["module"]
    plain_rtl_path = plain_gen / f"{module_name}.v"

    # When accepted, also verify RTL byte identity with the declared definition
    # and check min_bytes when buffered.
    if view_accepted:
        decl_gen = work / "gen_decl"
        subprocess.run(
            [str(args.cli), "generate", str(decl_yaml), "--out-dir", str(decl_gen)],
            check=True, capture_output=True, text=True, timeout=60,
        )
        decl_rtl_path = decl_gen / f"{module_name}.v"
        if decl_rtl_path.read_bytes() != plain_rtl_path.read_bytes():
            raise AssertionError(f"{name}: RTL changed when external_components was present")
        if case["buffered"]:
            dep = json.loads((decl_gen / f"{module_name}.dependency.json").read_text(encoding="utf-8"))
            wait = dep["external_components"][0]["waits"][1]
            if wait.get("min_bytes") != 1024 or wait.get("min_write_responses") != 1:
                raise AssertionError(
                    f"{name}: expected min_bytes=1024, min_write_responses=1, "
                    f"got {wait.get('min_bytes')}, {wait.get('min_write_responses')}"
                )

    # Simulate the generated RTL with the bridge model.
    sim_work = work / "sim"
    sim_work.mkdir()
    (sim_work / "network.v").write_text(generated_rtl(plain_rtl_path), encoding="utf-8")
    ports = {p["name"]: p["width"] for p in mapping["ports"]}
    (sim_work / "tb.sv").write_text(render_tb(module_name, ports, case["buffered"]), encoding="utf-8")

    sim = Simulation(
        sim_work, "network.v",
        engine=args.sim, config=args.sim_config,
        compile_timeout=120, run_timeout=120,
        success=("NOCLOOM_PASS",),
    )
    res = sim.run()
    completed = (res.returncode == 0 and "NOCLOOM_PASS" in res.stdout)
    hung = (not completed and "WATCHDOG_HANG" in res.stdout and not sim.record["failure_marker"])

    # Coupling invariant: every definition the view accepts must complete.
    if view_accepted and not completed:
        raise AssertionError(
            f"{name}: coupling failure: view accepted definition, but simulation did not complete:\n"
            + res.stdout[-1000:]
        )

    if view_accepted != case["expect_accept"]:
        raise AssertionError(
            f"{name}: expected view_accepted={case['expect_accept']}, got {view_accepted}; "
            f"stderr={val.stderr}"
        )
    if not case["expect_accept"] and "NCL_COMPONENT_WAIT_CYCLE" not in val.stderr:
        raise AssertionError(f"{name}: expected NCL_COMPONENT_WAIT_CYCLE in stderr:\n{val.stderr}")
    if case["expect_complete"]:
        if not completed:
            raise AssertionError(f"{name}: expected completion, got:\n{res.stdout[-1000:]}")
    else:
        if not hung:
            raise AssertionError(f"{name}: expected watchdog hang, got:\n{res.stdout[-1000:]}")

    summary = next((line for line in res.stdout.splitlines()
                    if "NOCLOOM_PASS" in line or "WATCHDOG_HANG" in line), "")
    print(f"CASE {name}: view_accepted={view_accepted} {summary}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    sim_engine.add_arguments(parser)
    args = parser.parse_args()

    run_root = args.work.resolve() / f"run-{time.time_ns()}"
    run_root.mkdir(parents=True, exist_ok=True)
    for case in CASES:
        run_case(case, args, run_root)
    print(f"COMPONENT_WAIT_BENCH OK ({len(CASES)} cases)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
