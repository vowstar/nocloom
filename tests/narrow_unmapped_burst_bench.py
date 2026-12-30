"""Verify unmapped narrow non-modifiable INCR bursts under narrow_bursts: merge_modifiable.

Covers all initiator protocols that allow merge_modifiable (axi4, axi3, axi5, ace5_lite),
whole-page unmapped addresses, sub-page holes, hole starts with mapped tails, target-side
packet shape inspection with and without read_side_effects, long mapped tails that end in a
second hole under stalled responses, single-clock pipelined paths, and max_outstanding >= 8
for both writes and reads.
"""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile

from sim_engine import Simulation, add_arguments, generated_rtl


PROTOCOLS = (
    ("s_axi4", "axi4", 8),
    ("s_axi3", "axi3", 4),
    ("s_axi5", "axi5", 8),
    ("s_ace5", "ace5_lite", 8),
)


def base_mappings():
    # Page 0x10000 maps [0x10000, 0x10080) and [0x10100, 0x10200), leaving
    # [0x10080, 0x10100) as a sub-page unmapped hole. Page 0x8000 is wholly unmapped.
    return [
        {"base": "0x10000", "size": "0x80", "local_address": "0x0"},
        {"base": "0x10100", "size": "0x100", "local_address": "0x100"},
    ]


def cfg_async_protocols():
    initiators = [
        {
            "name": name,
            "clock_domain": "d0",
            "protocol": proto,
            "data_width": 32,
            "id_width": 2,
            "len_width": len_w,
            "max_outstanding": 2,
            "narrow_bursts": "merge_modifiable",
        }
        for name, proto, len_w in PROTOCOLS
    ]
    return {
        "schema_version": 10,
        "name": "narrow_unmapped_async",
        "address_width": 32,
        "clock_gating": False,
        "reset_coverage": "all",
        "output": {
            "backend": "verilog",
            "language": "verilog_2001",
            "register_reset": "asynchronous",
        },
        "transport": {"data_width": 32},
        "reset_ports": [{"name": "reset_n"}],
        "clock_domains": [
            {"name": "d0", "clock_port": "clk_d0", "reset_port": "reset_n", "period_ps": 8000},
            {"name": "d1", "clock_port": "clk_d1", "reset_port": "reset_n", "period_ps": 13000},
        ],
        "clock_crossings": [
            {"from_domain": "d0", "to_domain": "d1", "kind": "async", "depth": 6,
             "synchronizer_stages": 2},
            {"from_domain": "d1", "to_domain": "d0", "kind": "async", "depth": 6,
             "synchronizer_stages": 2},
        ],
        "initiators": initiators,
        "targets": [
            {
                "name": "t0",
                "clock_domain": "d1",
                "protocol": "axi4",
                "data_width": 32,
                "len_width": 8,
                "max_outstanding": 2,
                "attributes": "amba",
                "mappings": base_mappings(),
            }
        ],
        "connectivity": "all",
        "topology": {
            "request": {
                "nodes": [
                    {"name": "hub", "clock_domain": "d0"},
                    {"name": "out_d1", "clock_domain": "d1"},
                ],
                "links": [{"from": "hub", "to": "out_d1"}],
                "entries": [{"endpoint": name, "node": "hub"} for name, _, _ in PROTOCOLS],
                "exits": [{"endpoint": "t0", "node": "out_d1"}],
            },
            "response": "mirror",
        },
    }


def cfg_sync_4hop():
    nodes = [{"name": f"n{k}", "clock_domain": "d0"} for k in range(5)]
    links = [
        {"from": f"n{k}", "to": f"n{k + 1}", "pipeline": {"slice": "full"}}
        for k in range(4)
    ]
    return {
        "schema_version": 10,
        "name": "narrow_unmapped_sync4",
        "address_width": 32,
        "clock_gating": False,
        "reset_coverage": "all",
        "output": {
            "backend": "verilog",
            "language": "verilog_2001",
            "register_reset": "asynchronous",
        },
        "transport": {"data_width": 32},
        "reset_ports": [{"name": "reset_n"}],
        "clock_domains": [{"name": "d0", "clock_port": "clk_d0", "reset_port": "reset_n"}],
        "initiators": [
            {
                "name": "s0",
                "clock_domain": "d0",
                "protocol": "axi4",
                "data_width": 32,
                "id_width": 2,
                "len_width": 8,
                "max_outstanding": 2,
                "narrow_bursts": "merge_modifiable",
            }
        ],
        "targets": [
            {
                "name": "t0",
                "clock_domain": "d0",
                "protocol": "axi4",
                "data_width": 32,
                "len_width": 8,
                "max_outstanding": 2,
                "attributes": "amba",
                "mappings": base_mappings(),
            }
        ],
        "connectivity": "all",
        "topology": {
            "request": {
                "nodes": nodes,
                "links": links,
                "entries": [{"endpoint": "s0", "node": "n0", "pipeline": {"slice": "full"}}],
                "exits": [{"endpoint": "t0", "node": "n4", "pipeline": {"slice": "full"}}],
            },
            "response": "mirror",
        },
    }


def cfg_mo8_async():
    return {
        "schema_version": 10,
        "name": "narrow_unmapped_mo8",
        "address_width": 32,
        "clock_gating": False,
        "reset_coverage": "all",
        "output": {
            "backend": "verilog",
            "language": "verilog_2001",
            "register_reset": "asynchronous",
        },
        "transport": {"data_width": 32},
        "reset_ports": [{"name": "reset_n"}],
        "clock_domains": [
            {"name": "d0", "clock_port": "clk_d0", "reset_port": "reset_n", "period_ps": 8000},
            {"name": "d1", "clock_port": "clk_d1", "reset_port": "reset_n", "period_ps": 16000},
        ],
        "clock_crossings": [
            {"from_domain": "d0", "to_domain": "d1", "kind": "async", "depth": 8,
             "synchronizer_stages": 2},
            {"from_domain": "d1", "to_domain": "d0", "kind": "async", "depth": 8,
             "synchronizer_stages": 2},
        ],
        "initiators": [
            {
                "name": "s0",
                "clock_domain": "d0",
                "protocol": "axi4",
                "data_width": 32,
                "id_width": 4,
                "len_width": 8,
                "max_outstanding": 8,
                "narrow_bursts": "merge_modifiable",
            }
        ],
        "targets": [
            {
                "name": "t0",
                "clock_domain": "d1",
                "protocol": "axi4",
                "data_width": 32,
                "len_width": 8,
                "max_outstanding": 8,
                "attributes": "amba",
                "mappings": base_mappings(),
            }
        ],
        "connectivity": "all",
        "topology": {
            "request": {
                "nodes": [
                    {"name": "hub", "clock_domain": "d0"},
                    {"name": "mid_d1", "clock_domain": "d1"},
                    {"name": "out_d1", "clock_domain": "d1"},
                ],
                "links": [
                    {"from": "hub", "to": "mid_d1"},
                    {"from": "mid_d1", "to": "out_d1", "pipeline": {"slice": "full"}},
                ],
                "entries": [{"endpoint": "s0", "node": "hub", "pipeline": {"slice": "full"}}],
                "exits": [{"endpoint": "t0", "node": "out_d1", "pipeline": {"slice": "full"}}],
            },
            "response": "mirror",
        },
    }


def cfg_target_shape():
    nodes = [{"name": f"n{k}", "clock_domain": "d0"} for k in range(5)]
    links = [
        {"from": f"n{k}", "to": f"n{k + 1}", "pipeline": {"slice": "full"}}
        for k in range(4)
    ]
    return {
        "schema_version": 10,
        "name": "narrow_unmapped_shape",
        "address_width": 32,
        "clock_gating": False,
        "reset_coverage": "all",
        "output": {
            "backend": "verilog",
            "language": "verilog_2001",
            "register_reset": "asynchronous",
        },
        "transport": {"data_width": 32},
        "reset_ports": [{"name": "reset_n"}],
        "clock_domains": [{"name": "d0", "clock_port": "clk_d0", "reset_port": "reset_n"}],
        "initiators": [
            {
                "name": "s0",
                "clock_domain": "d0",
                "protocol": "axi4",
                "data_width": 32,
                "id_width": 2,
                "len_width": 8,
                "max_outstanding": 2,
                "narrow_bursts": "merge_modifiable",
            }
        ],
        "targets": [
            {
                "name": "t_plain",
                "clock_domain": "d0",
                "protocol": "axi4",
                "data_width": 32,
                "len_width": 8,
                "max_outstanding": 2,
                "read_side_effects": False,
                "attributes": "amba",
                "mappings": [{"base": "0x10100", "size": "0x100", "local_address": "0x100"}],
            },
            {
                "name": "t_rse",
                "clock_domain": "d0",
                "protocol": "axi4",
                "data_width": 32,
                "len_width": 8,
                "max_outstanding": 2,
                "read_side_effects": True,
                "attributes": "amba",
                "mappings": [{"base": "0x20100", "size": "0x100", "local_address": "0x100"}],
            },
        ],
        "connectivity": "all",
        "topology": {
            "request": {
                "nodes": nodes,
                "links": links,
                "entries": [{"endpoint": "s0", "node": "n0", "pipeline": {"slice": "full"}}],
                "exits": [
                    {"endpoint": "t_plain", "node": "n4", "pipeline": {"slice": "full"}},
                    {"endpoint": "t_rse", "node": "n4", "pipeline": {"slice": "full"}},
                ],
            },
            "response": "mirror",
        },
    }


