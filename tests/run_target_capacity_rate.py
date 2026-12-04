#!/usr/bin/env python3
"""Measure AXI4 read throughput and latency across capacity, WRAP mix and direct modes."""

import argparse
from fractions import Fraction
import json
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import sim_engine


CAPACITIES = (16, 32, 64, 128)
DELAYS = (50, 200)
INIT_OUTSTANDING = 64
BURST_BYTES = 64
DATA_BITS = 256
LINK_WORD_BYTES = 32
CLOCK_PERIOD_PS = 1000
WRAP_FRACTIONS = (
    ("3.125%", 1, 32),
    ("6.25%", 1, 16),
    ("12.5%", 1, 8),
    ("25%", 1, 4),
    ("100%", 1, 1),
)
# Per-point (bytes, max_cycles, max_ret_tail_cycles) gates for joined and direct modes.
JOINED_RATE_GATES = {
    (16, 50): (16384, 864, 2),
    (16, 200): (16384, 3264, 2),
    (32, 50): (16384, 512, 2),
    (32, 200): (16384, 1632, 2),
    (64, 50): (16384, 512, 2),
    (64, 200): (16384, 816, 2),
    (128, 50): (32768, 1024, 2),
    (128, 200): (32768, 1624, 2),
}
DIRECT_RATE_GATES = {
    (32, 50): (16384, 512, 1),
    (32, 200): (16384, 1624, 1),
    (64, 50): (16384, 512, 1),
    (64, 200): (16384, 812, 1),
    (128, 50): (32768, 1024, 1),
    (128, 200): (32768, 1616, 1),
}


def build_network_config(k, data_bits=DATA_BITS, direct=False):
    """Build a single-initiator single-target AXI4 network with 32-byte link words."""
    target = {
        "name": "t0",
        "clock_domain": "main",
        "protocol": "axi4",
        "data_width": data_bits,
        "attributes": "amba",
        "len_width": 8,
        "max_outstanding": k,
        "mappings": [{"base": "0x0", "size": "0x1000000"}],
    }
    if direct:
        # Read-only zero-ID AXI4 target selects response_direct across all widths and K=32/64/128.
        target["access"] = "read_only"
        target["id_width"] = 0
    return {
        "schema_version": 10,
        "name": f"cap_rate_{'dir_' if direct else ''}k{k}",
        "address_width": 32,
        "arbitration": {"policy": "round_robin"},
        "reset_ports": [{"name": "reset_n"}],
        "test_ports": [{"name": "test"}],
        "clock_domains": [
            {"name": "main", "clock_port": "clk_main", "reset_port": "reset_n", "test_port": "test"},
        ],
        "initiators": [
            {
                "name": "s0",
                "clock_domain": "main",
                "protocol": "axi4",
                "data_width": data_bits,
                "id_width": 4,
                "len_width": 8,
                "max_outstanding": INIT_OUTSTANDING,
            }
        ],
        "targets": [target],
        "connectivity": "all",
        "topology": {
            "request": {
                "nodes": [{"name": "r0", "clock_domain": "main", "transport_word_bytes": LINK_WORD_BYTES}],
                "links": [],
                "entries": [{"endpoint": "s0", "node": "r0"}],
                "exits": [{"endpoint": "t0", "node": "r0"}],
            },
            "response": {
                "nodes": [{"name": "s0_n", "clock_domain": "main", "transport_word_bytes": LINK_WORD_BYTES}],
                "links": [],
                "entries": [{"endpoint": "t0", "node": "s0_n"}],
                "exits": [{"endpoint": "s0", "node": "s0_n"}],
            },
        },
        "output": {"backend": "verilog", "language": "verilog_2001"},
    }


