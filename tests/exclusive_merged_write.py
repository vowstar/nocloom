"""Exclusive monitor overlap with merged writes on ordinary and compact AXI4 targets.

Covers narrow WRAP bursts from every start position in the block and unaligned
single-beat INCR writes behind ordinary upsizing and compact fused-merge AXI4
outlets. Target backpressure holds the waiting write in the AW register, in the
row table, and at same-cycle arrival, and verifies disjoint sub-word writes do
not cause false exclusive failure."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile

from sim_engine import Simulation, generated_rtl

TARGETS = (
    ("ord64", 64, 0x10000, 4, None),
    ("cmp_split", 64, 0x20000, 4, {"reads": 2, "writes": 2}),
)


def config():
    target_names = [t[0] for t in TARGETS]
    targets = []
    for name, width, base, outstanding, split in TARGETS:
        entry = {
            "name": name,
            "clock_domain": "main",
            "protocol": "axi4",
            "data_width": width,
            "len_width": 4,
            "max_outstanding": outstanding,
            "attributes": "amba",
            "mappings": [{"base": hex(base), "size": "0x1000"}],
            "exclusive": "network",
            "exclusive_monitor": {"reservations": 4, "granule_bytes": 1},
        }
        if split is not None:
            entry["capacity_split"] = split
        targets.append(entry)

    def one_node(name, entries, exits):
        return {
            "nodes": [{"name": name, "read_write": "separate"}],
            "links": [],
            "entries": [{"endpoint": e, "node": name} for e in entries],
            "exits": [{"endpoint": e, "node": name} for e in exits],
        }

    return {
        "schema_version": 10,
        "name": "exclusive_merged_write",
        "address_width": 32,
        "reset_ports": [{"name": "reset_n"}],
        "clock_domains": [{
            "name": "main",
            "clock_port": "clk_main",
            "reset_port": "reset_n",
            "gated": False,
        }],
        "initiators": [
            {
                "name": s,
                "clock_domain": "main",
                "protocol": "axi4",
                "data_width": 32,
                "id_width": 2,
                "len_width": 4,
                "max_outstanding": 4,
            }
            for s in ("s0", "s1")
        ],
        "targets": targets,
        "topology": {
            "request": one_node("q0", ["s0", "s1"], target_names),
            "response": one_node("p0", target_names, ["s0", "s1"]),
        },
        "transport": {"transport_word_bytes": 4},
        "connectivity": "all",
        "output": {"backend": "verilog", "language": "verilog_2001"},
    }


def _slave_model(name, width, id_width):
    nbytes = width // 8
    lane = nbytes.bit_length() - 1
    rdata_expr = "{" + ", ".join(
        f"{name}_mem[{{{name}_ra[7:{lane}], {lane}'d{k}}}]"
        for k in reversed(range(nbytes))
    ) + "}"
    return f"""
reg [7:0] {name}_mem [0:255];
reg {name}_hold_aw = 0;
reg {name}_hold_b = 0;
reg {name}_aw_act = 0;
reg {name}_b_pend = 0;
reg {name}_pw_comm = 0;
reg [7:0] {name}_wa = 0, {name}_wa0 = 0, {name}_awl = 0;
reg [2:0] {name}_aws = 0;
reg [1:0] {name}_awbu = 0;
reg [{id_width - 1}:0] {name}_awid = 0;
reg [7:0] {name}_pw_addr [0:3];
reg [{width - 1}:0] {name}_pw_data [0:3];
reg [{nbytes - 1}:0] {name}_pw_strb [0:3];
integer {name}_pw_cnt = 0;
integer {name}_w_commits = 0;
reg {name}_rb = 0;
reg [7:0] {name}_ra = 0, {name}_ra0 = 0, {name}_arl = 0, {name}_rbeat = 0;
reg [2:0] {name}_ars = 0;
reg [1:0] {name}_arbu = 0;
reg [{id_width - 1}:0] {name}_arid = 0;
wire {name}_pw_done = {name}_b_pend && !{name}_pw_comm;
integer {name}_i, {name}_j;
initial begin
  for ({name}_i = 0; {name}_i < 256; {name}_i = {name}_i + 1)
    {name}_mem[{name}_i] = 8'd0;
  for ({name}_i = 0; {name}_i < 4; {name}_i = {name}_i + 1) begin
    {name}_pw_addr[{name}_i] = 8'd0;
    {name}_pw_data[{name}_i] = {width}'d0;
    {name}_pw_strb[{name}_i] = {nbytes}'d0;
  end