def cfg_long_tail():
    # Each target maps 64 bytes, so a burst can cross one hole, the whole mapping and a second hole.
    cfg = cfg_target_shape()
    cfg["name"] = "narrow_unmapped_tail"
    for target in cfg["targets"]:
        target["mappings"][0]["size"] = "0x40"
    return cfg


def port_wiring(record):
    decls = []
    conns = []
    seen = {}
    used = set()
    for port in record["ports"]:
        kind, _, name = port["endpoint"].partition(":")
        sig = port["signal"]
        w = port["width"]
        if kind == "domain":
            alias = port["name"]
        elif kind == "reset":
            alias = "reset_n"
        else:
            alias = f"{name}_{sig}" if (name and sig) else port["name"]
            if alias in used:
                alias = port["name"]
            used.add(alias)
            if port["direction"] == "input":
                high = kind == "initiator" and sig in ("bready", "rready")
                decls.append(f"  reg [{w - 1}:0] {alias} = {int(high)};")
            else:
                decls.append(f"  wire [{w - 1}:0] {alias};")
            seen[alias] = w
        conns.append(f"    .{port['name']}({alias})")
    return decls, conns, seen


def axi_byte_target_v2k(seen, tgt_clk):
    id_w = seen["t0_awid"]
    return f"""
  reg [7:0] t0_mem [0:511];
  integer t0_mi;
  initial begin
    for (t0_mi = 0; t0_mi < 512; t0_mi = t0_mi + 1)
      t0_mem[t0_mi] = (8'h40 + t0_mi[7:0]) ^ {{4'd0, t0_mi[8:5]}};
  end
  reg t0_in_w = 0, t0_in_r = 0;
  reg [{id_w - 1}:0] t0_awid_q = 0, t0_arid_q = 0;
  reg [31:0] t0_waddr_q = 0, t0_raddr_q = 0;
  reg [7:0] t0_rleft = 0;
  reg [2:0] t0_wsize_q = 2, t0_rsize_q = 2;
  reg [31:0] t0_rnxt;
  always @(posedge {tgt_clk}) begin
    if (!reset_n) begin
      t0_awready <= 0; t0_wready <= 0; t0_bvalid <= 0; t0_bid <= 0; t0_bresp <= 0;
      t0_arready <= 0; t0_rvalid <= 0; t0_rid <= 0; t0_rdata <= 0; t0_rresp <= 0; t0_rlast <= 0;
      t0_in_w <= 0; t0_in_r <= 0;
    end else begin
      t0_awready <= !t0_in_w && !t0_bvalid;
      if (t0_awvalid && t0_awready) begin
        t0_awready <= 0;
        t0_in_w <= 1;
        t0_wready <= 1;
        t0_awid_q <= t0_awid;
        t0_waddr_q <= t0_awaddr;
        t0_wsize_q <= t0_awsize;
      end
      if (t0_wvalid && t0_wready) begin
        if (t0_wstrb[0]) t0_mem[{{t0_waddr_q[8:2], 2'd0}}] <= t0_wdata[7:0];
        if (t0_wstrb[1]) t0_mem[{{t0_waddr_q[8:2], 2'd1}}] <= t0_wdata[15:8];
        if (t0_wstrb[2]) t0_mem[{{t0_waddr_q[8:2], 2'd2}}] <= t0_wdata[23:16];
        if (t0_wstrb[3]) t0_mem[{{t0_waddr_q[8:2], 2'd3}}] <= t0_wdata[31:24];
        t0_waddr_q <= (t0_waddr_q & ~((32'd1 << t0_wsize_q) - 32'd1)) + (32'd1 << t0_wsize_q);
        if (t0_wlast) begin
          t0_wready <= 0;
          t0_in_w <= 0;
          t0_bvalid <= 1;
          t0_bid <= t0_awid_q;
          t0_bresp <= 2'b00;
        end
      end
      if (t0_bvalid && t0_bready)
        t0_bvalid <= 0;

      t0_arready <= !t0_in_r && !t0_rvalid;
      if (t0_arvalid && t0_arready) begin
        t0_arready <= 0;
        t0_in_r <= 1;
        t0_arid_q <= t0_arid;
        t0_raddr_q <= t0_araddr;
        t0_rsize_q <= t0_arsize;
        t0_rleft <= t0_arlen;
        t0_rvalid <= 1;
        t0_rid <= t0_arid;
        t0_rdata <= {{t0_mem[{{t0_araddr[8:2], 2'd3}}], t0_mem[{{t0_araddr[8:2], 2'd2}}],
                      t0_mem[{{t0_araddr[8:2], 2'd1}}], t0_mem[{{t0_araddr[8:2], 2'd0}}]}};
        t0_rresp <= 2'b00;
        t0_rlast <= (t0_arlen == 0);
      end else if (t0_rvalid && t0_rready) begin
        if (t0_rlast) begin
          t0_rvalid <= 0;
          t0_in_r <= 0;
        end else begin
          t0_rnxt = (t0_raddr_q & ~((32'd1 << t0_rsize_q) - 32'd1)) + (32'd1 << t0_rsize_q);
          t0_raddr_q <= t0_rnxt;
          t0_rleft <= t0_rleft - 8'd1;
          t0_rdata <= {{t0_mem[{{t0_rnxt[8:2], 2'd3}}], t0_mem[{{t0_rnxt[8:2], 2'd2}}],
                        t0_mem[{{t0_rnxt[8:2], 2'd1}}], t0_mem[{{t0_rnxt[8:2], 2'd0}}]}};
          t0_rlast <= (t0_rleft == 8'd1);
        end
      end
    end
  end
"""