def build_wrap_mix_config(src_bits, tgt_bits, k=64, extra_wide_src=False):
    """Build a cross-width network for single-narrow-source WRAP mix or wide competition."""
    link_bytes = min(32, max(src_bits // 8, 8))
    initiators = [
        {
            "name": "s0",
            "clock_domain": "main",
            "protocol": "axi4",
            "data_width": src_bits,
            "id_width": 4,
            "len_width": 8,
            "max_outstanding": 64,
        }
    ]
    if extra_wide_src:
        initiators.append(
            {
                "name": "s1",
                "clock_domain": "main",
                "protocol": "axi4",
                "data_width": tgt_bits,
                "id_width": 4,
                "len_width": 8,
                "max_outstanding": 64,
            }
        )
    return {
        "schema_version": 10,
        "name": f"cap_wmix_{src_bits}_{tgt_bits}_k{k}{'_comp' if extra_wide_src else ''}",
        "address_width": 32,
        "arbitration": {"policy": "round_robin"},
        "reset_ports": [{"name": "reset_n"}],
        "test_ports": [{"name": "test"}],
        "clock_domains": [
            {"name": "main", "clock_port": "clk_main", "reset_port": "reset_n", "test_port": "test"},
        ],
        "initiators": initiators,
        "targets": [
            {
                "name": "t0",
                "clock_domain": "main",
                "protocol": "axi4",
                "data_width": tgt_bits,
                "attributes": "amba",
                "len_width": 8,
                "max_outstanding": k,
                "mappings": [{"base": "0x0", "size": "0x1000000"}],
            }
        ],
        "connectivity": "all",
        "transport": {"transport_word_bytes": link_bytes},
        "output": {"backend": "verilog", "language": "verilog_2001"},
    }


def build_traffic_yaml(delay_cycles):
    """Build the traffic matrix matching one 64-byte read stream at 1 GHz."""
    return "\n".join([
        "traffic_version: 1",
        "flows:",
        "  - name: s0_reads",
        "    initiator: s0",
        "    direction: read",
        "    rate: 100 M/s",
        f"    bytes: {BURST_BYTES}",
        f"    alignment: {BURST_BYTES}",
        "    addresses:",
        "      - {base: 0x0, size: 0x100000}",
        "targets:",
        f"  - {{name: t0, occupancy_ns: {delay_cycles}, responses: contiguous}}",
        "clocks:",
        f"  - {{clock_domain: main, period_ps: {CLOCK_PERIOD_PS}}}",
        "",
    ])


def render_tb(mapping, k, delay_cycles, data_bits=DATA_BITS):
    """Render a zero-bubble streaming read testbench with constant target delay."""
    top = mapping["module"]
    ports = mapping["ports"]
    beat_bytes = data_bits // 8
    beats = BURST_BYTES // beat_bytes
    arlen = beats - 1
    arsize = beat_bytes.bit_length() - 1
    warmup = max(64, 2 * k)
    measure = max(256, 4 * k)
    total_reads = warmup + measure + max(k, INIT_OUTSTANDING) + 32
    q_depth = max(256, 2 * k)
    first_beat_delay = delay_cycles - arlen

    wire_decls = []
    conns = []
    init_inputs = []
    for p in ports:
        name = p["name"]
        w = int(p["width"])
        d = p["direction"]
        rng = f"[{w - 1}:0] " if w > 1 else ""
        if d == "input":
            if name in ("clk_main", "reset_n", "test"):
                wire_decls.append(f"  reg {name};")
                if name == "test":
                    init_inputs.append("    test = 1'b0;")
            elif name in (
                "nl_i_s0_arvalid", "nl_i_s0_arid", "nl_i_s0_araddr", "nl_i_s0_arlen",
                "nl_i_s0_arsize", "nl_i_s0_arburst", "nl_i_s0_rready",
                "nl_t_t0_arready", "nl_t_t0_rvalid", "nl_t_t0_rid", "nl_t_t0_rdata",
                "nl_t_t0_rresp", "nl_t_t0_rlast",
            ):
                wire_decls.append(f"  wire {rng}{name};")
            else:
                wire_decls.append(f"  reg {rng}{name};")
                init_inputs.append(f"    {name} = {w}'d0;")
        else:
            wire_decls.append(f"  wire {rng}{name};")
        conns.append(f"    .{name}({name})")

    port_widths = {p["name"]: int(p["width"]) for p in ports}
    s_id_w = port_widths["nl_i_s0_arid"]
    has_t_id = "nl_t_t0_arid" in port_widths
    t_id_w = port_widths["nl_t_t0_arid"] if has_t_id else s_id_w
    t_rid_assign = "  assign nl_t_t0_rid     = tq_id[tq_head];" if has_t_id else ""
    t_ar_id_expr = "nl_t_t0_arid" if has_t_id else f"nl_t_t0_araddr[{6 + s_id_w - 1}:6]"
    words32 = data_bits // 32

    return f"""`timescale 1ns/1ps
module tb;
{chr(10).join(wire_decls)}

  {top} dut (
{",".join(chr(10) + c for c in conns)}
  );

  function [{data_bits - 1}:0] fill_word;
    input [31:0] addr;
    integer word_idx;
    begin
      fill_word = {data_bits}'d0;
      for (word_idx = 0; word_idx < {words32}; word_idx = word_idx + 1)
        fill_word[word_idx * 32 +: 32] = addr ^ (word_idx * 32'h9e3779b1) ^ 32'h5a17c3d5;
    end
  endfunction

  integer cyc;
  integer issued;
  integer completed;
  integer t_start;
  integer t_end;
  integer sum_burst_cyc;
  integer sum_first_cyc;
  integer sum_tgt_first_cyc;
  integer sum_tgt_last_cyc;
  integer sum_ret_tail_cyc;
  integer burst_samples;
  integer tgt_samples;

  localparam ID_COUNT = {1 << s_id_w};
  localparam ID_Q = 128;
  integer id_issue_cyc [0:ID_COUNT*ID_Q-1];
  integer id_tgt_rlast_cyc [0:ID_COUNT*ID_Q-1];
  reg [31:0] id_addr [0:ID_COUNT*ID_Q-1];
  integer id_head [0:ID_COUNT-1];
  integer id_tail [0:ID_COUNT-1];
  integer id_tlast [0:ID_COUNT-1];
  integer id_cnt [0:ID_COUNT-1];
  integer id_beat [0:ID_COUNT-1];

  wire [{s_id_w - 1}:0] cur_ar_id = issued[{s_id_w - 1}:0];
  wire [31:0] cur_ar_addr = {{8'd0, issued[17:0], 6'd0}};

  assign nl_i_s0_arvalid = reset_n && (issued < {total_reads}) && (completed < {warmup + measure});
  assign nl_i_s0_arid    = cur_ar_id;
  assign nl_i_s0_araddr  = cur_ar_addr;
  assign nl_i_s0_arlen   = 8'd{arlen};
  assign nl_i_s0_arsize  = 3'd{arsize};
  assign nl_i_s0_arburst = 2'd1;
  assign nl_i_s0_rready  = 1'b1;

  localparam TQ = {q_depth};
  reg [{t_id_w - 1}:0] tq_id [0:TQ-1];
  reg [31:0] tq_addr [0:TQ-1];
  reg [7:0] tq_len [0:TQ-1];
  reg [7:0] tq_beat [0:TQ-1];
  integer tq_ar_cyc [0:TQ-1];
  integer tq_ready [0:TQ-1];
  integer tq_head;
  integer tq_tail;
  integer tq_cnt;
  integer peak_tgt;

  wire t_can_send = reset_n && (tq_cnt > 0) && (cyc >= tq_ready[tq_head]);
  wire [31:0] t_cur_addr = tq_addr[tq_head] + (tq_beat[tq_head] * {beat_bytes});

  assign nl_t_t0_arready = reset_n && (tq_cnt < TQ);
  assign nl_t_t0_rvalid  = t_can_send;
{t_rid_assign}
  assign nl_t_t0_rdata   = fill_word(t_cur_addr);
  assign nl_t_t0_rresp   = 2'd0;
  assign nl_t_t0_rlast   = (tq_beat[tq_head] == tq_len[tq_head]);

  integer idx_i;
  integer r_id_idx;
  integer r_slot;
  integer t_rid_idx;
  reg [31:0] exp_addr;
  reg [{data_bits - 1}:0] exp_data;

  always @(posedge clk_main or negedge reset_n) begin
    if (!reset_n) begin
      cyc <= 0;
      issued <= 0;
      completed <= 0;
      t_start <= -1;
      t_end <= -1;
      sum_burst_cyc <= 0;
      sum_first_cyc <= 0;
      sum_tgt_first_cyc <= 0;
      sum_tgt_last_cyc <= 0;
      sum_ret_tail_cyc <= 0;
      burst_samples <= 0;
      tgt_samples <= 0;
      tq_head <= 0;
      tq_tail <= 0;
      tq_cnt <= 0;
      peak_tgt <= 0;
      for (idx_i = 0; idx_i < ID_COUNT; idx_i = idx_i + 1) begin
        id_head[idx_i] <= 0;
        id_tail[idx_i] <= 0;
        id_tlast[idx_i] <= 0;
        id_cnt[idx_i] <= 0;
        id_beat[idx_i] <= 0;
      end
    end else begin
      cyc <= cyc + 1;

      if (nl_i_s0_arvalid && nl_i_s0_arready) begin
        if (id_cnt[cur_ar_id] >= ID_Q) begin
          $display("ASSERT_FAIL: id queue overflow id=%0d", cur_ar_id);
          $finish(1);
        end
        id_issue_cyc[cur_ar_id * ID_Q + id_tail[cur_ar_id]] <= cyc;
        id_addr[cur_ar_id * ID_Q + id_tail[cur_ar_id]] <= cur_ar_addr;
        id_tail[cur_ar_id] <= (id_tail[cur_ar_id] + 1) % ID_Q;
        id_cnt[cur_ar_id] <= id_cnt[cur_ar_id] + 1;
        issued <= issued + 1;
      end

      if (nl_i_s0_rvalid && nl_i_s0_rready) begin
        r_id_idx = nl_i_s0_rid;
        if (id_cnt[r_id_idx] <= 0) begin
          $display("ASSERT_FAIL: unexpected R rid=%0d cyc=%0d", r_id_idx, cyc);
          $finish(1);
        end
        if (nl_i_s0_rresp !== 2'd0) begin
          $display("ASSERT_FAIL: non-OKAY rresp=%0d rid=%0d", nl_i_s0_rresp, r_id_idx);
          $finish(1);
        end
        r_slot = r_id_idx * ID_Q + id_head[r_id_idx];
        exp_addr = id_addr[r_slot] + (id_beat[r_id_idx] * {beat_bytes});
        exp_data = fill_word(exp_addr);
        if (nl_i_s0_rdata !== exp_data) begin
          $display("ASSERT_FAIL: RDATA mismatch rid=%0d beat=%0d addr=%08x got=%08x exp=%08x",
                   r_id_idx, id_beat[r_id_idx], exp_addr, nl_i_s0_rdata[31:0], exp_data[31:0]);
          $finish(1);
        end
        if (id_beat[r_id_idx] == 0 && completed >= {warmup} && completed < {warmup + measure})
          sum_first_cyc <= sum_first_cyc + (cyc - id_issue_cyc[r_slot]);
        if (nl_i_s0_rlast) begin
          if (id_beat[r_id_idx] != {arlen}) begin
            $display("ASSERT_FAIL: early RLAST beat=%0d exp=%0d", id_beat[r_id_idx], {arlen});
            $finish(1);
          end
          id_head[r_id_idx] <= (id_head[r_id_idx] + 1) % ID_Q;
          id_beat[r_id_idx] <= 0;
          if (!(nl_i_s0_arvalid && nl_i_s0_arready && cur_ar_id == nl_i_s0_rid))
            id_cnt[r_id_idx] <= id_cnt[r_id_idx] - 1;
          else
            id_cnt[r_id_idx] <= id_cnt[r_id_idx];
          if (completed + 1 == {warmup})
            t_start <= cyc;
          if (completed >= {warmup} && completed < {warmup + measure}) begin
            sum_burst_cyc <= sum_burst_cyc + (cyc - id_issue_cyc[r_slot]);
            sum_ret_tail_cyc <= sum_ret_tail_cyc + (cyc - id_tgt_rlast_cyc[r_slot]);
            burst_samples <= burst_samples + 1;
          end
          if (completed + 1 == {warmup + measure})
            t_end <= cyc;
          completed <= completed + 1;
        end else begin
          if (id_beat[r_id_idx] >= {arlen}) begin
            $display("ASSERT_FAIL: missing RLAST beat=%0d", id_beat[r_id_idx]);
            $finish(1);
          end
          id_beat[r_id_idx] <= id_beat[r_id_idx] + 1;
        end
      end

      if (nl_t_t0_arvalid && nl_t_t0_arready) begin
        tq_id[tq_tail] <= {t_ar_id_expr};
        tq_addr[tq_tail] <= nl_t_t0_araddr;
        tq_len[tq_tail] <= nl_t_t0_arlen;
        tq_beat[tq_tail] <= 8'd0;
        tq_ar_cyc[tq_tail] <= cyc;
        tq_ready[tq_tail] <= cyc + {first_beat_delay};
        tq_tail <= (tq_tail + 1) % TQ;
      end
      if (nl_t_t0_rvalid && nl_t_t0_rready) begin
        if (tq_beat[tq_head] == 8'd0 && completed >= {warmup} && completed < {warmup + measure})
          sum_tgt_first_cyc <= sum_tgt_first_cyc + (cyc - tq_ar_cyc[tq_head]);
        if (nl_t_t0_rlast) begin
          t_rid_idx = tq_id[tq_head] & (ID_COUNT - 1);
          id_tgt_rlast_cyc[t_rid_idx * ID_Q + id_tlast[t_rid_idx]] <= cyc;
          id_tlast[t_rid_idx] <= (id_tlast[t_rid_idx] + 1) % ID_Q;
          if (completed >= {warmup} && completed < {warmup + measure}) begin
            sum_tgt_last_cyc <= sum_tgt_last_cyc + (cyc - tq_ar_cyc[tq_head]);
            tgt_samples <= tgt_samples + 1;
          end
          tq_head <= (tq_head + 1) % TQ;
        end else begin
          tq_beat[tq_head] <= tq_beat[tq_head] + 8'd1;
        end
      end
      if ((nl_t_t0_arvalid && nl_t_t0_arready) && !(nl_t_t0_rvalid && nl_t_t0_rready && nl_t_t0_rlast)) begin
        tq_cnt <= tq_cnt + 1;
        if (tq_cnt + 1 > peak_tgt)
          peak_tgt <= tq_cnt + 1;
      end else if (!(nl_t_t0_arvalid && nl_t_t0_arready) && (nl_t_t0_rvalid && nl_t_t0_rready && nl_t_t0_rlast)) begin
        tq_cnt <= tq_cnt - 1;
      end
      if (tq_cnt > {k}) begin
        $display("ASSERT_FAIL: target live %0d exceeded K=%0d", tq_cnt, {k});
        $finish(1);
      end
    end
  end

  initial clk_main = 1'b0;
  always #5 clk_main = ~clk_main;

  integer guard;
  initial begin
{chr(10).join(init_inputs)}
    reset_n = 1'b0;
    repeat (6) @(posedge clk_main);
    reset_n = 1'b1;
    guard = 0;
    while (completed < {warmup + measure} && guard < 30000) begin
      @(posedge clk_main);
      guard = guard + 1;
    end
    if (completed < {warmup + measure} || t_start < 0 || t_end <= t_start) begin
      $display("ASSERT_FAIL: timeout completed=%0d/%0d t_start=%0d t_end=%0d peak_tgt=%0d",
               completed, {warmup + measure}, t_start, t_end, peak_tgt);
      $finish(1);
    end
    $display("CAPACITY_PASS k={k} delay={delay_cycles} measure={measure} bytes=%0d cycles=%0d burst_sum=%0d first_sum=%0d tgt_first=%0d tgt_last=%0d ret_tail=%0d burst_n=%0d tgt_n=%0d peak_tgt=%0d",
             {measure * BURST_BYTES}, t_end - t_start, sum_burst_cyc, sum_first_cyc,
             sum_tgt_first_cyc, sum_tgt_last_cyc, sum_ret_tail_cyc, burst_samples, tgt_samples, peak_tgt);
    $finish(0);
  end
endmodule
"""


def render_wrap_mix_tb(mapping, src_bits, tgt_bits, k, delay_cycles, wrap_num, wrap_den,
                       warmup=64, measure=256):
    """Render a cross-width WRAP-mix throughput and latency testbench."""
    top = mapping["module"]
    ports = mapping["ports"]
    src_bytes = src_bits // 8
    tgt_bytes = tgt_bits // 8
    ratio = tgt_bytes // src_bytes
    src_size = src_bytes.bit_length() - 1
    # Multi-word narrow burst = 2 target words = 2*ratio narrow beats (always 8 for 1:4 ratio).
    beats = 2 * ratio
    arlen = beats - 1
    burst_bytes = beats * src_bytes
    total_reads = warmup + measure + 96
    q_depth = max(256, 2 * k)

    wire_decls = []
    conns = []
    init_inputs = []
    for p in ports:
        name = p["name"]
        w = int(p["width"])
        d = p["direction"]
        rng = f"[{w - 1}:0] " if w > 1 else ""
        if d == "input":
            if name in ("clk_main", "reset_n", "test"):
                wire_decls.append(f"  reg {name};")
                if name == "test":
                    init_inputs.append("    test = 1'b0;")
            elif name in (
                "nl_i_s0_arvalid", "nl_i_s0_arid", "nl_i_s0_araddr", "nl_i_s0_arlen",
                "nl_i_s0_arsize", "nl_i_s0_arburst", "nl_i_s0_rready",
                "nl_t_t0_arready", "nl_t_t0_rvalid", "nl_t_t0_rid", "nl_t_t0_rdata",
                "nl_t_t0_rresp", "nl_t_t0_rlast",
            ):
                wire_decls.append(f"  wire {rng}{name};")
            else:
                wire_decls.append(f"  reg {rng}{name};")
                init_inputs.append(f"    {name} = {w}'d0;")
        else:
            wire_decls.append(f"  wire {rng}{name};")
        conns.append(f"    .{name}({name})")

    port_widths = {p["name"]: int(p["width"]) for p in ports}
    s_id_w = port_widths["nl_i_s0_arid"]
    t_id_w = port_widths["nl_t_t0_arid"]
    stride_shift = burst_bytes.bit_length() - 1

    return f"""`timescale 1ns/1ps
module tb;
{chr(10).join(wire_decls)}

  {top} dut (
{",".join(chr(10) + c for c in conns)}
  );

  function [7:0] byte_of;
    input [31:0] addr;
    begin
      byte_of = ((addr[7:0] * 8'd37) ^ addr[15:8] ^ addr[23:16] ^ 8'hA5);
    end
  endfunction

  function [{tgt_bits - 1}:0] fill_tgt;
    input [31:0] base_addr;
    integer b;
    reg [{tgt_bits - 1}:0] tmp;
    begin
      tmp = 0;
      for (b = 0; b < {tgt_bytes}; b = b + 1)
        tmp[b*8 +: 8] = byte_of(base_addr + b);
      fill_tgt = tmp;
    end
  endfunction

  integer cyc, issued, completed, t_start, t_end;
  integer tgt_r_beats_meas, sum_src_first, sum_src_last, sum_tgt_first, sum_tgt_last;
  integer burst_samples, tgt_samples;
  integer wrap_issued, wrap_passthru_seen;

  localparam ID_COUNT = {1 << s_id_w};
  localparam ID_Q = 128;
  integer id_issue_cyc [0:ID_COUNT*ID_Q-1];
  reg [31:0] id_addr [0:ID_COUNT*ID_Q-1];
  reg [1:0] id_burst [0:ID_COUNT*ID_Q-1];
  integer id_head [0:ID_COUNT-1], id_tail [0:ID_COUNT-1], id_cnt [0:ID_COUNT-1], id_beat [0:ID_COUNT-1];

  wire is_wrap_req = ((issued % {wrap_den}) < {wrap_num});
  wire [{s_id_w - 1}:0] cur_ar_id = issued[{s_id_w - 1}:0];
  wire [31:0] cur_base = (issued << {stride_shift}) & 32'h00FF_FFFF;
  wire [31:0] cur_ar_addr = is_wrap_req ? (cur_base + 32'd{src_bytes}) : cur_base;

  assign nl_i_s0_arvalid = reset_n && (issued < {total_reads}) && (completed < {warmup + measure});
  assign nl_i_s0_arid    = cur_ar_id;
  assign nl_i_s0_araddr  = cur_ar_addr;
  assign nl_i_s0_arlen   = 8'd{arlen};
  assign nl_i_s0_arsize  = 3'd{src_size};
  assign nl_i_s0_arburst = is_wrap_req ? 2'd2 : 2'd1;
  assign nl_i_s0_rready  = 1'b1;

  localparam TQ = {q_depth};
  reg [{t_id_w - 1}:0] tq_id [0:TQ-1];
  reg [31:0] tq_addr [0:TQ-1];
  reg [7:0] tq_len [0:TQ-1];
  reg [2:0] tq_size [0:TQ-1];
  reg [1:0] tq_burst [0:TQ-1];
  reg [7:0] tq_beat [0:TQ-1];
  integer tq_ar_cyc [0:TQ-1];
  integer tq_ready [0:TQ-1];
  integer tq_head, tq_tail, tq_cnt, peak_tgt;

  wire t_can_send = reset_n && (tq_cnt > 0) && (cyc >= tq_ready[tq_head]);
  reg [31:0] t_cur_addr, t_cont, t_base;
  always @* begin
    t_cur_addr = tq_addr[tq_head];
    if (tq_burst[tq_head] == 2'd2) begin
      t_cont = (tq_len[tq_head] + 1) * (1 << tq_size[tq_head]);
      t_base = t_cur_addr & ~(t_cont - 1);
      t_cur_addr = t_base | ((t_cur_addr + tq_beat[tq_head] * (1 << tq_size[tq_head])) & (t_cont - 1));
    end else begin
      t_cur_addr = t_cur_addr + tq_beat[tq_head] * (1 << tq_size[tq_head]);
    end
  end

  assign nl_t_t0_arready = reset_n && (tq_cnt < TQ);
  assign nl_t_t0_rvalid  = t_can_send;
  assign nl_t_t0_rid     = tq_id[tq_head];
  assign nl_t_t0_rdata   = fill_tgt(t_cur_addr & ~32'd{tgt_bytes - 1});
  assign nl_t_t0_rresp   = 2'd0;
  assign nl_t_t0_rlast   = (tq_beat[tq_head] == tq_len[tq_head]);

  integer idx_i, r_id_idx, r_slot, lane_i;
  reg [31:0] exp_addr, r_base;
  reg [7:0] gbyte, ebyte;

  always @(posedge clk_main or negedge reset_n) begin
    if (!reset_n) begin
      cyc <= 0; issued <= 0; completed <= 0; t_start <= -1; t_end <= -1;
      tgt_r_beats_meas <= 0; sum_src_first <= 0; sum_src_last <= 0;
      sum_tgt_first <= 0; sum_tgt_last <= 0; burst_samples <= 0; tgt_samples <= 0;
      wrap_issued <= 0; wrap_passthru_seen <= 0;
      tq_head <= 0; tq_tail <= 0; tq_cnt <= 0; peak_tgt <= 0;
      for (idx_i = 0; idx_i < ID_COUNT; idx_i = idx_i + 1) begin
        id_head[idx_i] <= 0; id_tail[idx_i] <= 0; id_cnt[idx_i] <= 0; id_beat[idx_i] <= 0;
      end
    end else begin
      cyc <= cyc + 1;

      if (nl_i_s0_arvalid && nl_i_s0_arready) begin
        id_issue_cyc[cur_ar_id * ID_Q + id_tail[cur_ar_id]] <= cyc;
        id_addr[cur_ar_id * ID_Q + id_tail[cur_ar_id]] <= cur_ar_addr;
        id_burst[cur_ar_id * ID_Q + id_tail[cur_ar_id]] <= is_wrap_req ? 2'd2 : 2'd1;
        id_tail[cur_ar_id] <= (id_tail[cur_ar_id] + 1) % ID_Q;
        id_cnt[cur_ar_id] <= id_cnt[cur_ar_id] + 1;
        issued <= issued + 1;
        if (is_wrap_req) wrap_issued <= wrap_issued + 1;
      end

      if (nl_i_s0_rvalid && nl_i_s0_rready) begin
        r_id_idx = nl_i_s0_rid;
        r_slot = r_id_idx * ID_Q + id_head[r_id_idx];
        exp_addr = id_addr[r_slot];
        if (id_burst[r_slot] == 2'd2) begin
          r_base = exp_addr & ~32'd{burst_bytes - 1};
          exp_addr = r_base | ((exp_addr + id_beat[r_id_idx] * {src_bytes}) & 32'd{burst_bytes - 1});
        end else begin
          exp_addr = exp_addr + id_beat[r_id_idx] * {src_bytes};
        end
        if (nl_i_s0_rresp !== 2'd0) begin
          $display("ASSERT_FAIL: wrap_mix non-OKAY rresp=%0d", nl_i_s0_rresp);
          $finish(1);
        end
        for (lane_i = 0; lane_i < {src_bytes}; lane_i = lane_i + 1) begin
          gbyte = (nl_i_s0_rdata >> (lane_i * 8)) & 8'hFF;
          ebyte = byte_of(exp_addr + lane_i);
          if (gbyte !== ebyte) begin
            $display("ASSERT_FAIL: wrap_mix RDATA mismatch rid=%0d beat=%0d addr=%08x lane=%0d got=%02x exp=%02x",
                     r_id_idx, id_beat[r_id_idx], exp_addr, lane_i, gbyte, ebyte);
            $finish(1);
          end
        end
        if (id_beat[r_id_idx] == 0 && completed >= {warmup} && completed < {warmup + measure})
          sum_src_first <= sum_src_first + (cyc - id_issue_cyc[r_slot]);
        if (nl_i_s0_rlast) begin
          if (id_beat[r_id_idx] != {arlen}) begin
            $display("ASSERT_FAIL: wrap_mix bad RLAST beat=%0d exp=%0d", id_beat[r_id_idx], {arlen});
            $finish(1);
          end
          id_head[r_id_idx] <= (id_head[r_id_idx] + 1) % ID_Q;
          id_beat[r_id_idx] <= 0;
          if (!(nl_i_s0_arvalid && nl_i_s0_arready && cur_ar_id == nl_i_s0_rid))
            id_cnt[r_id_idx] <= id_cnt[r_id_idx] - 1;
          if (completed + 1 == {warmup}) t_start <= cyc;
          if (completed >= {warmup} && completed < {warmup + measure}) begin
            sum_src_last <= sum_src_last + (cyc - id_issue_cyc[r_slot]);
            burst_samples <= burst_samples + 1;
          end
          if (completed + 1 == {warmup + measure}) t_end <= cyc;
          completed <= completed + 1;
        end else begin
          id_beat[r_id_idx] <= id_beat[r_id_idx] + 1;
        end
      end

      if (nl_t_t0_arvalid && nl_t_t0_arready) begin
        tq_id[tq_tail] <= nl_t_t0_arid;
        tq_addr[tq_tail] <= nl_t_t0_araddr;
        tq_len[tq_tail] <= nl_t_t0_arlen;
        tq_size[tq_tail] <= nl_t_t0_arsize;
        tq_burst[tq_tail] <= nl_t_t0_arburst;
        tq_beat[tq_tail] <= 8'd0;
        tq_ar_cyc[tq_tail] <= cyc;
        // Latency parameter: AR handshake to earliest first R beat.
        tq_ready[tq_tail] <= cyc + {delay_cycles};
        tq_tail <= (tq_tail + 1) % TQ;
        if (nl_t_t0_arburst == 2'd2 && nl_t_t0_arsize == 3'd{src_size} && nl_t_t0_arlen == 8'd{arlen})
          wrap_passthru_seen <= wrap_passthru_seen + 1;
      end
      if (nl_t_t0_rvalid && nl_t_t0_rready) begin
        if (completed >= {warmup} && completed < {warmup + measure}) begin
          tgt_r_beats_meas <= tgt_r_beats_meas + 1;
          if (tq_beat[tq_head] == 8'd0)
            sum_tgt_first <= sum_tgt_first + (cyc - tq_ar_cyc[tq_head]);
          if (nl_t_t0_rlast) begin
            sum_tgt_last <= sum_tgt_last + (cyc - tq_ar_cyc[tq_head]);
            tgt_samples <= tgt_samples + 1;
          end
        end
        if (nl_t_t0_rlast)
          tq_head <= (tq_head + 1) % TQ;
        else
          tq_beat[tq_head] <= tq_beat[tq_head] + 8'd1;
      end
      if ((nl_t_t0_arvalid && nl_t_t0_arready) && !(nl_t_t0_rvalid && nl_t_t0_rready && nl_t_t0_rlast)) begin
        tq_cnt <= tq_cnt + 1;
        if (tq_cnt + 1 > peak_tgt) peak_tgt <= tq_cnt + 1;
      end else if (!(nl_t_t0_arvalid && nl_t_t0_arready) && (nl_t_t0_rvalid && nl_t_t0_rready && nl_t_t0_rlast)) begin
        tq_cnt <= tq_cnt - 1;
      end
    end
  end

  initial clk_main = 1'b0;
  always #5 clk_main = ~clk_main;

  integer guard;
  initial begin
{chr(10).join(init_inputs)}
    reset_n = 1'b0;
    repeat (6) @(posedge clk_main);
    reset_n = 1'b1;
    guard = 0;
    while (completed < {warmup + measure} && guard < 120000) begin
      @(posedge clk_main);
      guard = guard + 1;
    end
    if (completed < {warmup + measure} || t_start < 0 || t_end <= t_start) begin
      $display("ASSERT_FAIL: wrap_mix timeout completed=%0d/%0d peak_tgt=%0d",
               completed, {warmup + measure}, peak_tgt);
      $finish(1);
    end
    $display("WRAPMIX_PASS bytes=%0d cycles=%0d tgt_beats=%0d peak_tgt=%0d src_first=%0d src_last=%0d tgt_first=%0d tgt_last=%0d n=%0d tn=%0d wrap_pass=%0d",
             {measure * burst_bytes}, t_end - t_start, tgt_r_beats_meas, peak_tgt,
             sum_src_first, sum_src_last, sum_tgt_first, sum_tgt_last,
             burst_samples, tgt_samples, wrap_passthru_seen);
    $finish(0);
  end
endmodule
"""


def parse_rate_pass(stdout):
    m = re.search(
        r"CAPACITY_PASS k=(\d+) delay=(\d+) measure=(\d+) bytes=(\d+) cycles=(\d+) "
        r"burst_sum=(\d+) first_sum=(\d+) tgt_first=(\d+) tgt_last=(\d+) ret_tail=(\d+) "
        r"burst_n=(\d+) tgt_n=(\d+) peak_tgt=(\d+)",
        stdout,
    )
    assert m, f"CAPACITY_PASS missing from output:\n{stdout}"
    return {
        "k": int(m.group(1)),
        "delay": int(m.group(2)),
        "measure": int(m.group(3)),
        "bytes": int(m.group(4)),
        "cycles": int(m.group(5)),
        "burst_sum": int(m.group(6)),
        "first_sum": int(m.group(7)),
        "tgt_first": int(m.group(8)),
        "tgt_last": int(m.group(9)),
        "ret_tail": int(m.group(10)),
        "burst_n": int(m.group(11)),
        "tgt_n": int(m.group(12)),
        "peak_tgt": int(m.group(13)),
    }


def parse_wrapmix_pass(stdout):
    m = re.search(
        r"WRAPMIX_PASS bytes=(\d+) cycles=(\d+) tgt_beats=(\d+) peak_tgt=(\d+) "
        r"src_first=(\d+) src_last=(\d+) tgt_first=(\d+) tgt_last=(\d+) "
        r"n=(\d+) tn=(\d+) wrap_pass=(\d+)",
        stdout,
    )
    assert m, f"WRAPMIX_PASS missing from output:\n{stdout}"
    return {
        "bytes": int(m.group(1)),
        "cycles": int(m.group(2)),
        "tgt_beats": int(m.group(3)),
        "peak_tgt": int(m.group(4)),
        "src_first": int(m.group(5)),
        "src_last": int(m.group(6)),
        "tgt_first": int(m.group(7)),
        "tgt_last": int(m.group(8)),
        "n": int(m.group(9)),
        "tn": int(m.group(10)),
        "wrap_pass": int(m.group(11)),
    }


def check_loads_report(cli, net_path, work, k, delay, direct=False):
    """Run nocloom loads and verify occupancy and link-capacity bounds."""
    traffic_path = work / f"traffic_d{delay}.yaml"
    traffic_path.write_text(build_traffic_yaml(delay), encoding="utf-8")
    out_dir = work / f"loads_k{k}_d{delay}"
    res = subprocess.run(
        [str(cli), "loads", str(net_path), "--traffic", str(traffic_path),
         "--out-dir", str(out_dir), "--format", "json"],
        capture_output=True, text=True, timeout=60, check=False,
    )
    assert res.returncode == 0, f"loads failed: {res.stdout}\n{res.stderr}"
    stem = f"nocloom_cap_rate_{'dir_' if direct else ''}k{k}"
    report = json.loads((out_dir / f"{stem}.link_loads.json").read_text(encoding="utf-8"))
    assert len(report["targets"]) == 1 and len(report["initiators"]) == 1, report
    tgt = report["targets"][0]
    ini = report["initiators"][0]
    assert tgt["name"] == "t0" and tgt["limit"] == k, tgt
    assert ini["name"] == "s0" and ini["limit"] == INIT_OUTSTANDING, ini

    exp_tgt_bps = Fraction(k * BURST_BYTES * 10**9, delay)
    exp_ini_bps = Fraction(INIT_OUTSTANDING * BURST_BYTES * 10**9, delay)
    tgt_bps = Fraction(tgt["byte_limit"]["value"])
    ini_bps = Fraction(ini["byte_limit"]["high"])
    assert tgt["byte_limit"]["status"] == "exact" and tgt_bps == exp_tgt_bps, (tgt_bps, exp_tgt_bps)
    assert ini["byte_limit"]["status"] == "bounded" and ini_bps == exp_ini_bps, (ini_bps, exp_ini_bps)

    rsp_caps = [
        Fraction(pos["byte_capacity"]["value"])
        for lnk in report["links"] if lnk["graph"] == "response"
        for pos in lnk["positions"]
    ]
    assert rsp_caps, "missing response links"
    link_bps = min(rsp_caps)
    assert link_bps == Fraction(LINK_WORD_BYTES * 10**9, 1), link_bps

    if INIT_OUTSTANDING < k:
        assert ini["limit"] < tgt["limit"] and ini_bps < tgt_bps, (ini, tgt)

    return {
        "tgt_bpc": float(tgt_bps) / 1e9,
        "ini_bpc": float(ini_bps) / 1e9,
        "link_bpc": float(link_bps) / 1e9,
        "source_tighter_than_target": ini_bps < tgt_bps,
    }


def run_rate(cli, work, args, direct=False):
    caps = (32, 64, 128) if direct else CAPACITIES
    rows = []
    json_rows = []
    for k in caps:
        cfg_dir = work / f"{'dir_' if direct else ''}k{k}"
        cfg_dir.mkdir()
        net_path = cfg_dir / "network.yaml"
        net_path.write_text(json.dumps(build_network_config(k, direct=direct), indent=2) + "\n",
                            encoding="utf-8")
        rtl_dir = cfg_dir / "rtl"
        gen = subprocess.run(
            [str(cli), "generate", str(net_path), "--out-dir", str(rtl_dir)],
            capture_output=True, text=True, timeout=180, check=False,
        )
        assert gen.returncode == 0, f"generate k={k} failed: {gen.stderr}"
        stem = f"nocloom_cap_rate_{'dir_' if direct else ''}k{k}"
        mapping = json.loads((rtl_dir / f"{stem}.map.json").read_text(encoding="utf-8"))
        rtl_text = sim_engine.generated_rtl(rtl_dir / f"{stem}.v")

        for delay in DELAYS:
            loads = check_loads_report(cli, net_path, cfg_dir, k, delay, direct=direct)
            run_dir = cfg_dir / f"sim_d{delay}"
            run_dir.mkdir()
            (run_dir / "network.v").write_text(rtl_text, encoding="utf-8")
            (run_dir / "tb.sv").write_text(render_tb(mapping, k, delay), encoding="utf-8")
            res = sim_engine.Simulation(
                run_dir, "network.v", engine=args.sim, config=args.sim_config,
                success=("CAPACITY_PASS",),
            ).run()
            assert res.returncode == 0, (
                f"sim failed k={k} delay={delay} rc={res.returncode}\n"
                f"{res.stdout}\n{res.stderr}"
            )
            m = parse_rate_pass(res.stdout)
            meas_bpc = m["bytes"] / m["cycles"]
            avg_burst = m["burst_sum"] / m["burst_n"]
            avg_first = m["first_sum"] / m["burst_n"]
            avg_tfirst = m["tgt_first"] / max(1, m["tgt_n"])
            avg_tlast = m["tgt_last"] / max(1, m["tgt_n"])
            avg_ret = m["ret_tail"] / m["burst_n"]
            tgt_bpc = k * BURST_BYTES / delay
            ini_bpc = INIT_OUTSTANDING * BURST_BYTES / delay
            link_bpc = loads["link_bpc"]
            bound = min(tgt_bpc, ini_bpc, link_bpc)
            bound_loads = min(loads["tgt_bpc"], loads["ini_bpc"], link_bpc)
            assert abs(bound - bound_loads) < 1e-9, (bound, bound_loads)
            assert avg_burst >= delay, (k, delay, avg_burst)
            assert m["peak_tgt"] <= k, (k, delay, m["peak_tgt"])

            if link_bpc <= tgt_bpc and link_bpc <= ini_bpc:
                limiter = "link"
            elif ini_bpc < tgt_bpc:
                limiter = "source"
            elif tgt_bpc < ini_bpc:
                limiter = "target"
            else:
                limiter = "target+source"

            ratio = meas_bpc / bound
            rows.append((
                k, delay, m["bytes"], m["cycles"], meas_bpc, bound, tgt_bpc, ini_bpc, link_bpc,
                avg_first, avg_burst, avg_tfirst, avg_tlast, avg_ret, ratio, m["peak_tgt"], limiter,
            ))
            json_rows.append({
                "k": k, "delay": delay, "direct": direct,
                "bytes": m["bytes"], "cycles": m["cycles"], "bpc": meas_bpc,
                "bound": bound, "ratio": ratio, "peak_tgt": m["peak_tgt"], "limiter": limiter,
                "src_first": avg_first, "src_last": avg_burst,
                "tgt_first": avg_tfirst, "tgt_last": avg_tlast, "ret_tail": avg_ret,
            })
            assert meas_bpc <= bound + 1e-6, (k, delay, meas_bpc, bound)
            assert meas_bpc >= 0.90 * bound, (k, delay, meas_bpc, bound, ratio)
            gate_table = DIRECT_RATE_GATES if direct else JOINED_RATE_GATES
            exp_bytes, max_cycles, max_ret_tail = gate_table[(k, delay)]
            assert m["bytes"] == exp_bytes, (k, delay, direct, m["bytes"], exp_bytes)
            assert m["cycles"] <= max_cycles, (k, delay, direct, m["cycles"], max_cycles)
            assert m["ret_tail"] <= max_ret_tail * m["burst_n"], (
                k, delay, direct, avg_ret, max_ret_tail,
            )
            if limiter == "target":
                assert m["peak_tgt"] == k, (k, delay, m["peak_tgt"])
            if limiter == "source":
                assert loads["source_tighter_than_target"], (k, delay, loads)
                assert m["peak_tgt"] <= INIT_OUTSTANDING, (k, delay, m["peak_tgt"])
                assert meas_bpc < tgt_bpc, (k, delay, meas_bpc, tgt_bpc)

    print("K   delay  bytes   cycles   meas(B/c)   bound   ratio  peakT  src1st  srcLast  tgt1st  tgtLast  retTail  limiter")
    for k, delay, by, cy, meas, bnd, tb, sb, lb, sf, sl, tf, tl, rt, rat, pt, lim in rows:
        print(
            f"{k:3d}  {delay:3d}  {by:6d}  {cy:6d}  {meas:10.6f}  {bnd:6.3f}  {rat:5.3f}  "
            f"{pt:5d}  {sf:6.2f}  {sl:7.2f}  {tf:6.2f}  {tl:7.2f}  {rt:7.2f}  {lim}"
        )
    if args.json_out is not None:
        args.json_out.write_text(json.dumps(json_rows, indent=2) + "\n", encoding="utf-8")


def run_wrap_mix(cli, work, args):
    """Run single-narrow-source cross-width WRAP mix (5 fractions at 200 cycles)."""
    pairs = [(64, 256), (128, 256), (256, 1024)]
    json_rows = []
    print("pair      frac     bytes   cycles   meas(B/c)  tgtBeats  peakT  src1st  srcLast  tgt1st  tgtLast  wrapPass")
    for src_bits, tgt_bits in pairs:
        cfg_dir = work / f"wmix_{src_bits}_{tgt_bits}"
        cfg_dir.mkdir()
        net_path = cfg_dir / "network.yaml"
        net_path.write_text(json.dumps(build_wrap_mix_config(src_bits, tgt_bits, k=64), indent=2) + "\n",
                            encoding="utf-8")
        rtl_dir = cfg_dir / "rtl"
        gen = subprocess.run(
            [str(cli), "generate", str(net_path), "--out-dir", str(rtl_dir)],
            capture_output=True, text=True, timeout=180, check=False,
        )
        assert gen.returncode == 0, f"generate wmix {src_bits}->{tgt_bits} failed: {gen.stderr}"
        stem = f"nocloom_cap_wmix_{src_bits}_{tgt_bits}_k64"
        mapping = json.loads((rtl_dir / f"{stem}.map.json").read_text(encoding="utf-8"))
        rtl_text = sim_engine.generated_rtl(rtl_dir / f"{stem}.v")
        ratio = tgt_bits // src_bits
        burst_bytes = 2 * ratio * (src_bits // 8)
        for label, num, den in WRAP_FRACTIONS:
            run_dir = cfg_dir / f"f_{num}_{den}"
            run_dir.mkdir()
            (run_dir / "network.v").write_text(rtl_text, encoding="utf-8")
            (run_dir / "tb.sv").write_text(
                render_wrap_mix_tb(mapping, src_bits, tgt_bits, 64, 200, num, den),
                encoding="utf-8",
            )
            res = sim_engine.Simulation(
                run_dir, "network.v", engine=args.sim, config=args.sim_config,
                success=("WRAPMIX_PASS",),
            ).run()
            assert res.returncode == 0, (
                f"wrap_mix failed {src_bits}->{tgt_bits} {label}: {res.stdout}\n{res.stderr}"
            )
            m = parse_wrapmix_pass(res.stdout)
            meas_bpc = m["bytes"] / m["cycles"]
            sf = m["src_first"] / max(1, m["n"])
            sl = m["src_last"] / max(1, m["n"])
            tf = m["tgt_first"] / max(1, m["tn"])
            tl = m["tgt_last"] / max(1, m["tn"])
            if burst_bytes <= 64:
                assert m["wrap_pass"] > 0, (src_bits, tgt_bits, label, m)
            print(
                f"{src_bits:3d}->{tgt_bits:<4d}  {label:6s}  {m['bytes']:6d}  {m['cycles']:6d}  "
                f"{meas_bpc:10.6f}  {m['tgt_beats']:8d}  {m['peak_tgt']:5d}  "
                f"{sf:6.2f}  {sl:7.2f}  {tf:6.2f}  {tl:7.2f}  {m['wrap_pass']:8d}"
            )
            json_rows.append({
                "src_bits": src_bits, "tgt_bits": tgt_bits, "frac": label,
                "bytes": m["bytes"], "cycles": m["cycles"], "bpc": meas_bpc,
                "tgt_beats": m["tgt_beats"], "peak_tgt": m["peak_tgt"],
                "src_first": sf, "src_last": sl, "tgt_first": tf, "tgt_last": tl,
                "wrap_pass": m["wrap_pass"],
            })
    if args.json_out is not None:
        args.json_out.write_text(json.dumps(json_rows, indent=2) + "\n", encoding="utf-8")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--cli", type=Path, required=True)
    ap.add_argument("--work", type=Path, required=True)
    ap.add_argument("--mode", choices=("rate", "direct", "wrap-mix"), default="rate")
    ap.add_argument("--json-out", type=Path, default=None)
    sim_engine.add_arguments(ap)
    args = ap.parse_args()

    t0 = time.monotonic()
    cli = args.cli.resolve()
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix=f"cap-{args.mode}-", dir=args.work)).resolve()

    if args.mode == "rate":
        run_rate(cli, work, args, direct=False)
    elif args.mode == "direct":
        run_rate(cli, work, args, direct=True)
    else:
        run_wrap_mix(cli, work, args)

    print(f"PASS target_capacity_{args.mode} elapsed={time.monotonic() - t0:.2f}s")
    return 0


if __name__ == "__main__":
    sys.exit(main())
