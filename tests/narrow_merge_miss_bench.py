"""Verify narrow_bursts merge_modifiable across sub-page mapping edges and unaligned misses."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile

from sim_engine import Simulation, add_arguments, generated_rtl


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
            alias = "clk"
        elif kind == "reset":
            alias = "reset_n"
        else:
            alias = f"{name}_{sig}" if (name and sig) else port["name"]
            if alias in used:
                alias = port["name"]
            used.add(alias)
            if port["direction"] == "input":
                high = kind == "initiator" and sig in ("bready", "rready")
                decls.append(f"reg [{w - 1}:0] {alias} = {int(high)};")
            else:
                decls.append(f"wire [{w - 1}:0] {alias};")
            seen[alias] = w
        conns.append(f".{port['name']}({alias})")
    return decls, conns, seen


def axi_byte_target_sv(name, seen, mem_bytes, seed_tag, rd_lat=0):
    dw = seen[f"{name}_wdata"]
    bw = dw // 8
    id_w = seen[f"{name}_awid"]
    mask = mem_bytes - 1
    return f"""
integer {name}_aw_cnt = 0, {name}_ar_cnt = 0;
reg [7:0] {name}_mem [0:{mem_bytes - 1}];
integer {name}_mi, {name}_bi;
initial begin
  for ({name}_mi = 0; {name}_mi < {mem_bytes}; {name}_mi = {name}_mi + 1)
    {name}_mem[{name}_mi] = (8'h{seed_tag:02x} + ({name}_mi[7:0] * 8'd5)) ^ {name}_mi[11:4];
end
reg {name}_in_w = 0, {name}_in_r = 0;
reg [31:0] {name}_waddr_q = 0, {name}_raddr_q = 0;
reg [{id_w - 1}:0] {name}_awid_q = 0, {name}_arid_q = 0;
reg [7:0] {name}_rleft = 0, {name}_rlen_q = 0, {name}_wlen_q = 0;
reg [7:0] {name}_rwait = 0;
reg [2:0] {name}_wsize_q = 2, {name}_rsize_q = 2;
reg [1:0] {name}_wburst_q = 1, {name}_rburst_q = 1;
reg [31:0] {name}_wnext = 0, {name}_wmask = 0, {name}_rnext = 0, {name}_rmask = 0;
always @(posedge clk) if (!reset_n) begin
  {name}_awready <= 0; {name}_wready <= 0; {name}_bvalid <= 0; {name}_bresp <= 0; {name}_bid <= 0;
  {name}_arready <= 0; {name}_rvalid <= 0; {name}_rresp <= 0; {name}_rid <= 0; {name}_rlast <= 0;
  {name}_rdata <= 0;
  {name}_in_w <= 0; {name}_in_r <= 0; {name}_rwait <= 0;