def initiator_tasks_v2k(name, seen, idx, max_out, phase):
    id_w = seen[f"{name}_awid"]
    has_wid = f"{name}_wid" in seen
    wid_line = f"      {name}_wid <= id[{id_w - 1}:0];\n" if has_wid else ""
    burst_len = 15 if max_out >= 8 else 7
    b2b_len = 16 if max_out >= 8 else 12
    read_reps = max_out + 1
    read_stall = 45 if max_out >= 8 else 35
    tag_byte = 0x11 * (idx + 1)
    map_off = 0x20 + idx * 0x10

    write_block = ""
    if phase in ("all", "writes"):
        write_block = f"""
      // W1. Whole-page unmapped narrow non-modifiable INCR write ({burst_len + 1} beats)
      {name}_reset_b;
      {name}_send_write(4'd1, 32'h0000_8000, 8'd{burst_len}, 3'd1, 4'd0, 8'h{tag_byte:02x});
      repeat (160) @(posedge clk_d0);
      if ({name}_b_id1 != 1 || {name}_b1_resp != 3 || {name}_b_id2 != 0 || {name}_b_other != 0) begin
        $display("CHECK_FAIL: {name} W1 whole-page b1=%0d r1=%0d b2=%0d other=%0d",
                 {name}_b_id1, {name}_b1_resp, {name}_b_id2, {name}_b_other);
        $finish;
      end

      // W2. Whole-page unmapped ({b2b_len + 1} beats) b2b with mapped write + readback data verify
      {name}_reset_b;
      {name}_send_write(4'd1, 32'h0000_8000, 8'd{b2b_len}, 3'd1, 4'd0, 8'h{tag_byte:02x});
      {name}_send_write_word(4'd2, 32'h0001_01{map_off:02x}, 32'hC000_0000 | (32'd{idx + 1} << 16) | 32'h1234);
      repeat (220) @(posedge clk_d0);
      if ({name}_b_id1 != 1 || {name}_b1_resp != 3 || {name}_b_id2 != 1 || {name}_b2_bad != 0 || {name}_b_other != 0) begin
        $display("CHECK_FAIL: {name} W2 whole-page b2b b1=%0d r1=%0d b2=%0d b2_bad=%0d other=%0d",
                 {name}_b_id1, {name}_b1_resp, {name}_b_id2, {name}_b2_bad, {name}_b_other);
        $finish;
      end
      {name}_read_word_check(4'd3, 32'h0001_01{map_off:02x}, 32'hC000_0000 | (32'd{idx + 1} << 16) | 32'h1234);

      // W3. Sub-page hole write ({burst_len + 1} beats at 0x10080) + b2b mapped write + data verify
      {name}_reset_b;
      {name}_send_write(4'd1, 32'h0001_0080, 8'd{burst_len}, 3'd1, 4'd0, 8'h{tag_byte:02x});
      repeat (160) @(posedge clk_d0);
      if ({name}_b_id1 != 1 || {name}_b1_resp != 3 || {name}_b_id2 != 0 || {name}_b_other != 0) begin
        $display("CHECK_FAIL: {name} W3 hole b1=%0d r1=%0d b2=%0d other=%0d",
                 {name}_b_id1, {name}_b1_resp, {name}_b_id2, {name}_b_other);
        $finish;
      end
      {name}_reset_b;
      {name}_send_write(4'd1, 32'h0001_0080, 8'd{b2b_len}, 3'd1, 4'd0, 8'h{tag_byte:02x});
      {name}_send_write_word(4'd2, 32'h0001_01{map_off + 4:02x}, 32'hD000_0000 | (32'd{idx + 1} << 16) | 32'h5678);
      repeat (220) @(posedge clk_d0);
      if ({name}_b_id1 != 1 || {name}_b1_resp != 3 || {name}_b_id2 != 1 || {name}_b2_bad != 0 || {name}_b_other != 0) begin
        $display("CHECK_FAIL: {name} W3 hole b2b b1=%0d r1=%0d b2=%0d b2_bad=%0d other=%0d",
                 {name}_b_id1, {name}_b1_resp, {name}_b_id2, {name}_b2_bad, {name}_b_other);
        $finish;
      end
      {name}_read_word_check(4'd3, 32'h0001_01{map_off + 4:02x}, 32'hD000_0000 | (32'd{idx + 1} << 16) | 32'h5678);

      // W4. Hole start with mapped tail (0x100f8, 8 beats of 2B: 4 in hole + 4 in mapped 0x10100..0x10107)
      {name}_reset_b;
      {name}_send_write(4'd1, 32'h0001_00f8, 8'd7, 3'd1, 4'd0, 8'h{0x60 + idx * 0x10:02x});
      repeat (160) @(posedge clk_d0);
      if ({name}_b_id1 != 1 || {name}_b1_resp != 3 || {name}_b_id2 != 0 || {name}_b_other != 0) begin
        $display("CHECK_FAIL: {name} W4 hole->mapped b1=%0d r1=%0d b2=%0d other=%0d",
                 {name}_b_id1, {name}_b1_resp, {name}_b_id2, {name}_b_other);
        $finish;
      end
      // Beats 4..7 landed at 0x10100..0x10107 with base byte seed (0x60 + idx*0x10)
      {name}_read_word_check(4'd3, 32'h0001_0100,
                             {{8'h{0x60 + idx * 0x10 + 5:02x}, 8'h{0x60 + idx * 0x10 + 5:02x} ^ 8'h80,
                               8'h{0x60 + idx * 0x10 + 4:02x}, 8'h{0x60 + idx * 0x10 + 4:02x} ^ 8'h80}});
      {name}_read_word_check(4'd3, 32'h0001_0104,
                             {{8'h{0x60 + idx * 0x10 + 7:02x}, 8'h{0x60 + idx * 0x10 + 7:02x} ^ 8'h80,
                               8'h{0x60 + idx * 0x10 + 6:02x}, 8'h{0x60 + idx * 0x10 + 6:02x} ^ 8'h80}});

      // W5. Control: mapped narrow non-modifiable 8-beat INCR write + readback verify
      {name}_reset_b;
      {name}_send_write(4'd2, 32'h0001_01{0x80 + idx * 0x10:02x}, 8'd7, 3'd1, 4'd0, 8'h{0x20 + idx * 0x10:02x});
      repeat (160) @(posedge clk_d0);
      if ({name}_b_id2 != 1 || {name}_b2_bad != 0 || {name}_b_id1 != 0 || {name}_b_other != 0) begin
        $display("CHECK_FAIL: {name} W5 mapped narrow b2=%0d bad=%0d b1=%0d other=%0d",
                 {name}_b_id2, {name}_b2_bad, {name}_b_id1, {name}_b_other);
        $finish;
      end
      {name}_read_word_check(4'd3, 32'h0001_01{0x80 + idx * 0x10:02x},
                             {{8'h{0x20 + idx * 0x10 + 1:02x}, 8'h{0x20 + idx * 0x10 + 1:02x} ^ 8'h80,
                               8'h{0x20 + idx * 0x10 + 0:02x}, 8'h{0x20 + idx * 0x10 + 0:02x} ^ 8'h80}});
"""

    read_block = ""
    if phase in ("all", "reads"):
        read_block = f"""
      // R1. Whole-page unmapped reads ({read_reps} x {burst_len + 1} beats with RREADY backpressure)
      //     Checks RRESP==DECERR and RID on every beat, then a mapped read with exact data compare.
      for (rep = 0; rep < {read_reps}; rep = rep + 1) begin
        rid_use = rep & ((1 << {id_w}) - 1);
        {name}_read_unmapped_check(rid_use, 32'h0000_8000, 8'd{burst_len}, 3'd1, 4'd0, {read_stall});
        repeat (10) @(posedge clk_d0);
      end
      {name}_read_mem_check(4'd3, 32'h0001_01{0xc0 + idx * 4:02x});

      // R2. Sub-page hole reads ({read_reps} x {burst_len + 1} beats at 0x10080 with RREADY backpressure)
      for (rep = 0; rep < {read_reps}; rep = rep + 1) begin
        rid_use = rep & ((1 << {id_w}) - 1);
        {name}_read_unmapped_check(rid_use, 32'h0001_0080, 8'd{burst_len}, 3'd1, 4'd0, {read_stall});
        repeat (10) @(posedge clk_d0);
      end
      {name}_read_mem_check(4'd3, 32'h0001_01{0xd0 + idx * 4:02x});

      // R3. Hole start with mapped tail read (0x100f8, 8 beats: 4 DECERR + 4 OKAY with exact data)
      {name}_read_hole_to_mapped_check(4'd1, 32'h0001_00f8, 8'd7, 3'd1, 4'd0, 20);
"""

    return f"""
  integer {name}_b_id1 = 0, {name}_b_id2 = 0, {name}_b_other = 0;
  integer {name}_b1_resp = -1, {name}_b2_bad = 0;

  always @(posedge clk_d0) begin
    if (reset_n) begin
      if ({name}_bvalid && {name}_bready) begin
        if ({name}_bid == {id_w}'d1) begin
          {name}_b_id1 <= {name}_b_id1 + 1;
          if ({name}_b1_resp < 0) {name}_b1_resp <= {name}_bresp;
        end else if ({name}_bid == {id_w}'d2) begin
          {name}_b_id2 <= {name}_b_id2 + 1;
          if ({name}_bresp != 2'b00) {name}_b2_bad <= 1;
        end else begin
          {name}_b_other <= {name}_b_other + 1;
        end
      end
    end
  end

  task {name}_reset_b;
    begin
      {name}_b_id1 = 0; {name}_b_id2 = 0; {name}_b_other = 0;
      {name}_b1_resp = -1; {name}_b2_bad = 0;
    end
  endtask

  task {name}_send_write;
    input [3:0] id;
    input [31:0] addr;
    input [7:0] blen;
    input [2:0] bsize;
    input [3:0] bcache;
    input [7:0] seed;
    integer beat, wto;
    reg [31:0] cur_a;
    reg [7:0] b_hi, b_lo;
    reg [3:0] strb;
    reg [31:0] wdat;
    begin
      @(posedge clk_d0);
      {name}_awvalid <= 1'b1;
      {name}_awid    <= id[{id_w - 1}:0];
      {name}_awaddr  <= addr;
      {name}_awlen   <= blen;
      {name}_awsize  <= bsize;
      {name}_awburst <= 2'b01;
      {name}_awcache <= bcache;
      {name}_awprot  <= 3'b000;
      wto = 0;
      @(posedge clk_d0);
      while (!{name}_awready) begin
        wto = wto + 1;
        if (wto > 600) begin
          $display("CHECK_FAIL: {name} AW timeout addr=0x%08x", addr);
          $finish;
        end
        @(posedge clk_d0);
      end
      {name}_awvalid <= 1'b0;

      cur_a = addr;
      for (beat = 0; beat <= blen; beat = beat + 1) begin
        b_hi = seed + beat[7:0];
        b_lo = b_hi ^ 8'h80;
        if (bsize == 3'd1) begin
          if (cur_a[1]) begin
            strb = 4'b1100;
            wdat = {{b_hi, b_lo, 16'h0000}};
          end else begin
            strb = 4'b0011;
            wdat = {{16'h0000, b_hi, b_lo}};
          end
        end else begin
          strb = 4'b1111;
          wdat = {{b_hi, b_lo, b_hi, b_lo}};
        end
        {name}_wvalid <= 1'b1;
{wid_line}        {name}_wdata  <= wdat;
        {name}_wstrb  <= strb;
        {name}_wlast  <= (beat == blen);
        wto = 0;
        @(posedge clk_d0);
        while (!{name}_wready) begin
          wto = wto + 1;
          if (wto > 600) begin
            $display("CHECK_FAIL: {name} W timeout beat=%0d addr=0x%08x", beat, addr);
            $finish;
          end
          @(posedge clk_d0);
        end
        cur_a = (cur_a & ~((32'd1 << bsize) - 32'd1)) + (32'd1 << bsize);
      end
      {name}_wvalid <= 1'b0;
      {name}_wlast  <= 1'b0;
    end
  endtask

  task {name}_send_write_word;
    input [3:0] id;
    input [31:0] addr;
    input [31:0] word_data;
    integer wto;
    begin
      @(posedge clk_d0);
      {name}_awvalid <= 1'b1;
      {name}_awid    <= id[{id_w - 1}:0];
      {name}_awaddr  <= addr;
      {name}_awlen   <= 8'd0;
      {name}_awsize  <= 3'd2;
      {name}_awburst <= 2'b01;
      {name}_awcache <= 4'd3;
      {name}_awprot  <= 3'b000;
      wto = 0;
      @(posedge clk_d0);
      while (!{name}_awready) begin
        wto = wto + 1;
        if (wto > 600) begin
          $display("CHECK_FAIL: {name} AW word timeout addr=0x%08x", addr);
          $finish;
        end
        @(posedge clk_d0);
      end
      {name}_awvalid <= 1'b0;
      {name}_wvalid  <= 1'b1;
{wid_line}      {name}_wdata   <= word_data;
      {name}_wstrb   <= 4'hf;
      {name}_wlast   <= 1'b1;
      wto = 0;
      @(posedge clk_d0);
      while (!{name}_wready) begin
        wto = wto + 1;
        if (wto > 600) begin
          $display("CHECK_FAIL: {name} W word timeout addr=0x%08x", addr);
          $finish;
        end
        @(posedge clk_d0);
      end
      {name}_wvalid <= 1'b0;
      {name}_wlast  <= 1'b0;
    end
  endtask

  task {name}_read_word_check;
    input [3:0] id;
    input [31:0] addr;
    input [31:0] exp_data;
    integer rto;
    begin
      @(posedge clk_d0);
      {name}_rready  <= 1'b1;
      {name}_arvalid <= 1'b1;
      {name}_arid    <= id[{id_w - 1}:0];
      {name}_araddr  <= addr;
      {name}_arlen   <= 8'd0;
      {name}_arsize  <= 3'd2;
      {name}_arburst <= 2'b01;
      {name}_arcache <= 4'd3;
      {name}_arprot  <= 3'b000;
      rto = 0;
      @(posedge clk_d0);
      while (!{name}_arready) begin
        rto = rto + 1;
        if (rto > 600) begin
          $display("CHECK_FAIL: {name} AR word timeout addr=0x%08x", addr);
          $finish;
        end
        @(posedge clk_d0);
      end
      {name}_arvalid <= 1'b0;
      rto = 0;
      while (!({name}_rvalid && {name}_rready)) begin
        rto = rto + 1;
        if (rto > 600) begin
          $display("CHECK_FAIL: {name} R word timeout addr=0x%08x", addr);
          $finish;
        end
        @(posedge clk_d0);
      end
      if ({name}_rid !== id[{id_w - 1}:0] || {name}_rresp !== 2'b00 ||
          {name}_rlast !== 1'b1 || {name}_rdata !== exp_data) begin
        $display("CHECK_FAIL: {name} R word mismatch addr=0x%08x rid=%0d exp_id=%0d resp=%0d last=%0d data=0x%08x exp=0x%08x",
                 addr, {name}_rid, id[{id_w - 1}:0], {name}_rresp, {name}_rlast, {name}_rdata, exp_data);
        $finish;
      end
      @(posedge clk_d0);
    end
  endtask

  task {name}_read_mem_check;
    input [3:0] id;
    input [31:0] addr;
    reg [31:0] exp_w;
    begin
      exp_w = {{t0_mem[{{addr[8:2], 2'd3}}], t0_mem[{{addr[8:2], 2'd2}}],
                t0_mem[{{addr[8:2], 2'd1}}], t0_mem[{{addr[8:2], 2'd0}}]}};
      {name}_read_word_check(id, addr, exp_w);
    end
  endtask

  task {name}_read_unmapped_check;
    input [3:0] id;
    input [31:0] addr;
    input [7:0] blen;
    input [2:0] bsize;
    input [3:0] bcache;
    input integer stall_cyc;
    integer rto, sc, beat;
    begin
      @(posedge clk_d0);
      if (stall_cyc > 0) {name}_rready <= 1'b0;
      {name}_arvalid <= 1'b1;
      {name}_arid    <= id[{id_w - 1}:0];
      {name}_araddr  <= addr;
      {name}_arlen   <= blen;
      {name}_arsize  <= bsize;
      {name}_arburst <= 2'b01;
      {name}_arcache <= bcache;
      {name}_arprot  <= 3'b000;
      rto = 0;
      @(posedge clk_d0);
      while (!{name}_arready) begin
        rto = rto + 1;
        if (rto > 600) begin
          $display("CHECK_FAIL: {name} AR unmapped timeout addr=0x%08x", addr);
          $finish;
        end
        @(posedge clk_d0);
      end
      {name}_arvalid <= 1'b0;
      if (stall_cyc > 0) begin
        for (sc = 0; sc < stall_cyc; sc = sc + 1) @(posedge clk_d0);
        {name}_rready <= 1'b1;
      end
      beat = 0;
      rto = 0;
      while (beat <= blen) begin
        if ({name}_rvalid && {name}_rready) begin
          if ({name}_rid !== id[{id_w - 1}:0] || {name}_rresp !== 2'b11 ||
              {name}_rlast !== (beat == blen)) begin
            $display("CHECK_FAIL: {name} R unmapped mismatch addr=0x%08x beat=%0d rid=%0d exp_id=%0d resp=%0d last=%0d",
                     addr, beat, {name}_rid, id[{id_w - 1}:0], {name}_rresp, {name}_rlast);
            $finish;
          end
          beat = beat + 1;
          rto = 0;
        end else begin
          rto = rto + 1;
          if (rto > 600) begin
            $display("CHECK_FAIL: {name} R unmapped timeout addr=0x%08x beat=%0d", addr, beat);
            $finish;
          end
        end
        @(posedge clk_d0);
      end
    end
  endtask

  task {name}_read_hole_to_mapped_check;
    input [3:0] id;
    input [31:0] addr;
    input [7:0] blen;
    input [2:0] bsize;
    input [3:0] bcache;
    input integer stall_cyc;
    integer rto, sc, beat;
    reg [31:0] cur_a;
    reg [15:0] exp_h, got_h;
    reg mapped;
    begin
      @(posedge clk_d0);
      if (stall_cyc > 0) {name}_rready <= 1'b0;
      {name}_arvalid <= 1'b1;
      {name}_arid    <= id[{id_w - 1}:0];
      {name}_araddr  <= addr;
      {name}_arlen   <= blen;
      {name}_arsize  <= bsize;
      {name}_arburst <= 2'b01;
      {name}_arcache <= bcache;
      {name}_arprot  <= 3'b000;
      rto = 0;
      @(posedge clk_d0);
      while (!{name}_arready) begin
        rto = rto + 1;
        if (rto > 600) begin
          $display("CHECK_FAIL: {name} AR hole->map timeout addr=0x%08x", addr);
          $finish;
        end
        @(posedge clk_d0);
      end
      {name}_arvalid <= 1'b0;
      if (stall_cyc > 0) begin
        for (sc = 0; sc < stall_cyc; sc = sc + 1) @(posedge clk_d0);
        {name}_rready <= 1'b1;
      end
      beat = 0;
      rto = 0;
      cur_a = addr;
      while (beat <= blen) begin
        if ({name}_rvalid && {name}_rready) begin
          mapped = (cur_a >= 32'h0001_0100) && (cur_a < 32'h0001_0200);
          if ({name}_rid !== id[{id_w - 1}:0] ||
              {name}_rresp !== (mapped ? 2'b00 : 2'b11) ||
              {name}_rlast !== (beat == blen)) begin
            $display("CHECK_FAIL: {name} R hole->map ctrl mismatch beat=%0d addr=0x%08x rid=%0d resp=%0d mapped=%0d last=%0d",
                     beat, cur_a, {name}_rid, {name}_rresp, mapped, {name}_rlast);
            $finish;
          end
          if (mapped) begin
            exp_h = {{t0_mem[cur_a[8:0] + 9'd1], t0_mem[cur_a[8:0]]}};
            got_h = cur_a[1] ? {name}_rdata[31:16] : {name}_rdata[15:0];
            if (got_h !== exp_h) begin
              $display("CHECK_FAIL: {name} R hole->map data mismatch beat=%0d addr=0x%08x got=0x%04x exp=0x%04x",
                       beat, cur_a, got_h, exp_h);
              $finish;
            end
          end
          cur_a = (cur_a & ~((32'd1 << bsize) - 32'd1)) + (32'd1 << bsize);
          beat = beat + 1;
          rto = 0;
        end else begin
          rto = rto + 1;
          if (rto > 600) begin
            $display("CHECK_FAIL: {name} R hole->map timeout beat=%0d", beat);
            $finish;
          end
        end
        @(posedge clk_d0);
      end
    end
  endtask

  task {name}_exercise;
    integer rep;
    reg [3:0] rid_use;
    begin
{write_block}{read_block}
    end
  endtask
"""