end
function [7:0] {name}_next;
  input [7:0] a;
  input [7:0] a0;
  input [7:0] len;
  input [2:0] size;
  input [1:0] burst;
  reg [12:0] span;
  begin
    span = ({{5'd0, len}} + 13'd1) << size;
    if (burst == 2'd0)
      {name}_next = a;
    else if (burst == 2'd2)
      {name}_next = (a0 & ~(span[7:0] - 8'd1)) | ((a + (8'd1 << size)) & (span[7:0] - 8'd1));
    else
      {name}_next = (a & ~((8'd1 << size) - 8'd1)) + (8'd1 << size);
  end
endfunction
assign nl_t_{name}_awready = !{name}_aw_act && !{name}_b_pend && !{name}_hold_aw;
assign nl_t_{name}_wready = {name}_aw_act && !{name}_b_pend;
assign nl_t_{name}_bvalid = {name}_b_pend && {name}_pw_comm;
assign nl_t_{name}_bresp = 2'd0;
assign nl_t_{name}_bid = {name}_awid;
assign nl_t_{name}_arready = !{name}_rb;
assign nl_t_{name}_rvalid = {name}_rb;
assign nl_t_{name}_rresp = 2'd0;
assign nl_t_{name}_rid = {name}_arid;
assign nl_t_{name}_rlast = ({name}_rbeat == {name}_arl);
assign nl_t_{name}_rdata = {rdata_expr};
always @(posedge clk_main) begin
  if (!reset_n) begin
    {name}_aw_act <= 0;
    {name}_b_pend <= 0;
    {name}_pw_comm <= 0;
    {name}_pw_cnt <= 0;
    {name}_rb <= 0;
  end else begin
    if (nl_t_{name}_bvalid && nl_t_{name}_bready) begin
      {name}_b_pend <= 0;
      {name}_pw_comm <= 0;
      {name}_pw_cnt <= 0;
    end else if ({name}_b_pend && !{name}_pw_comm && !{name}_hold_b) begin
      for ({name}_j = 0; {name}_j < {name}_pw_cnt; {name}_j = {name}_j + 1) begin
        if ({name}_pw_strb[{name}_j] != {nbytes}'d0)
          {name}_w_commits <= {name}_w_commits + 1;
        for ({name}_i = 0; {name}_i < {nbytes}; {name}_i = {name}_i + 1) begin
          if ({name}_pw_strb[{name}_j][{name}_i])
            {name}_mem[{{{name}_pw_addr[{name}_j][7:{lane}], {lane}'d0}} + {name}_i] <=
                {name}_pw_data[{name}_j][8 * {name}_i +: 8];
        end
      end
      {name}_pw_comm <= 1;
    end
    if (nl_t_{name}_awvalid && nl_t_{name}_awready) begin
      {name}_aw_act <= 1;
      {name}_wa <= nl_t_{name}_awaddr[7:0];
      {name}_wa0 <= nl_t_{name}_awaddr[7:0];
      {name}_awl <= nl_t_{name}_awlen;
      {name}_aws <= nl_t_{name}_awsize;
      {name}_awbu <= nl_t_{name}_awburst;
      {name}_awid <= nl_t_{name}_awid;
      {name}_pw_cnt <= 0;
    end
    if (nl_t_{name}_wvalid && nl_t_{name}_wready) begin
      {name}_pw_addr[{name}_pw_cnt] <= {name}_wa;
      {name}_pw_data[{name}_pw_cnt] <= nl_t_{name}_wdata;
      {name}_pw_strb[{name}_pw_cnt] <= nl_t_{name}_wstrb;
      {name}_pw_cnt <= {name}_pw_cnt + 1;
      {name}_wa <= {name}_next({name}_wa, {name}_wa0, {name}_awl, {name}_aws, {name}_awbu);
      if (nl_t_{name}_wlast) begin
        {name}_aw_act <= 0;
        {name}_b_pend <= 1;
        {name}_pw_comm <= 0;
      end
    end
    if (nl_t_{name}_rvalid && nl_t_{name}_rready) begin
      if (nl_t_{name}_rlast) begin
        {name}_rb <= 0;
      end else begin
        {name}_rbeat <= {name}_rbeat + 8'd1;
        {name}_ra <= {name}_next({name}_ra, {name}_ra0, {name}_arl, {name}_ars, {name}_arbu);
      end
    end
    if (nl_t_{name}_arvalid && nl_t_{name}_arready) begin
      {name}_rb <= 1;
      {name}_ra <= nl_t_{name}_araddr[7:0];
      {name}_ra0 <= nl_t_{name}_araddr[7:0];
      {name}_arl <= nl_t_{name}_arlen;
      {name}_ars <= nl_t_{name}_arsize;
      {name}_arbu <= nl_t_{name}_arburst;
      {name}_arid <= nl_t_{name}_arid;
      {name}_rbeat <= 8'd0;
    end
  end
end
"""


def _source_driver(name):
    u = name.upper()
    return f"""
reg [31:0] {name}_wq_data [0:15];
reg [3:0] {name}_wq_strb [0:15];
reg [31:0] {name}_rdata [0:15];
reg [1:0] {name}_rresp [0:15];
reg [1:0] {name}_bresp = 0;
task read_{name};
  input [31:0] addr;
  input [3:0] len;
  input [2:0] size;
  input [1:0] burst;
  input lock;
  input [1:0] id;
  integer k;
  begin
    @(negedge clk_main);
    nl_i_{name}_araddr = addr;
    nl_i_{name}_arlen = len;
    nl_i_{name}_arsize = size;
    nl_i_{name}_arburst = burst;
    nl_i_{name}_arlock = lock;
    nl_i_{name}_arid = id;
    nl_i_{name}_arcache = 4'h0;
    nl_i_{name}_arprot = 3'h0;
    nl_i_{name}_arvalid = 1'b1;
    @(posedge clk_main);
    while (!nl_i_{name}_arready) @(posedge clk_main);
    @(negedge clk_main);
    nl_i_{name}_arvalid = 1'b0;
    nl_i_{name}_arlock = 1'b0;
    k = 0;
    while (k <= len) begin
      @(posedge clk_main);
      if (nl_i_{name}_rvalid && nl_i_{name}_rready) begin
        {name}_rdata[k] = nl_i_{name}_rdata;
        {name}_rresp[k] = nl_i_{name}_rresp;
        check(nl_i_{name}_rid === id, "{u}_RID");
        check(nl_i_{name}_rlast === (k == len), "{u}_RLAST");
        k = k + 1;
      end
    end
  end
endtask
task write_{name};
  input [31:0] addr;
  input [3:0] len;
  input [2:0] size;
  input [1:0] burst;
  input lock;
  input [1:0] id;
  integer k;
  begin
    @(negedge clk_main);
    nl_i_{name}_awaddr = addr;
    nl_i_{name}_awlen = len;
    nl_i_{name}_awsize = size;
    nl_i_{name}_awburst = burst;
    nl_i_{name}_awlock = lock;
    nl_i_{name}_awid = id;
    nl_i_{name}_awcache = 4'h0;
    nl_i_{name}_awprot = 3'h0;
    nl_i_{name}_awvalid = 1'b1;
    @(posedge clk_main);
    while (!nl_i_{name}_awready) @(posedge clk_main);
    for (k = 0; k <= len; k = k + 1) begin
      @(negedge clk_main);
      nl_i_{name}_awvalid = 1'b0;
      nl_i_{name}_awlock = 1'b0;
      nl_i_{name}_wvalid = 1'b1;
      nl_i_{name}_wdata = {name}_wq_data[k];
      nl_i_{name}_wstrb = {name}_wq_strb[k];
      nl_i_{name}_wlast = (k == len);
      @(posedge clk_main);
      while (!nl_i_{name}_wready) @(posedge clk_main);
    end
    @(negedge clk_main);
    nl_i_{name}_wvalid = 1'b0;
    nl_i_{name}_wlast = 1'b0;
    @(posedge clk_main);
    while (!(nl_i_{name}_bvalid && nl_i_{name}_bready)) @(posedge clk_main);
    {name}_bresp = nl_i_{name}_bresp;
    check(nl_i_{name}_bid === id, "{u}_BID");
  end
endtask
"""


def bench(mapping):
    widths = {p["name"]: p["width"] for p in mapping["ports"]}
    models = []
    driven = set()
    for name, width, _, _, _ in TARGETS:
        iw = widths[f"nl_t_{name}_awid"]
        models.append(_slave_model(name, width, iw))
        for sig in ("awready", "wready", "bvalid", "bresp", "bid",
                    "arready", "rvalid", "rresp", "rid", "rlast", "rdata"):
            driven.add(f"nl_t_{name}_{sig}")

    decls, inits, conns = [], [], []
    for p in mapping["ports"]:
        pname = p["name"]
        is_reg = p["direction"] == "input" and pname not in driven
        decls.append(f"  {'reg' if is_reg else 'wire'} [{p['width'] - 1}:0] {pname};")
        if is_reg and pname not in ("clk_main", "reset_n"):
            val = "1'b1" if pname.endswith(("_rready", "_bready")) else "0"
            inits.append(f"    {pname} = {val};")
        conns.append(f".{pname}({pname})")

    return f"""`timescale 1ns/1ps
module tb;
{chr(10).join(decls)}
  {mapping['module']} dut({', '.join(conns)});

  initial clk_main = 1'b0;
  always #5 clk_main = ~clk_main;
  integer cycle = 0;
  integer seq_id = 1;
  always @(posedge clk_main) begin
    cycle <= cycle + 1;
    if (cycle >= 60000) begin
      $display("ASSERT_FAIL:EXCLUSIVE.PROGRESS cycle=%0d", cycle);
      $fatal(1);
    end
  end

  task check;
    input cond;
    input [8*80-1:0] label_;
    begin
      if (cond !== 1'b1) begin
        $display("ASSERT_FAIL:EXCLUSIVE.%0s cycle=%0d", label_, cycle);
        $fatal(1);
      end
    end
  endtask

  function [7:0] old_byte;
    input [7:0] seq;
    input [7:0] off;
    begin
      old_byte = (8'hA0 + {{seq[3:0], 4'd0}} + seq[3:0]) ^ off;
    end
  endfunction

  function [7:0] plain_byte;
    input [7:0] seq;
    input [7:0] off;
    begin
      plain_byte = old_byte(seq, off) ^ 8'h55;
    end
  endfunction

  function [7:0] excl_byte;
    input [7:0] seq;
    input [7:0] off;
    begin
      excl_byte = old_byte(seq, off) ^ 8'hCC;
    end
  endfunction

{''.join(models)}
{_source_driver('s0')}
{_source_driver('s1')}

  task set_hold_aw;
    input integer tid;
    input val;
    begin
      case (tid)
        0: ord64_hold_aw = val;
        default: cmp_split_hold_aw = val;
      endcase
    end
  endtask

  task set_hold_b;
    input integer tid;
    input val;
    begin
      case (tid)
        0: ord64_hold_b = val;
        default: cmp_split_hold_b = val;
      endcase
    end
  endtask

  task wait_aw_present;
    input integer tid;
    begin
      case (tid)
        0: begin @(posedge clk_main); while (!nl_t_ord64_awvalid) @(posedge clk_main); end
        default: begin @(posedge clk_main); while (!nl_t_cmp_split_awvalid) @(posedge clk_main); end
      endcase
    end
  endtask

  task wait_row_present;
    input integer tid;
    begin
      case (tid)
        0: begin @(posedge clk_main); while (!ord64_pw_done) @(posedge clk_main); end
        default: begin @(posedge clk_main); while (!cmp_split_pw_done) @(posedge clk_main); end
      endcase
    end
  endtask

  function integer get_commits;
    input integer tid;
    begin
      case (tid)
        0: get_commits = ord64_w_commits;
        default: get_commits = cmp_split_w_commits;
      endcase
    end
  endfunction

  task seed_block;
    input [31:0] base;
    input [7:0] seq;
    integer b, ln;
    begin
      for (b = 0; b < 4; b = b + 1) begin
        s1_wq_strb[b] = 4'hf;
        s1_wq_data[b] = 32'd0;
        for (ln = 0; ln < 4; ln = ln + 1)
          s1_wq_data[b][8 * ln +: 8] = old_byte(seq, base[7:0] + b * 4 + ln);
      end
      write_s1(base, 4'd3, 3'd2, 2'd1, 1'b0, 2'd0);
      check(s1_bresp === 2'd0, "SEED_BRESP");
    end
  endtask

  task prep_s1_write;
    input [31:0] w_addr;
    input [3:0] w_len;
    input [2:0] w_size;
    input [1:0] w_burst;
    input [7:0] seq;
    integer b, ln;
    reg [31:0] beat_bytes, beat_mask, span, wrap_mask, wrap_base, ba, cbase, hi, byte_a;
    begin
      beat_bytes = 32'd1 << w_size;
      beat_mask = beat_bytes - 32'd1;
      span = ({{28'd0, w_len}} + 32'd1) << w_size;
      wrap_mask = span - 32'd1;
      wrap_base = w_addr & ~wrap_mask;
      ba = w_addr;
      for (b = 0; b <= w_len; b = b + 1) begin
        cbase = ba & ~beat_mask;
        hi = cbase + beat_bytes;
        s1_wq_strb[b] = 4'd0;
        s1_wq_data[b] = 32'd0;
        for (ln = 0; ln < 4; ln = ln + 1) begin
          byte_a = {{ba[31:2], ln[1:0]}};
          if ((b == 0 && byte_a >= w_addr && byte_a < hi) ||
              (b > 0 && byte_a >= cbase && byte_a < hi)) begin
            s1_wq_strb[b][ln] = 1'b1;
            s1_wq_data[b][8 * ln +: 8] = plain_byte(seq, byte_a[7:0]);
          end
        end
        if (w_burst == 2'd0)
          ba = w_addr;
        else if (w_burst == 2'd2)
          ba = wrap_base | ((ba + beat_bytes) & wrap_mask);
        else
          ba = cbase + beat_bytes;
      end
    end
  endtask

  task check_s0_bytes;
    input [31:0] r_addr;
    input [2:0] r_size;
    input [7:0] seq;
    input [1:0] kind; // 0: old, 1: plain, 2: excl
    input [8*80-1:0] label_;
    integer ln, nbytes;
    reg [7:0] exp, got, off;
    begin
      nbytes = 1 << r_size;
      for (ln = 0; ln < nbytes; ln = ln + 1) begin
        off = r_addr[7:0] + ln[7:0];
        if (kind == 2'd0) exp = old_byte(seq, off);
        else if (kind == 2'd1) exp = plain_byte(seq, off);
        else exp = excl_byte(seq, off);
        got = s0_rdata[0][8 * (r_addr[1:0] + ln[1:0]) +: 8];
        check(got === exp, label_);
      end
    end
  endtask

  task prep_s0_excl_write;
    input [31:0] r_addr;
    input [2:0] r_size;
    input [7:0] seq;
    integer ln, nbytes;
    begin
      nbytes = 1 << r_size;
      s0_wq_strb[0] = 4'd0;
      s0_wq_data[0] = 32'd0;
      for (ln = 0; ln < nbytes; ln = ln + 1) begin
        s0_wq_strb[0][r_addr[1:0] + ln[1:0]] = 1'b1;
        s0_wq_data[0][8 * (r_addr[1:0] + ln[1:0]) +: 8] = excl_byte(seq, r_addr[7:0] + ln[7:0]);
      end
    end
  endtask

  // Verify waiting plain write contaminates overlapping exclusive read in AW (mode 0),
  // row table (mode 1), or during a phase sweep across same-cycle arrival (mode 2).
  task run_overlap_case;
    input integer tid;
    input integer wait_mode;
    input integer delta;
    input [31:0] base;
    input [31:0] w_addr;
    input [3:0] w_len;
    input [2:0] w_size;
    input [1:0] w_burst;
    input [31:0] r_addr;
    input [2:0] r_size;
    input [8*80-1:0] label_;
    reg [7:0] seq;
    integer mark_c;
    begin
      seq = seq_id[7:0];
      seq_id = seq_id + 1;
      seed_block(base, seq);
      prep_s1_write(w_addr, w_len, w_size, w_burst, seq);
      if (wait_mode == 0) set_hold_aw(tid, 1'b1);
      else set_hold_b(tid, 1'b1);
      fork
        begin
          write_s1(w_addr, w_len, w_size, w_burst, 1'b0, 2'd1);
          check(s1_bresp === 2'd0, label_);
        end
        begin
          if (wait_mode == 0) begin
            wait_aw_present(tid);
            @(posedge clk_main);
            read_s0(r_addr, 4'd0, r_size, 2'd1, 1'b1, 2'd2);
            check(s0_rresp[0] === 2'd1, label_);
            check_s0_bytes(r_addr, r_size, seq, 2'd0, label_);
            @(negedge clk_main);
            set_hold_aw(tid, 1'b0);
          end else if (wait_mode == 1) begin
            wait_row_present(tid);
            repeat (2) @(posedge clk_main);
            read_s0(r_addr, 4'd0, r_size, 2'd1, 1'b1, 2'd2);
            check(s0_rresp[0] === 2'd1, label_);
            check_s0_bytes(r_addr, r_size, seq, 2'd0, label_);
            @(negedge clk_main);
            set_hold_b(tid, 1'b0);
          end else begin
            repeat (delta) @(posedge clk_main);
            read_s0(r_addr, 4'd0, r_size, 2'd1, 1'b1, 2'd2);
            check(s0_rresp[0] === 2'd1, label_);
            check_s0_bytes(r_addr, r_size, seq, 2'd0, label_);
            wait_row_present(tid);
            @(negedge clk_main);
            set_hold_b(tid, 1'b0);
          end
        end
      join
      mark_c = get_commits(tid);
      prep_s0_excl_write(r_addr, r_size, seq);
      write_s0(r_addr, 4'd0, r_size, 2'd1, 1'b1, 2'd2);
      check(s0_bresp === 2'd0, label_);
      check(get_commits(tid) == mark_c, label_);
      read_s0(r_addr, 4'd0, r_size, 2'd1, 1'b0, 2'd2);
      check(s0_rresp[0] === 2'd0, label_);
      check_s0_bytes(r_addr, r_size, seq, 2'd1, label_);
    end
  endtask

  // Verify a waiting write to other words does not make the exclusive write fail.
  task run_disjoint_case;
    input integer tid;
    input integer wait_mode;
    input [31:0] base;
    input [31:0] w_addr;
    input [3:0] w_len;
    input [1:0] w_burst;
    input [31:0] r_addr;
    input [8*80-1:0] label_;
    reg [7:0] seq;
    begin
      seq = seq_id[7:0];
      seq_id = seq_id + 1;
      seed_block(base, seq);
      prep_s1_write(w_addr, w_len, 3'd2, w_burst, seq);
      if (wait_mode == 0) set_hold_aw(tid, 1'b1);
      else set_hold_b(tid, 1'b1);
      fork
        begin
          write_s1(w_addr, w_len, 3'd2, w_burst, 1'b0, 2'd1);
          check(s1_bresp === 2'd0, label_);
        end
        begin
          if (wait_mode == 0) begin
            wait_aw_present(tid);
            @(posedge clk_main);
          end else begin
            wait_row_present(tid);
            repeat (2) @(posedge clk_main);
          end
          read_s0(r_addr, 4'd0, 3'd2, 2'd1, 1'b1, 2'd3);
          check(s0_rresp[0] === 2'd1, label_);
          check_s0_bytes(r_addr, 3'd2, seq, 2'd0, label_);
          @(negedge clk_main);
          if (wait_mode == 0) set_hold_aw(tid, 1'b0);
          else set_hold_b(tid, 1'b0);
        end
      join
      prep_s0_excl_write(r_addr, 3'd2, seq);
      write_s0(r_addr, 4'd0, 3'd2, 2'd1, 1'b1, 2'd3);
      check(s0_bresp === 2'd1, label_);
      read_s0(r_addr, 4'd0, 3'd2, 2'd1, 1'b0, 2'd3);
      check_s0_bytes(r_addr, 3'd2, seq, 2'd2, label_);
      read_s0(w_addr, 4'd0, 3'd2, 2'd1, 1'b0, 2'd3);
      check_s0_bytes(w_addr, 3'd2, seq, 2'd1, label_);
    end
  endtask

  integer tid, wm, ws, rs, d;
  reg [31:0] tbase;
  initial begin
{chr(10).join(inits)}
    reset_n = 1'b0;
    repeat (5) @(negedge clk_main);
    reset_n = 1'b1;
    repeat (4) @(negedge clk_main);

    // 64-bit targets: ord64 (0), cmp_split (1).
    for (tid = 0; tid < 2; tid = tid + 1) begin
      if (tid == 0) tbase = 32'h10000;
      else tbase = 32'h20000;

      for (wm = 0; wm < 2; wm = wm + 1) begin
        // 2-beat 32-bit WRAP: every start word x every read word.
        for (ws = 0; ws < 2; ws = ws + 1)
          for (rs = 0; rs < 2; rs = rs + 1)
            run_overlap_case(tid, wm, 0, tbase, tbase + ws * 4, 4'd1, 3'd2, 2'd2,
                             tbase + rs * 4, 3'd2,
                             wm == 0 ? "W64_WRAP2X32_AW" : "W64_WRAP2X32_ROW");

        // 4-beat 16-bit WRAP: every start halfword x every read halfword.
        for (ws = 0; ws < 4; ws = ws + 1)
          for (rs = 0; rs < 4; rs = rs + 1)
            run_overlap_case(tid, wm, 0, tbase, tbase + ws * 2, 4'd3, 3'd1, 2'd2,
                             tbase + rs * 2, 3'd1,
                             wm == 0 ? "W64_WRAP4X16_AW" : "W64_WRAP4X16_ROW");

        // 4-beat 32-bit WRAP (16-byte shifted big-WRAP): every start word x every read word.
        for (ws = 0; ws < 4; ws = ws + 1)
          for (rs = 0; rs < 4; rs = rs + 1)
            run_overlap_case(tid, wm, 0, tbase, tbase + ws * 4, 4'd3, 3'd2, 2'd2,
                             tbase + rs * 4, 3'd2,
                             wm == 0 ? "W64_WRAP4X32_AW" : "W64_WRAP4X32_ROW");

        // Unaligned single-beat INCR writes whose cover size shrinks below source size.
        run_overlap_case(tid, wm, 0, tbase, tbase + 32'd6, 4'd0, 3'd2, 2'd1,
                         tbase + 32'd6, 3'd1,
                         wm == 0 ? "W64_UNAL6_AW" : "W64_UNAL6_ROW");
        run_overlap_case(tid, wm, 0, tbase, tbase + 32'd7, 4'd0, 3'd2, 2'd1,
                         tbase + 32'd7, 3'd0,
                         wm == 0 ? "W64_UNAL7_AW" : "W64_UNAL7_ROW");

        // Disjoint aligned 32-bit sub-word must not contaminate adjacent word.
        run_disjoint_case(tid, wm, tbase, tbase + 32'd4, 4'd0, 2'd1, tbase,
                          wm == 0 ? "W64_DISJOINT_AW" : "W64_DISJOINT_ROW");
        // Two beats from 0x4: WRAP stays below 0x8 and INCR ends at 0xc.
        run_disjoint_case(tid, wm, tbase, tbase + 32'd4, 4'd1, 2'd2, tbase + 32'd8,
                          wm == 0 ? "W64_DISJOINT_WRAP_AW" : "W64_DISJOINT_WRAP_ROW");
        // The ordinary outlet checks the aligned bytes of a packed write, so its result can differ.
        if (tid == 1)
          run_disjoint_case(tid, wm, tbase, tbase + 32'd4, 4'd1, 2'd1, tbase + 32'd12,
                            wm == 0 ? "W64_DISJOINT_INCR_AW" : "W64_DISJOINT_INCR_ROW");
      end

      // Phase sweep across same-cycle arrival (w_head + take_r).
      for (d = 0; d <= 7; d = d + 1) begin
        run_overlap_case(tid, 2, d, tbase, tbase + 32'd4, 4'd1, 3'd2, 2'd2,
                         tbase, 3'd2, "W64_WRAP2X32_SAME");
        run_overlap_case(tid, 2, d, tbase, tbase + 32'd7, 4'd0, 3'd2, 2'd1,
                         tbase + 32'd7, 3'd0, "W64_UNAL7_SAME");
      end
    end

    repeat (10) @(negedge clk_main);
    $display("NOCLOOM_PASS exclusive merged write");
    $finish;
  end
endmodule
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="run-", dir=args.work.resolve()))
    cfg_path = work / "config.yaml"
    cfg_path.write_text(json.dumps(config()) + "\n")
    rtl = work / "rtl"
    proc = subprocess.run([args.cli, "generate", str(cfg_path), "--out-dir", str(rtl)],
                          capture_output=True, text=True, timeout=120)
    assert proc.returncode == 0, proc.stderr
    mapping = json.loads(next(rtl.glob("*.map.json")).read_text())
    (work / "network.v").write_text(generated_rtl(rtl / (mapping["module"] + ".v")))
    (work / "tb.sv").write_text(bench(mapping))
    result = Simulation(work, "network.v", compile_timeout=300, run_timeout=120).run()
    assert result.returncode == 0 and "NOCLOOM_PASS exclusive merged write" in result.stdout, (
        result.stdout[-4000:]
    )
    print("NOCLOOM_PASS exclusive merged write")


if __name__ == "__main__":
    main()