end else begin
  {name}_awready <= !{name}_in_w && !{name}_bvalid;
  if ({name}_awvalid && {name}_awready) begin
    {name}_aw_cnt <= {name}_aw_cnt + 1;
    {name}_awready <= 0;
    {name}_in_w <= 1;
    {name}_wready <= 1;
    {name}_waddr_q <= {name}_awaddr;
    {name}_wsize_q <= {name}_awsize;
    {name}_wlen_q <= {name}_awlen;
    {name}_wburst_q <= {name}_awburst;
    {name}_awid_q <= {name}_awid;
  end
  if ({name}_wvalid && {name}_wready) begin
    for ({name}_bi = 0; {name}_bi < {bw}; {name}_bi = {name}_bi + 1) begin
      if ({name}_wstrb[{name}_bi])
        {name}_mem[(({name}_waddr_q & ~({bw} - 1)) + {name}_bi) & {mask}] <= {name}_wdata[{name}_bi * 8 +: 8];
    end
    {name}_wnext = ({name}_waddr_q & ~((32'd1 << {name}_wsize_q) - 32'd1)) + (32'd1 << {name}_wsize_q);
    {name}_wmask = (({name}_wlen_q + 32'd1) << {name}_wsize_q) - 32'd1;
    if ({name}_wburst_q == 2'd0)
      {name}_waddr_q <= {name}_waddr_q;
    else if ({name}_wburst_q == 2'd2)
      {name}_waddr_q <= ({name}_waddr_q & ~{name}_wmask) | ({name}_wnext & {name}_wmask);
    else
      {name}_waddr_q <= {name}_wnext;
    if ({name}_wlast) begin
      {name}_wready <= 0;
      {name}_in_w <= 0;
      {name}_bvalid <= 1;
      {name}_bresp <= 0;
      {name}_bid <= {name}_awid_q;
    end
  end
  if ({name}_bvalid && {name}_bready) {name}_bvalid <= 0;

  {name}_arready <= !{name}_in_r && !{name}_rvalid;
  if ({name}_arvalid && {name}_arready) begin
    {name}_ar_cnt <= {name}_ar_cnt + 1;
    {name}_arready <= 0;
    {name}_in_r <= 1;
    {name}_arid_q <= {name}_arid;
    {name}_raddr_q <= {name}_araddr;
    {name}_rsize_q <= {name}_arsize;
    {name}_rleft <= {name}_arlen;
    {name}_rlen_q <= {name}_arlen;
    {name}_rburst_q <= {name}_arburst;
    {name}_rwait <= {rd_lat};
  end else if ({name}_in_r && !{name}_rvalid) begin
    if ({name}_rwait != 0) begin
      {name}_rwait <= {name}_rwait - 1;
    end else begin
      {name}_rvalid <= 1;
      {name}_rresp <= 0;
      {name}_rid <= {name}_arid_q;
      {name}_rlast <= ({name}_rleft == 0);
      {name}_rdata <= 0;
      for ({name}_bi = 0; {name}_bi < {bw}; {name}_bi = {name}_bi + 1)
        {name}_rdata[{name}_bi * 8 +: 8] <= {name}_mem[(({name}_raddr_q & ~({bw} - 1)) + {name}_bi) & {mask}];
    end
  end else if ({name}_rvalid && {name}_rready) begin
    if ({name}_rleft == 0) begin
      {name}_rvalid <= 0;
      {name}_in_r <= 0;
    end else begin
      {name}_rleft <= {name}_rleft - 1;
      {name}_rnext = ({name}_raddr_q & ~((32'd1 << {name}_rsize_q) - 32'd1)) + (32'd1 << {name}_rsize_q);
      {name}_rmask = (({name}_rlen_q + 32'd1) << {name}_rsize_q) - 32'd1;
      if ({name}_rburst_q == 2'd0)
        {name}_raddr_q <= {name}_raddr_q;
      else if ({name}_rburst_q == 2'd2)
        {name}_raddr_q <= ({name}_raddr_q & ~{name}_rmask) | ({name}_rnext & {name}_rmask);
      else
        {name}_raddr_q <= {name}_rnext;
      {name}_rvalid <= 0;
    end
  end
end
"""


def axi_source_tasks_sv(name, seen):
    dw = seen[f"{name}_wdata"]
    bw = dw // 8
    id_w = seen[f"{name}_awid"]
    return f"""
reg {name}_in_read = 0;
reg [1:0] {name}_last_bresp = 0;
reg [1:0] {name}_rresp_vec [0:31];
reg [{dw - 1}:0] {name}_rdata_vec [0:31];

always @(posedge clk) if (reset_n) begin
  if ({name}_rvalid && !{name}_in_read) begin
    $display("ASSERT_FAIL:NARROW_MERGE.EXTRA_R_BEAT cycle=%0d", cycle);
    $fatal(1);
  end
end

task {name}_write_ex;
  input [{id_w - 1}:0] id;
  input [31:0] addr;
  input [7:0] beats_m1;
  input [2:0] sz;
  input [1:0] burst;
  input [3:0] cache;
  input [7:0] tag_byte;
  integer bi, li, wait_c, l0, l1;
  reg [31:0] cur_a, nxt_a, wmask;
  reg [{bw - 1}:0] stb;
  reg [{dw - 1}:0] dat;
  begin
    cur_a = addr;
    wmask = ((beats_m1 + 32'd1) << sz) - 32'd1;
    @(posedge clk);
    {name}_awvalid <= 1'b1;
    {name}_awid <= id;
    {name}_awaddr <= addr;
    {name}_awlen <= beats_m1;
    {name}_awsize <= sz;
    {name}_awburst <= burst;
    {name}_awcache <= cache;
    wait_c = 0;
    @(posedge clk);
    while ({name}_awready !== 1'b1) begin
      wait_c = wait_c + 1;
      check(wait_c < 600, "WRITE_AW_TIMEOUT");
      @(posedge clk);
    end
    {name}_awvalid <= 1'b0;
    for (bi = 0; bi <= beats_m1; bi = bi + 1) begin
      l0 = cur_a & ({bw} - 1);
      l1 = ((cur_a & ~((32'd1 << sz) - 32'd1)) & ({bw} - 1)) + (1 << sz);
      stb = 0;
      dat = 0;
      for (li = 0; li < {bw}; li = li + 1) begin
        dat[li * 8 +: 8] = tag_byte + bi[7:0] * 8'd17 + li[7:0];
        if (li >= l0 && li < l1)
          stb[li] = 1'b1;
      end
      {name}_wvalid <= 1'b1;
      {name}_wdata <= dat;
      {name}_wstrb <= stb;
      {name}_wlast <= (bi == beats_m1);
      wait_c = 0;
      @(posedge clk);
      while ({name}_wready !== 1'b1) begin
        wait_c = wait_c + 1;
        check(wait_c < 600, "WRITE_W_TIMEOUT");
        @(posedge clk);
      end
      nxt_a = (cur_a & ~((32'd1 << sz) - 32'd1)) + (32'd1 << sz);
      if (burst == 2'd0)
        cur_a = cur_a;
      else if (burst == 2'd2)
        cur_a = (cur_a & ~wmask) | (nxt_a & wmask);
      else
        cur_a = nxt_a;
    end
    {name}_wvalid <= 1'b0;
    {name}_wlast <= 1'b0;
    {name}_wstrb <= 0;
    wait_c = 0;
    while ({name}_bvalid !== 1'b1) begin
      wait_c = wait_c + 1;
      check(wait_c < 600, "WRITE_B_TIMEOUT");
      @(posedge clk);
    end
    {name}_last_bresp = {name}_bresp;
    check({name}_bid === id, "WRITE_BID");
    @(posedge clk);
  end
endtask

task {name}_read_and_verify;
  input [{id_w - 1}:0] id;
  input [31:0] addr;
  input [7:0] beats_m1;
  input [2:0] sz;
  input [1:0] burst;
  input [3:0] cache;
  integer ri, li, wait_c, l0, l1;
  reg [31:0] cur_a, nxt_a, rmask, byte_a;
  reg mapped;
  reg [7:0] exp_b, got_b;
  begin
    cur_a = addr;
    rmask = ((beats_m1 + 32'd1) << sz) - 32'd1;
    @(posedge clk);
    {name}_in_read <= 1'b1;
    {name}_arvalid <= 1'b1;
    {name}_arid <= id;
    {name}_araddr <= addr;
    {name}_arlen <= beats_m1;
    {name}_arsize <= sz;
    {name}_arburst <= burst;
    {name}_arcache <= cache;
    wait_c = 0;
    @(posedge clk);
    while ({name}_arready !== 1'b1) begin
      wait_c = wait_c + 1;
      check(wait_c < 600, "READ_AR_TIMEOUT");
      @(posedge clk);
    end
    {name}_arvalid <= 1'b0;
    ri = 0;
    wait_c = 0;
    while (ri <= beats_m1) begin
      @(posedge clk);
      wait_c = wait_c + 1;
      check(wait_c < 600, "READ_R_TIMEOUT");
      if ({name}_rvalid && {name}_rready) begin
        {name}_rresp_vec[ri] = {name}_rresp;
        {name}_rdata_vec[ri] = {name}_rdata;
        check({name}_rid === id, "READ_RID");
        check({name}_rlast === (ri == beats_m1), "READ_RLAST");
        mapped = (cur_a >= 32'h0000_0800) && (cur_a < 32'h0000_0840);
        if (mapped)
          check({name}_rresp === 2'd0, "MAPPED_RRESP");
        else
          check({name}_rresp === 2'd3, "UNMAPPED_RRESP");
        l0 = cur_a & ({bw} - 1);
        l1 = ((cur_a & ~((32'd1 << sz) - 32'd1)) & ({bw} - 1)) + (1 << sz);
        for (li = l0; li < l1; li = li + 1) begin
          byte_a = (cur_a & ~({bw} - 1)) + li;
          got_b = {name}_rdata[li * 8 +: 8];
          exp_b = mapped ? t0_mem[byte_a & 32'hff] : 8'h00;
          check(got_b === exp_b, "BEAT_DATA");
        end
        if (ri == beats_m1)
          {name}_in_read <= 1'b0;
        nxt_a = (cur_a & ~((32'd1 << sz) - 32'd1)) + (32'd1 << sz);
        if (burst == 2'd0)
          cur_a = cur_a;
        else if (burst == 2'd2)
          cur_a = (cur_a & ~rmask) | (nxt_a & rmask);
        else
          cur_a = nxt_a;
        ri = ri + 1;
        wait_c = 0;
      end
    end
    repeat (16) @(posedge clk);
  end
endtask
"""


def build_tb(module_name, decls, conns, models, tasks, body, label):
    decl_text = "\n".join(decls)
    conn_text = ",\n  ".join(conns)
    return f"""`timescale 1ns/1ps
module tb;
reg clk = 0;
always #5 clk = ~clk;
reg reset_n = 0;
integer cycle = 0;
{decl_text}

{module_name} dut (
  {conn_text}
);

task check;
  input ok;
  input [8*64-1:0] tag;
  begin
    if (ok !== 1'b1) begin
      $display("ASSERT_FAIL:NARROW_MERGE.%0s cycle=%0d", tag, cycle);
      $fatal(1);
    end
  end
endtask

always @(posedge clk) if (reset_n) begin
  cycle <= cycle + 1;
  check(cycle < 20000, "PROGRESS");
end

{models}
{tasks}

initial begin
  reset_n = 0;
  repeat (8) @(posedge clk);
  reset_n = 1;
  repeat (4) @(posedge clk);
{body}
  repeat (16) @(posedge clk);
  $display("NOCLOOM_PASS narrow_merge_miss {label}");
  $finish;
end
endmodule
"""


def case_mo1_64():
    """64-bit source with max_outstanding=1: extra R beat on unaligned sub-page miss reads."""
    cfg = dict(
        schema_version=10,
        name="narrow_merge_mo1_64",
        address_width=32,
        clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk", reset_port="reset_n")],
        initiators=[
            dict(
                name="m0", clock_domain="main", protocol="axi4", data_width=64,
                id_width=2, len_width=8, max_outstanding=1, default_target="t1",
                narrow_bursts="merge_modifiable",
            )
        ],
        targets=[
            dict(
                name="t0", clock_domain="main", protocol="axi4", data_width=64,
                address_width=32, id_width=4, len_width=8, max_outstanding=4,
                attributes="amba",
                mappings=[dict(base="0x800", size="0x40", local_address="0x0")],
            ),
            dict(
                name="t1", clock_domain="main", protocol="axi4", data_width=32,
                address_width=32, id_width=4, len_width=8, max_outstanding=4,
                attributes="amba",
                mappings=[dict(base="0x2000", size="0x1000", local_address="0x0")],
            ),
        ],
        connectivity=dict(m0=[dict(target="t0"), dict(target="t1")]),
        transport=dict(data_width=64),
        output=dict(backend="verilog", language="verilog_2001"),
    )

    def tb(mapping):
        decls, conns, seen = port_wiring(mapping)
        models = "\n".join([
            axi_byte_target_sv("t0", seen, 256, 0x25, rd_lat=4),
            axi_byte_target_sv("t1", seen, 4096, 0x91, rd_lat=0),
        ])
        tasks = axi_source_tasks_sv("m0", seen)
        body = """
  // Non-modifiable narrow INCR reads leaving [0x800, 0x840) (aligned and unaligned starts)
  m0_read_and_verify(2'd0, 32'h0000_0838, 8'd7, 3'd1, 2'd1, 4'd0);
  m0_read_and_verify(2'd1, 32'h0000_083a, 8'd11, 3'd1, 2'd1, 4'd0);
  m0_read_and_verify(2'd0, 32'h0000_083b, 8'd5, 3'd1, 2'd1, 4'd0);
  m0_read_and_verify(2'd1, 32'h0000_083d, 8'd5, 3'd0, 2'd1, 4'd0);

  // Unaligned sub-page miss starts (INCR, modifiable INCR, FIXED)
  m0_read_and_verify(2'd0, 32'h0000_0842, 8'd0, 3'd1, 2'd1, 4'd0);
  m0_read_and_verify(2'd0, 32'h0000_0842, 8'd3, 3'd1, 2'd1, 4'd3);
  m0_read_and_verify(2'd0, 32'h0000_0842, 8'd2, 3'd1, 2'd0, 4'd0);

  // Modifiable narrow INCR reads leaving [0x800, 0x840) (aligned and unaligned starts)
  m0_read_and_verify(2'd0, 32'h0000_0838, 8'd7, 3'd1, 2'd1, 4'd3);
  m0_read_and_verify(2'd1, 32'h0000_0839, 8'd7, 3'd1, 2'd1, 4'd3);

  // Non-modifiable and modifiable narrow INCR writes leaving [0x800, 0x840)
  m0_write_ex(2'd0, 32'h0000_0838, 8'd7, 3'd1, 2'd1, 4'd0, 8'h30);
  check(m0_last_bresp === 2'd3 && t1_aw_cnt == 0, "MO1_NM_WRITE_LEAVE");
  m0_read_and_verify(2'd0, 32'h0000_0838, 8'd7, 3'd1, 2'd1, 4'd0);

  m0_write_ex(2'd1, 32'h0000_083b, 8'd6, 3'd1, 2'd1, 4'd3, 8'h70);
  check(m0_last_bresp === 2'd3 && t1_aw_cnt == 0, "MO1_MOD_UNALIGN_WRITE_LEAVE");
  m0_read_and_verify(2'd1, 32'h0000_0838, 8'd7, 3'd1, 2'd1, 4'd3);

  // WRAP reads and writes: inside [0x800, 0x840) and crossing out/back over [0x800, 0x880)
  m0_write_ex(2'd0, 32'h0000_0838, 8'd7, 3'd1, 2'd2, 4'd0, 8'h90);
  check(m0_last_bresp === 2'd0, "MO1_WRAP_IN_W");
  m0_read_and_verify(2'd0, 32'h0000_0838, 8'd7, 3'd1, 2'd2, 4'd0);
  m0_read_and_verify(2'd0, 32'h0000_0838, 8'd7, 3'd1, 2'd2, 4'd3);

  m0_write_ex(2'd0, 32'h0000_0830, 8'd15, 3'd3, 2'd2, 4'd0, 8'hB0);
  check(m0_last_bresp === 2'd3 && t1_aw_cnt == 0, "MO1_WRAP_CROSS_W");
  m0_read_and_verify(2'd0, 32'h0000_0830, 8'd15, 3'd3, 2'd2, 4'd0);

  // FIXED reads and writes (aligned and unaligned, non-modifiable and modifiable)
  m0_write_ex(2'd0, 32'h0000_0812, 8'd3, 3'd1, 2'd0, 4'd0, 8'hD0);
  check(m0_last_bresp === 2'd0, "MO1_FIXED_MAPPED_W");
  m0_read_and_verify(2'd0, 32'h0000_0812, 8'd3, 3'd1, 2'd0, 4'd0);
  m0_read_and_verify(2'd0, 32'h0000_0813, 8'd0, 3'd0, 2'd0, 4'd3);
"""
        return build_tb(mapping["module"], decls, conns, models, tasks, body, "mo1_64")

    return cfg, tb


def case_mo3_mixed():
    """64-bit and 32-bit sources with max_outstanding=3: mapped beats must precede miss tail."""
    cfg = dict(
        schema_version=10,
        name="narrow_merge_mo3",
        address_width=32,
        clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk", reset_port="reset_n")],
        initiators=[
            dict(
                name="m0", clock_domain="main", protocol="axi4", data_width=64,
                id_width=2, len_width=8, max_outstanding=3, default_target="t1",
                narrow_bursts="merge_modifiable",
            ),
            dict(
                name="m1", clock_domain="main", protocol="axi4", data_width=32,
                id_width=2, len_width=8, max_outstanding=3, default_target="t1",
                narrow_bursts="merge_modifiable",
            ),
        ],
        targets=[
            dict(
                name="t0", clock_domain="main", protocol="axi4", data_width=64,
                address_width=32, id_width=4, len_width=8, max_outstanding=4,
                attributes="amba",
                mappings=[dict(base="0x800", size="0x40", local_address="0x0")],
            ),
            dict(
                name="t1", clock_domain="main", protocol="axi4", data_width=32,
                address_width=32, id_width=4, len_width=8, max_outstanding=4,
                attributes="amba",
                mappings=[dict(base="0x2000", size="0x1000", local_address="0x0")],
            ),
        ],
        connectivity=dict(
            m0=[dict(target="t0"), dict(target="t1")],
            m1=[dict(target="t0"), dict(target="t1")],
        ),
        transport=dict(data_width=32),
        output=dict(backend="verilog", language="verilog_2001"),
    )

    def tb(mapping):
        decls, conns, seen = port_wiring(mapping)
        models = "\n".join([
            axi_byte_target_sv("t0", seen, 256, 0x47, rd_lat=6),
            axi_byte_target_sv("t1", seen, 4096, 0x83, rd_lat=0),
        ])
        tasks = "\n".join([
            axi_source_tasks_sv("m0", seen),
            axi_source_tasks_sv("m1", seen),
        ])
        body = """
  // m1 (32-bit, max_outstanding=3): non-modifiable narrow INCR reads leaving [0x800, 0x840)
  m1_read_and_verify(2'd0, 32'h0000_0838, 8'd7, 3'd1, 2'd1, 4'd0);
  m1_read_and_verify(2'd1, 32'h0000_083a, 8'd11, 3'd1, 2'd1, 4'd0);
  m1_read_and_verify(2'd0, 32'h0000_083b, 8'd5, 3'd1, 2'd1, 4'd0);
  // Modifiable narrow INCR reads, writes, WRAP, and single-beat FIXED on m1
  m1_read_and_verify(2'd0, 32'h0000_083a, 8'd11, 3'd1, 2'd1, 4'd3);
  m1_write_ex(2'd0, 32'h0000_083a, 8'd7, 3'd1, 2'd1, 4'd0, 8'h55);
  check(m1_last_bresp === 2'd3 && t1_aw_cnt == 0, "M1_NM_WRITE_LEAVE");
  m1_read_and_verify(2'd0, 32'h0000_0838, 8'd7, 3'd1, 2'd1, 4'd0);
  m1_read_and_verify(2'd1, 32'h0000_0838, 8'd7, 3'd1, 2'd2, 4'd0);
  m1_read_and_verify(2'd0, 32'h0000_0812, 8'd0, 3'd1, 2'd0, 4'd0);
  m1_read_and_verify(2'd0, 32'h0000_0842, 8'd0, 3'd1, 2'd0, 4'd0);

  // m0 (64-bit, max_outstanding=3): both serialization and 4-byte miss address alignment
  m0_read_and_verify(2'd0, 32'h0000_0838, 8'd7, 3'd1, 2'd1, 4'd0);
  m0_read_and_verify(2'd1, 32'h0000_083a, 8'd11, 3'd1, 2'd1, 4'd0);
  m0_read_and_verify(2'd0, 32'h0000_083b, 8'd5, 3'd1, 2'd1, 4'd3);
  m0_write_ex(2'd1, 32'h0000_0839, 8'd6, 3'd1, 2'd1, 4'd3, 8'hAA);
  check(m0_last_bresp === 2'd3 && t1_aw_cnt == 0, "M0_MOD_WRITE_LEAVE");
  m0_read_and_verify(2'd1, 32'h0000_0838, 8'd7, 3'd1, 2'd1, 4'd0);
  m0_read_and_verify(2'd0, 32'h0000_0830, 8'd15, 3'd3, 2'd2, 4'd0);
"""
        return build_tb(mapping["module"], decls, conns, models, tasks, body, "mo3_mixed")

    return cfg, tb


def case_cross_target_128():
    """128-bit merge_modifiable read crossing slow t0 into fast t1 must keep target data ordered."""
    cfg = dict(
        schema_version=10,
        name="narrow_merge_cross_128",
        address_width=32,
        clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk", reset_port="reset_n")],
        initiators=[
            dict(
                name="m0", clock_domain="main", protocol="axi4", data_width=128,
                id_width=2, len_width=8, max_outstanding=4,
                narrow_bursts="merge_modifiable",
            )
        ],
        targets=[
            dict(
                name="t0", clock_domain="main", protocol="axi4", data_width=64,
                address_width=32, id_width=4, len_width=8, max_outstanding=4,
                attributes="amba",
                mappings=[dict(base="0x0", size="0x800", local_address="0x0")],
            ),
            dict(
                name="t1", clock_domain="main", protocol="axi4", data_width=64,
                address_width=32, id_width=4, len_width=8, max_outstanding=4,
                attributes="amba",
                mappings=[dict(base="0x800", size="0x800", local_address="0x0")],
            ),
        ],
        connectivity=dict(m0=[dict(target="t0"), dict(target="t1")]),
        transport=dict(data_width=64),
        output=dict(backend="verilog", language="verilog_2001"),
    )

    def tb(mapping):
        decls, conns, seen = port_wiring(mapping)
        models = "\n".join([
            axi_byte_target_sv("t0", seen, 2048, 0x25, rd_lat=10),
            axi_byte_target_sv("t1", seen, 2048, 0x91, rd_lat=0),
        ])
        tasks = """
reg m0_in_read = 0;
always @(posedge clk) if (reset_n) begin
  if (m0_rvalid && !m0_in_read) begin
    $display("ASSERT_FAIL:NARROW_MERGE.EXTRA_R_BEAT cycle=%0d", cycle);
    $fatal(1);
  end
end

task m0_cross_read_verify;
  input [1:0] id;
  input [31:0] addr;
  input [7:0] beats_m1;
  input [2:0] sz;
  input [3:0] cache;
  integer ri, li, wait_c, l0, l1;
  reg [31:0] cur_a, nxt_a, byte_a;
  reg [7:0] exp_b, got_b;
  begin
    cur_a = addr;
    @(posedge clk);
    m0_in_read <= 1'b1;
    m0_arvalid <= 1'b1;
    m0_arid <= id;
    m0_araddr <= addr;
    m0_arlen <= beats_m1;
    m0_arsize <= sz;
    m0_arburst <= 2'd1;
    m0_arcache <= cache;
    wait_c = 0;
    @(posedge clk);
    while (m0_arready !== 1'b1) begin
      wait_c = wait_c + 1;
      check(wait_c < 600, "READ_AR_TIMEOUT");
      @(posedge clk);
    end
    m0_arvalid <= 1'b0;
    ri = 0;
    wait_c = 0;
    while (ri <= beats_m1) begin
      @(posedge clk);
      wait_c = wait_c + 1;
      check(wait_c < 600, "READ_R_TIMEOUT");
      if (m0_rvalid && m0_rready) begin
        check(m0_rid === id, "READ_RID");
        check(m0_rlast === (ri == beats_m1), "READ_RLAST");
        check(m0_rresp === 2'd0, "CROSS_RRESP");
        l0 = cur_a & 15;
        l1 = ((cur_a & ~((32'd1 << sz) - 32'd1)) & 15) + (1 << sz);
        for (li = l0; li < l1; li = li + 1) begin
          byte_a = (cur_a & ~32'd15) + li;
          got_b = m0_rdata[li * 8 +: 8];
          exp_b = (byte_a < 32'h0000_0800) ? t0_mem[byte_a & 32'h7ff]
                                           : t1_mem[(byte_a - 32'h0000_0800) & 32'h7ff];
          check(got_b === exp_b, "CROSS_BEAT_DATA");
        end
        if (ri == beats_m1)
          m0_in_read <= 1'b0;
        nxt_a = (cur_a & ~((32'd1 << sz) - 32'd1)) + (32'd1 << sz);
        cur_a = nxt_a;
        ri = ri + 1;
        wait_c = 0;
      end
    end
    repeat (16) @(posedge clk);
  end
endtask
"""
        body = """
  // Non-modifiable narrow INCR reads crossing from slow t0 [0x0, 0x800) into fast t1 [0x800, 0x1000)
  m0_cross_read_verify(2'd0, 32'h0000_07e4, 8'd10, 3'd3, 4'd0);
  m0_cross_read_verify(2'd1, 32'h0000_07e8, 8'd7, 3'd3, 4'd0);
  m0_cross_read_verify(2'd2, 32'h0000_07f4, 8'd5, 3'd2, 4'd0);
  // Modifiable narrow INCR read across the same boundary
  m0_cross_read_verify(2'd3, 32'h0000_07e4, 8'd10, 3'd3, 4'd3);
"""
        return build_tb(mapping["module"], decls, conns, models, tasks, body, "cross_target_128")

    return cfg, tb


def run_case(cli, work_root, label, cfg, tb_fn, engine=None, sim_config=None):
    work_root.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix=f"{label}-", dir=work_root))
    cfg_path = work / "config.yaml"
    cfg_path.write_text(json.dumps(cfg, indent=2) + "\n")
    gen = subprocess.run(
        [cli, "generate", str(cfg_path), "--out-dir", str(work / "rtl")],
        capture_output=True, text=True, timeout=120,
    )
    assert gen.returncode == 0, gen.stderr + gen.stdout
    mapping = json.loads(next((work / "rtl").glob("*.map.json")).read_text())
    (work / "network.v").write_text(
        generated_rtl(work / "rtl" / (mapping["module"] + ".v"))
    )
    (work / "tb.sv").write_text(tb_fn(mapping))
    res = Simulation(
        work, "network.v", engine=engine, config=sim_config,
        compile_timeout=240, run_timeout=120,
    ).run()
    assert res.returncode == 0, res.stdout[-6000:]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--case", action="append", help="Run only named cases")
    add_arguments(parser)
    args = parser.parse_args()
    work = args.work.resolve()
    cases = [
        ("mo1_64", case_mo1_64),
        ("mo3_mixed", case_mo3_mixed),
        ("cross_target_128", case_cross_target_128),
    ]
    selected = set(args.case) if args.case else None
    ran = 0
    for label, builder in cases:
        if selected and label not in selected:
            continue
        cfg, tb_fn = builder()
        run_case(args.cli, work, label, cfg, tb_fn,
                 engine=args.sim, sim_config=args.sim_config)
        ran += 1
    assert ran > 0, f"No case matched {selected}"


if __name__ == "__main__":
    main()