def axi_capture_target_v2k(tname, seen, seed_base):
    id_w = seen[f"{tname}_awid"]
    aw_w = seen[f"{tname}_awaddr"]
    ar_w = seen[f"{tname}_araddr"]
    aw_ext = f"{{{{{32 - aw_w}'d0, {tname}_awaddr}}}}" if aw_w < 32 else f"{tname}_awaddr"
    ar_ext = f"{{{{{32 - ar_w}'d0, {tname}_araddr}}}}" if ar_w < 32 else f"{tname}_araddr"
    return f"""
  reg [7:0] {tname}_mem [0:511];
  integer {tname}_mi;
  initial begin
    for ({tname}_mi = 0; {tname}_mi < 512; {tname}_mi = {tname}_mi + 1)
      {tname}_mem[{tname}_mi] = (8'h{seed_base:02x} + {tname}_mi[7:0]) ^ {{4'd0, {tname}_mi[8:5]}};
  end
  integer {tname}_aw_cnt = 0, {tname}_ar_cnt = 0, {tname}_b_cnt = 0;
  reg [31:0] {tname}_aw_addrs [0:31];
  reg [7:0]  {tname}_aw_lens  [0:31];
  reg [2:0]  {tname}_aw_sizes [0:31];
  reg [31:0] {tname}_ar_addrs [0:31];
  reg [7:0]  {tname}_ar_lens  [0:31];
  reg [2:0]  {tname}_ar_sizes [0:31];
  reg {tname}_in_w = 0, {tname}_in_r = 0;
  reg [{id_w - 1}:0] {tname}_awid_q = 0, {tname}_arid_q = 0;
  reg [31:0] {tname}_waddr_q = 0, {tname}_raddr_q = 0;
  reg [7:0] {tname}_rleft = 0;
  reg [2:0] {tname}_wsize_q = 2, {tname}_rsize_q = 2;
  reg [31:0] {tname}_rnxt;
  always @(posedge clk_d0) begin
    if (!reset_n) begin
      {tname}_awready <= 0; {tname}_wready <= 0; {tname}_bvalid <= 0; {tname}_bid <= 0; {tname}_bresp <= 0;
      {tname}_arready <= 0; {tname}_rvalid <= 0; {tname}_rid <= 0; {tname}_rdata <= 0; {tname}_rresp <= 0; {tname}_rlast <= 0;
      {tname}_in_w <= 0; {tname}_in_r <= 0;
    end else begin
      {tname}_awready <= !{tname}_in_w && !{tname}_bvalid && lt_aw_hold == 0;
      if ({tname}_awvalid && {tname}_awready) begin
        if ({tname}_aw_cnt < 32) begin
          {tname}_aw_addrs[{tname}_aw_cnt] <= {aw_ext};
          {tname}_aw_lens[{tname}_aw_cnt]  <= {tname}_awlen;
          {tname}_aw_sizes[{tname}_aw_cnt] <= {tname}_awsize;
        end
        {tname}_aw_cnt <= {tname}_aw_cnt + 1;
        {tname}_awready <= 0;
        {tname}_in_w <= 1;
        {tname}_wready <= 1;
        {tname}_awid_q <= {tname}_awid;
        {tname}_waddr_q <= {aw_ext};
        {tname}_wsize_q <= {tname}_awsize;
      end
      if ({tname}_wvalid && {tname}_wready) begin
        if ({tname}_wstrb[0]) {tname}_mem[{{{tname}_waddr_q[8:2], 2'd0}}] <= {tname}_wdata[7:0];
        if ({tname}_wstrb[1]) {tname}_mem[{{{tname}_waddr_q[8:2], 2'd1}}] <= {tname}_wdata[15:8];
        if ({tname}_wstrb[2]) {tname}_mem[{{{tname}_waddr_q[8:2], 2'd2}}] <= {tname}_wdata[23:16];
        if ({tname}_wstrb[3]) {tname}_mem[{{{tname}_waddr_q[8:2], 2'd3}}] <= {tname}_wdata[31:24];
        {tname}_waddr_q <= ({tname}_waddr_q & ~((32'd1 << {tname}_wsize_q) - 32'd1)) + (32'd1 << {tname}_wsize_q);
        if ({tname}_wlast) begin
          {tname}_wready <= 0;
          {tname}_in_w <= 0;
          {tname}_bvalid <= 1;
          {tname}_bid <= {tname}_awid_q;
          {tname}_bresp <= 2'b00;
        end
      end
      if ({tname}_bvalid && {tname}_bready) begin
        {tname}_bvalid <= 0;
        {tname}_b_cnt <= {tname}_b_cnt + 1;
      end

      {tname}_arready <= !{tname}_in_r && !{tname}_rvalid;
      if ({tname}_arvalid && {tname}_arready) begin
        if ({tname}_ar_cnt < 32) begin
          {tname}_ar_addrs[{tname}_ar_cnt] <= {ar_ext};
          {tname}_ar_lens[{tname}_ar_cnt]  <= {tname}_arlen;
          {tname}_ar_sizes[{tname}_ar_cnt] <= {tname}_arsize;
        end
        {tname}_ar_cnt <= {tname}_ar_cnt + 1;
        {tname}_arready <= 0;
        {tname}_in_r <= 1;
        {tname}_arid_q <= {tname}_arid;
        {tname}_raddr_q <= {ar_ext};
        {tname}_rsize_q <= {tname}_arsize;
        {tname}_rleft <= {tname}_arlen;
        {tname}_rvalid <= 1;
        {tname}_rid <= {tname}_arid;
        {tname}_rdata <= {{{tname}_mem[{{{tname}_araddr[8:2], 2'd3}}], {tname}_mem[{{{tname}_araddr[8:2], 2'd2}}],
                          {tname}_mem[{{{tname}_araddr[8:2], 2'd1}}], {tname}_mem[{{{tname}_araddr[8:2], 2'd0}}]}};
        {tname}_rresp <= 2'b00;
        {tname}_rlast <= ({tname}_arlen == 0);
      end else if ({tname}_rvalid && {tname}_rready) begin
        if ({tname}_rlast) begin
          {tname}_rvalid <= 0;
          {tname}_in_r <= 0;
        end else begin
          {tname}_rnxt = ({tname}_raddr_q & ~((32'd1 << {tname}_rsize_q) - 32'd1)) + (32'd1 << {tname}_rsize_q);
          {tname}_raddr_q <= {tname}_rnxt;
          {tname}_rleft <= {tname}_rleft - 8'd1;
          {tname}_rdata <= {{{tname}_mem[{{{tname}_rnxt[8:2], 2'd3}}], {tname}_mem[{{{tname}_rnxt[8:2], 2'd2}}],
                            {tname}_mem[{{{tname}_rnxt[8:2], 2'd1}}], {tname}_mem[{{{tname}_rnxt[8:2], 2'd0}}]}};
          {tname}_rlast <= ({tname}_rleft == 8'd1);
        end
      end
    end
  end
"""


def long_tail_checks(phase):
    """Bursts of 44 beats of 2 bytes: 8 hole beats, 32 mapped beats, 4 beats of a second hole.

    The responses stall long enough for the network to hold more packets than the splitter may
    have in flight. Every mapped beat must reach the target as its own 2-byte transfer.
    """
    checks = ""
    for tname, base, rse, seed in (("t_plain", 0x10000, 0, 0x10), ("t_rse", 0x20000, 1, 0x50)):
        if phase in ("all", "reads"):
            checks += f"""
    // {tname}: two stalled reads, then a wholly mapped one that finds the port free
    for (lt_n = 0; lt_n < 2; lt_n = lt_n + 1) begin
      {tname}_ar_cnt = 0;
      lt_beats = 0;
      s0_read_burst(2'd1, 32'h{base + 0xf0:08x}, 8'd43, 3'd1, 4'd0,
                    32'h{base + 0x100:08x}, 400, 1'b{rse});
      if ({tname}_ar_cnt != 32) begin
        $display("CHECK_FAIL: long tail {tname} AR count=%0d", {tname}_ar_cnt);
        $finish;
      end
      for (lt_k = 0; lt_k < 32; lt_k = lt_k + 1)
        if ({tname}_ar_addrs[lt_k] != 32'h100 + 2 * lt_k || {tname}_ar_lens[lt_k] != 8'd0 ||
            {tname}_ar_sizes[lt_k] != 3'd1) begin
          $display("CHECK_FAIL: long tail {tname} AR %0d=(0x%x,%0d,%0d)", lt_k,
                   {tname}_ar_addrs[lt_k], {tname}_ar_lens[lt_k], {tname}_ar_sizes[lt_k]);
          $finish;
        end
      repeat (100) @(posedge clk_d0);
      if (lt_beats != 44) begin
        $display("CHECK_FAIL: long tail {tname} R beats=%0d", lt_beats);
        $finish;
      end
    end
    s0_read_burst(2'd2, 32'h{base + 0x100:08x}, 8'd3, 3'd1, 4'd0,
                  32'h{base + 0x100:08x}, 0, 1'b{rse});
"""
        if phase in ("all", "writes"):
            short = tname[2:]
            checks += f"""
    // {tname}: three writes, each with one DECERR and only the mapped bytes written. The B stall
    // starts with the burst, then with the first mapped beat at the target. The last write ends
    // with its mapped tail: a second hole would wait for the B of every earlier packet. Its
    // target takes no write for 300 cycles, so that packets pile up on the request path.
    for (lt_n = 0; lt_n < 3; lt_n = lt_n + 1) begin
      {tname}_aw_cnt = 0;
      {tname}_b_cnt = 0;
      for (lt_k = 0; lt_k < 512; lt_k = lt_k + 1) lt_mem[lt_k] = {tname}_mem[lt_k];
      for (lt_k = 0; lt_k < 32; lt_k = lt_k + 1) begin
        lt_byte = 8'd{seed} + lt_n[7:0] + 8'd8 + lt_k[7:0];
        lt_mem[256 + 2 * lt_k] = lt_byte ^ 8'h80;
        lt_mem[257 + 2 * lt_k] = lt_byte;
      end
      s0_reset_b;
      if (lt_n == 0) lt_hold = 400;
      else if (lt_n == 1) lt_arm = 1'b1;
      else lt_aw_hold = 300;
      s0_write_burst(2'd1, 32'h{base + 0xf0:08x}, lt_n == 2 ? 8'd39 : 8'd43, 3'd1, 4'd0,
                     8'd{seed} + lt_n[7:0]);
      lt_k = 0;
      while (s0_b_id1 == 0 && lt_k < 2000) begin
        @(posedge clk_d0);
        lt_k = lt_k + 1;
      end
      if (lt_{short}_done != 32) begin
        $display("CHECK_FAIL: long tail {tname} B after %0d of 32 writes", lt_{short}_done);
        $finish;
      end
      repeat (200) @(posedge clk_d0);
      if (s0_b_id1 != 1 || s0_b1_resp != 3 || s0_b_other != 0) begin
        $display("CHECK_FAIL: long tail {tname} B count=%0d resp=%0d other=%0d",
                 s0_b_id1, s0_b1_resp, s0_b_other);
        $finish;
      end
      if ({tname}_aw_cnt != 32) begin
        $display("CHECK_FAIL: long tail {tname} AW count=%0d", {tname}_aw_cnt);
        $finish;
      end
      for (lt_k = 0; lt_k < 32; lt_k = lt_k + 1)
        if ({tname}_aw_addrs[lt_k] != 32'h100 + 2 * lt_k || {tname}_aw_lens[lt_k] != 8'd0 ||
            {tname}_aw_sizes[lt_k] != 3'd1) begin
          $display("CHECK_FAIL: long tail {tname} AW %0d=(0x%x,%0d,%0d)", lt_k,
                   {tname}_aw_addrs[lt_k], {tname}_aw_lens[lt_k], {tname}_aw_sizes[lt_k]);
          $finish;
        end
      for (lt_k = 0; lt_k < 512; lt_k = lt_k + 1)
        if ({tname}_mem[lt_k] !== lt_mem[lt_k]) begin
          $display("CHECK_FAIL: long tail {tname} byte 0x%x got=%02x exp=%02x", lt_k,
                   {tname}_mem[lt_k], lt_mem[lt_k]);
          $finish;
        end
    end
"""
    return checks


def build_shape_tb(mapping, phase, long_tail=False):
    decls, conns, seen = port_wiring(mapping)
    top = mapping["module"]
    map_size = 0x40 if long_tail else 0x100
    read_checks = ""
    if phase in ("all", "reads"):
        read_checks = """
    // Read shape check on plain target: 0x100fe, 4 beats of 2B (1 hole + 3 mapped 0x100..0x105)
    t_plain_ar_cnt = 0;
    s0_read_burst(2'd1, 32'h0001_00fe, 8'd3, 3'd1, 4'd0, 32'h0001_0100, 0, 1'b0);
    if (t_plain_ar_cnt != 3 ||
        t_plain_ar_addrs[0] != 32'h0000_0100 || t_plain_ar_lens[0] != 8'd0 || t_plain_ar_sizes[0] != 3'd1 ||
        t_plain_ar_addrs[1] != 32'h0000_0102 || t_plain_ar_lens[1] != 8'd0 || t_plain_ar_sizes[1] != 3'd1 ||
        t_plain_ar_addrs[2] != 32'h0000_0104 || t_plain_ar_lens[2] != 8'd0 || t_plain_ar_sizes[2] != 3'd1) begin
      $display("CHECK_FAIL: t_plain AR shape cnt=%0d p0=(0x%x,%0d,%0d) p1=(0x%x,%0d,%0d) p2=(0x%x,%0d,%0d)",
               t_plain_ar_cnt,
               t_plain_ar_addrs[0], t_plain_ar_lens[0], t_plain_ar_sizes[0],
               t_plain_ar_addrs[1], t_plain_ar_lens[1], t_plain_ar_sizes[1],
               t_plain_ar_addrs[2], t_plain_ar_lens[2], t_plain_ar_sizes[2]);
      $finish;
    end

    // Read shape check on read_side_effects target: 0x200fe, 4 beats of 2B (must not read 0x106..0x107)
    t_rse_ar_cnt = 0;
    s0_read_burst(2'd1, 32'h0002_00fe, 8'd3, 3'd1, 4'd0, 32'h0002_0100, 0, 1'b1);
    if (t_rse_ar_cnt != 3 ||
        t_rse_ar_addrs[0] != 32'h0000_0100 || t_rse_ar_lens[0] != 8'd0 || t_rse_ar_sizes[0] != 3'd1 ||
        t_rse_ar_addrs[1] != 32'h0000_0102 || t_rse_ar_lens[1] != 8'd0 || t_rse_ar_sizes[1] != 3'd1 ||
        t_rse_ar_addrs[2] != 32'h0000_0104 || t_rse_ar_lens[2] != 8'd0 || t_rse_ar_sizes[2] != 3'd1) begin
      $display("CHECK_FAIL: t_rse AR shape cnt=%0d p0=(0x%x,%0d,%0d) p1=(0x%x,%0d,%0d) p2=(0x%x,%0d,%0d)",
               t_rse_ar_cnt,
               t_rse_ar_addrs[0], t_rse_ar_lens[0], t_rse_ar_sizes[0],
               t_rse_ar_addrs[1], t_rse_ar_lens[1], t_rse_ar_sizes[1],
               t_rse_ar_addrs[2], t_rse_ar_lens[2], t_rse_ar_sizes[2]);
      $finish;
    end

    // Long hole-to-mapped read (16 hole beats + 3 mapped beats from 0x200e0) with R backpressure
    t_rse_ar_cnt = 0;
    s0_read_burst(2'd2, 32'h0002_00e0, 8'd18, 3'd1, 4'd0, 32'h0002_0100, 30, 1'b1);
    if (t_rse_ar_cnt != 3 ||
        t_rse_ar_addrs[0] != 32'h0000_0100 || t_rse_ar_lens[0] != 8'd0 || t_rse_ar_sizes[0] != 3'd1 ||
        t_rse_ar_addrs[1] != 32'h0000_0102 || t_rse_ar_lens[1] != 8'd0 || t_rse_ar_sizes[1] != 3'd1 ||
        t_rse_ar_addrs[2] != 32'h0000_0104 || t_rse_ar_lens[2] != 8'd0 || t_rse_ar_sizes[2] != 3'd1) begin
      $display("CHECK_FAIL: t_rse long AR shape cnt=%0d p0=(0x%x,%0d,%0d)",
               t_rse_ar_cnt, t_rse_ar_addrs[0], t_rse_ar_lens[0], t_rse_ar_sizes[0]);
      $finish;
    end
"""
    write_checks = ""
    if phase in ("all", "writes"):
        write_checks = """
    // Write shape check on plain target: 0x100fe, 4 beats of 2B (1 hole + 3 mapped 0x100..0x105)
    t_plain_aw_cnt = 0;
    save_hi_plain = {t_plain_mem[9'h107], t_plain_mem[9'h106]};
    s0_reset_b;
    s0_write_burst(2'd1, 32'h0001_00fe, 8'd3, 3'd1, 4'd0, 8'ha0);
    repeat (140) @(posedge clk_d0);
    if (s0_b_id1 != 1 || s0_b1_resp != 3 || s0_b_other != 0) begin
      $display("CHECK_FAIL: t_plain W B mismatch b1=%0d r1=%0d other=%0d",
               s0_b_id1, s0_b1_resp, s0_b_other);
      $finish;
    end
    if (t_plain_aw_cnt != 3 ||
        t_plain_aw_addrs[0] != 32'h0000_0100 || t_plain_aw_lens[0] != 8'd0 || t_plain_aw_sizes[0] != 3'd1 ||
        t_plain_aw_addrs[1] != 32'h0000_0102 || t_plain_aw_lens[1] != 8'd0 || t_plain_aw_sizes[1] != 3'd1 ||
        t_plain_aw_addrs[2] != 32'h0000_0104 || t_plain_aw_lens[2] != 8'd0 || t_plain_aw_sizes[2] != 3'd1) begin
      $display("CHECK_FAIL: t_plain AW shape cnt=%0d p0=(0x%x,%0d,%0d) p1=(0x%x,%0d,%0d) p2=(0x%x,%0d,%0d)",
               t_plain_aw_cnt,
               t_plain_aw_addrs[0], t_plain_aw_lens[0], t_plain_aw_sizes[0],
               t_plain_aw_addrs[1], t_plain_aw_lens[1], t_plain_aw_sizes[1],
               t_plain_aw_addrs[2], t_plain_aw_lens[2], t_plain_aw_sizes[2]);
      $finish;
    end
    if ({t_plain_mem[9'h101], t_plain_mem[9'h100]} !== 16'ha121 ||
        {t_plain_mem[9'h103], t_plain_mem[9'h102]} !== 16'ha222 ||
        {t_plain_mem[9'h105], t_plain_mem[9'h104]} !== 16'ha323 ||
        {t_plain_mem[9'h107], t_plain_mem[9'h106]} !== save_hi_plain) begin
      $display("CHECK_FAIL: t_plain W mem mismatch 100=%04x 102=%04x 104=%04x 106=%04x(exp %04x)",
               {t_plain_mem[9'h101], t_plain_mem[9'h100]},
               {t_plain_mem[9'h103], t_plain_mem[9'h102]},
               {t_plain_mem[9'h105], t_plain_mem[9'h104]},
               {t_plain_mem[9'h107], t_plain_mem[9'h106]}, save_hi_plain);
      $finish;
    end

    // Write shape check on read_side_effects target: 0x200fe, 4 beats of 2B
    t_rse_aw_cnt = 0;
    save_hi_rse = {t_rse_mem[9'h107], t_rse_mem[9'h106]};
    s0_reset_b;
    s0_write_burst(2'd1, 32'h0002_00fe, 8'd3, 3'd1, 4'd0, 8'hb0);
    repeat (140) @(posedge clk_d0);
    if (s0_b_id1 != 1 || s0_b1_resp != 3 || s0_b_other != 0) begin
      $display("CHECK_FAIL: t_rse W B mismatch b1=%0d r1=%0d other=%0d",
               s0_b_id1, s0_b1_resp, s0_b_other);
      $finish;
    end
    if (t_rse_aw_cnt != 3 ||
        t_rse_aw_addrs[0] != 32'h0000_0100 || t_rse_aw_lens[0] != 8'd0 || t_rse_aw_sizes[0] != 3'd1 ||
        t_rse_aw_addrs[1] != 32'h0000_0102 || t_rse_aw_lens[1] != 8'd0 || t_rse_aw_sizes[1] != 3'd1 ||
        t_rse_aw_addrs[2] != 32'h0000_0104 || t_rse_aw_lens[2] != 8'd0 || t_rse_aw_sizes[2] != 3'd1) begin
      $display("CHECK_FAIL: t_rse AW shape cnt=%0d p0=(0x%x,%0d,%0d) p1=(0x%x,%0d,%0d) p2=(0x%x,%0d,%0d)",
               t_rse_aw_cnt,
               t_rse_aw_addrs[0], t_rse_aw_lens[0], t_rse_aw_sizes[0],
               t_rse_aw_addrs[1], t_rse_aw_lens[1], t_rse_aw_sizes[1],
               t_rse_aw_addrs[2], t_rse_aw_lens[2], t_rse_aw_sizes[2]);
      $finish;
    end
    if ({t_rse_mem[9'h101], t_rse_mem[9'h100]} !== 16'hb131 ||
        {t_rse_mem[9'h103], t_rse_mem[9'h102]} !== 16'hb232 ||
        {t_rse_mem[9'h105], t_rse_mem[9'h104]} !== 16'hb333 ||
        {t_rse_mem[9'h107], t_rse_mem[9'h106]} !== save_hi_rse) begin
      $display("CHECK_FAIL: t_rse W mem mismatch 100=%04x 102=%04x 104=%04x 106=%04x(exp %04x)",
               {t_rse_mem[9'h101], t_rse_mem[9'h100]},
               {t_rse_mem[9'h103], t_rse_mem[9'h102]},
               {t_rse_mem[9'h105], t_rse_mem[9'h104]},
               {t_rse_mem[9'h107], t_rse_mem[9'h106]}, save_hi_rse);
      $finish;
    end

    // Long hole-to-mapped write (16 hole beats + 3 mapped beats from 0x100e0)
    t_plain_aw_cnt = 0;
    s0_reset_b;
    s0_write_burst(2'd1, 32'h0001_00e0, 8'd18, 3'd1, 4'd0, 8'hc0);
    repeat (200) @(posedge clk_d0);
    if (s0_b_id1 != 1 || s0_b1_resp != 3 || s0_b_other != 0 || t_plain_aw_cnt != 3 ||
        t_plain_aw_addrs[0] != 32'h0000_0100 || t_plain_aw_lens[0] != 8'd0 || t_plain_aw_sizes[0] != 3'd1 ||
        t_plain_aw_addrs[1] != 32'h0000_0102 || t_plain_aw_lens[1] != 8'd0 || t_plain_aw_sizes[1] != 3'd1 ||
        t_plain_aw_addrs[2] != 32'h0000_0104 || t_plain_aw_lens[2] != 8'd0 || t_plain_aw_sizes[2] != 3'd1) begin
      $display("CHECK_FAIL: t_plain long W b1=%0d r1=%0d other=%0d aw_cnt=%0d p0=(0x%x,%0d,%0d)",
               s0_b_id1, s0_b1_resp, s0_b_other, t_plain_aw_cnt,
               t_plain_aw_addrs[0], t_plain_aw_lens[0], t_plain_aw_sizes[0]);
      $finish;
    end
"""
    if long_tail:
        read_checks, write_checks = long_tail_checks(phase), ""
    return f"""`timescale 1ps/1ps
module tb;
  reg clk_d0 = 1'b0;
  always #4000 clk_d0 = ~clk_d0;
  reg reset_n = 1'b0;

{chr(10).join(decls)}

  {top} dut (
{','.join(chr(10) + c for c in conns)}
  );

  // The targets take no new write while lt_aw_hold counts down.
  integer lt_aw_hold = 0;
{axi_capture_target_v2k("t_plain", seen, 0x30)}
{axi_capture_target_v2k("t_rse", seen, 0x70)}

  integer s0_b_id1 = 0, s0_b_other = 0, s0_b1_resp = -1;
  reg [15:0] save_hi_plain, save_hi_rse;
  integer lt_n, lt_k, lt_hold = 0, lt_beats = 0;
  integer lt_plain_done = 0, lt_rse_done = 0;
  reg lt_arm = 1'b0;
  reg [7:0] lt_byte;
  reg [7:0] lt_mem [0:511];
  // B stalls for lt_hold cycles, or for 400 cycles from the next target AW when lt_arm is set.
  always @(posedge clk_d0) begin
    if (lt_arm && (t_plain_awvalid || t_rse_awvalid)) begin
      lt_arm = 1'b0;
      lt_hold = 400;
    end
    s0_bready <= lt_hold == 0;
    if (lt_hold > 0) lt_hold = lt_hold - 1;
    if (lt_aw_hold > 0) lt_aw_hold = lt_aw_hold - 1;
    if (!s0_bvalid) begin
      lt_plain_done <= t_plain_b_cnt;
      lt_rse_done <= t_rse_b_cnt;
    end
    if (s0_rvalid && s0_rready) lt_beats = lt_beats + 1;
  end
  always @(posedge clk_d0) begin
    if (reset_n && s0_bvalid && s0_bready) begin
      if (s0_bid == 2'd1) begin
        s0_b_id1 <= s0_b_id1 + 1;
        if (s0_b1_resp < 0) s0_b1_resp <= s0_bresp;
      end else begin
        s0_b_other <= s0_b_other + 1;
      end
    end
  end

  task s0_reset_b;
    begin
      s0_b_id1 = 0; s0_b_other = 0; s0_b1_resp = -1;
    end
  endtask

  task s0_write_burst;
    input [1:0] id;
    input [31:0] addr;
    input [7:0] blen;
    input [2:0] bsize;
    input [3:0] bcache;
    input [7:0] seed;
    integer i, to;
    reg [31:0] cur_a;
    reg [7:0] b_hi, b_lo;
    begin
      @(posedge clk_d0);
      s0_awvalid <= 1'b1;
      s0_awid    <= id;
      s0_awaddr  <= addr;
      s0_awlen   <= blen;
      s0_awsize  <= bsize;
      s0_awburst <= 2'b01;
      s0_awcache <= bcache;
      s0_awprot  <= 3'b000;
      to = 0;
      @(posedge clk_d0);
      while (!s0_awready) begin
        to = to + 1;
        if (to > 600) begin $display("CHECK_FAIL: shape AW timeout"); $finish; end
        @(posedge clk_d0);
      end
      s0_awvalid <= 1'b0;
      cur_a = addr;
      for (i = 0; i <= blen; i = i + 1) begin
        b_hi = seed + i[7:0];
        b_lo = b_hi ^ 8'h80;
        s0_wvalid <= 1'b1;
        s0_wlast  <= (i == blen);
        if (cur_a[1]) begin
          s0_wdata <= {{b_hi, b_lo, 16'h0000}};
          s0_wstrb <= 4'b1100;
        end else begin
          s0_wdata <= {{16'h0000, b_hi, b_lo}};
          s0_wstrb <= 4'b0011;
        end
        to = 0;
        @(posedge clk_d0);
        while (!s0_wready) begin
          to = to + 1;
          if (to > 600) begin $display("CHECK_FAIL: shape W timeout beat=%0d", i); $finish; end
          @(posedge clk_d0);
        end
        cur_a = (cur_a & ~((32'd1 << bsize) - 32'd1)) + (32'd1 << bsize);
      end
      s0_wvalid <= 1'b0;
      s0_wlast  <= 1'b0;
    end
  endtask

  task s0_read_burst;
    input [1:0] id;
    input [31:0] addr;
    input [7:0] blen;
    input [2:0] bsize;
    input [3:0] bcache;
    input [31:0] map_base;
    input integer stall_cyc;
    input use_rse;
    integer to, sc, beat;
    reg [31:0] cur_a;
    reg [15:0] exp_h, got_h;
    reg mapped;
    begin
      @(posedge clk_d0);
      if (stall_cyc > 0) s0_rready <= 1'b0;
      s0_arvalid <= 1'b1;
      s0_arid    <= id;
      s0_araddr  <= addr;
      s0_arlen   <= blen;
      s0_arsize  <= bsize;
      s0_arburst <= 2'b01;
      s0_arcache <= bcache;
      s0_arprot  <= 3'b000;
      to = 0;
      @(posedge clk_d0);
      while (!s0_arready) begin
        to = to + 1;
        if (to > 600) begin $display("CHECK_FAIL: shape AR timeout"); $finish; end
        @(posedge clk_d0);
      end
      s0_arvalid <= 1'b0;
      if (stall_cyc > 0) begin
        for (sc = 0; sc < stall_cyc; sc = sc + 1) @(posedge clk_d0);
        s0_rready <= 1'b1;
      end
      beat = 0;
      to = 0;
      cur_a = addr;
      while (beat <= blen) begin
        if (s0_rvalid && s0_rready) begin
          mapped = (cur_a >= map_base) && (cur_a < map_base + 32'h{map_size:08x});
          if (s0_rid !== id || s0_rresp !== (mapped ? 2'b00 : 2'b11) || s0_rlast !== (beat == blen)) begin
            $display("CHECK_FAIL: shape R ctrl mismatch beat=%0d addr=0x%08x rid=%0d resp=%0d last=%0d",
                     beat, cur_a, s0_rid, s0_rresp, s0_rlast);
            $finish;
          end
          if (mapped) begin
            exp_h = use_rse ? {{t_rse_mem[cur_a[8:0] + 9'd1], t_rse_mem[cur_a[8:0]]}}
                            : {{t_plain_mem[cur_a[8:0] + 9'd1], t_plain_mem[cur_a[8:0]]}};
            got_h = cur_a[1] ? s0_rdata[31:16] : s0_rdata[15:0];
            if (got_h !== exp_h) begin
              $display("CHECK_FAIL: shape R data mismatch beat=%0d addr=0x%08x got=0x%04x exp=0x%04x",
                       beat, cur_a, got_h, exp_h);
              $finish;
            end
          end
          cur_a = (cur_a & ~((32'd1 << bsize) - 32'd1)) + (32'd1 << bsize);
          beat = beat + 1;
          to = 0;
        end else begin
          to = to + 1;
          if (to > 600) begin $display("CHECK_FAIL: shape R timeout beat=%0d", beat); $finish; end
        end
        @(posedge clk_d0);
      end
    end
  endtask

  initial begin
    repeat (10) @(posedge clk_d0);
    reset_n <= 1'b1;
    repeat (20) @(posedge clk_d0);
{read_checks}{write_checks}
    $display("CHECK_PASS");
    $finish;
  end
endmodule
"""


def run_shape_case(cli, work_root, label, phase, engine, sim_config):
    long_tail = label == "long_tail"
    cfg = cfg_long_tail() if long_tail else cfg_target_shape()
    work = Path(tempfile.mkdtemp(prefix=f"{label}-", dir=work_root))
    cfg_path = work / "config.yaml"
    cfg_path.write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")
    gen = subprocess.run(
        [cli, "generate", str(cfg_path), "--out-dir", str(work / "rtl")],
        capture_output=True, text=True, timeout=120,
    )
    assert gen.returncode == 0, gen.stderr + gen.stdout
    mapping = json.loads(next((work / "rtl").glob("*.map.json")).read_text(encoding="utf-8"))
    (work / "network.v").write_text(
        generated_rtl(work / "rtl" / (mapping["module"] + ".v")), encoding="utf-8"
    )
    (work / "tb.sv").write_text(build_shape_tb(mapping, phase, long_tail), encoding="utf-8")
    res = Simulation(
        work, "network.v", engine=engine, config=sim_config,
        compile_timeout=240, run_timeout=120,
    ).run()
    assert res.returncode == 0, f"[{label}] " + res.stdout[-6000:]


def build_tb(mapping, inits, tgt_clk, d1_half_ps, max_out, phase):
    decls, conns, seen = port_wiring(mapping)
    top = mapping["module"]
    clk_decls = "  reg clk_d0 = 1'b0;\n  always #4000 clk_d0 = ~clk_d0;\n"
    if tgt_clk == "clk_d1":
        clk_decls += f"  reg clk_d1 = 1'b0;\n  always #{d1_half_ps} clk_d1 = ~clk_d1;\n"
    init_tasks = "\n".join(
        initiator_tasks_v2k(name, seen, idx, max_out, phase)
        for idx, name in enumerate(inits)
    )
    calls = "\n".join(f"    {name}_exercise;" for name in inits)
    return f"""`timescale 1ps/1ps
module tb;
{clk_decls}  reg reset_n = 1'b0;

{chr(10).join(decls)}

  {top} dut (
{','.join(chr(10) + c for c in conns)}
  );

{axi_byte_target_v2k(seen, tgt_clk)}
{init_tasks}

  initial begin
    repeat (10) @(posedge clk_d0);
    reset_n <= 1'b1;
    repeat (20) @(posedge clk_d0);
{calls}
    $display("CHECK_PASS");
    $finish;
  end
endmodule
"""


def run_case(cli, work_root, label, cfg, inits, tgt_clk, d1_half_ps, max_out,
             phase, engine, sim_config):
    work = Path(tempfile.mkdtemp(prefix=f"{label}-", dir=work_root))
    cfg_path = work / "config.yaml"
    cfg_path.write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")
    gen = subprocess.run(
        [cli, "generate", str(cfg_path), "--out-dir", str(work / "rtl")],
        capture_output=True, text=True, timeout=120,
    )
    assert gen.returncode == 0, gen.stderr + gen.stdout
    mapping = json.loads(next((work / "rtl").glob("*.map.json")).read_text(encoding="utf-8"))
    (work / "network.v").write_text(
        generated_rtl(work / "rtl" / (mapping["module"] + ".v")), encoding="utf-8"
    )
    (work / "tb.sv").write_text(
        build_tb(mapping, inits, tgt_clk, d1_half_ps, max_out, phase), encoding="utf-8"
    )
    res = Simulation(
        work, "network.v", engine=engine, config=sim_config,
        compile_timeout=240, run_timeout=120,
    ).run()
    assert res.returncode == 0, f"[{label}] " + res.stdout[-6000:]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--phase", choices=("all", "writes", "reads"), default="all")
    parser.add_argument("--case", action="append", help="Run only named cases")
    add_arguments(parser)
    args = parser.parse_args()

    work_root = args.work.resolve()
    work_root.mkdir(parents=True, exist_ok=True)
    cases = [
        ("async_protocols", cfg_async_protocols, [n for n, _, _ in PROTOCOLS],
         "clk_d1", 6500, 2),
        ("sync_4hop", cfg_sync_4hop, ["s0"], "clk_d0", 4000, 2),
        ("mo8_async", cfg_mo8_async, ["s0"], "clk_d1", 8000, 8),
    ]
    selected = set(args.case) if args.case else None
    ran = 0
    for label, builder, inits, tgt_clk, d1_half_ps, max_out in cases:
        if selected and label not in selected:
            continue
        run_case(args.cli, work_root, label, builder(), inits, tgt_clk, d1_half_ps,
                 max_out, args.phase, args.sim, args.sim_config)
        ran += 1
    for label in ("target_shape", "long_tail"):
        if selected and label not in selected:
            continue
        run_shape_case(args.cli, work_root, label, args.phase, args.sim, args.sim_config)
        ran += 1
    assert ran > 0, f"No case matched {selected}"


if __name__ == "__main__":
    main()
