"""Verify sub-page route-class isolation: unconnected classes answer DECERR without target access."""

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


def axi_target_sv(name, seen, init_word):
    dw = seen[f"{name}_wdata"]
    bytes_w = dw // 8
    id_w = seen[f"{name}_awid"]
    return f"""
integer {name}_aw_cnt = 0, {name}_ar_cnt = 0;
reg [31:0] {name}_mem [0:511];
integer {name}_mi, {name}_bi;
initial begin
  for ({name}_mi = 0; {name}_mi < 512; {name}_mi = {name}_mi + 1)
    {name}_mem[{name}_mi] = 32'h{init_word:08x};
end
reg {name}_in_w = 0, {name}_in_r = 0;
reg [31:0] {name}_waddr_q = 0, {name}_raddr_q = 0;
reg [{id_w - 1}:0] {name}_awid_q = 0, {name}_arid_q = 0;
reg [7:0] {name}_rleft = 0;
reg [2:0] {name}_wsize_q = 2, {name}_rsize_q = 2;
always @(posedge clk) if (!reset_n) begin
  {name}_awready <= 0; {name}_wready <= 0; {name}_bvalid <= 0; {name}_bresp <= 0;
  {name}_arready <= 0; {name}_rvalid <= 0; {name}_rresp <= 0;
  {name}_in_w <= 0; {name}_in_r <= 0;
end else begin
  {name}_awready <= !{name}_in_w && !{name}_bvalid;
  if ({name}_awvalid && {name}_awready) begin
    {name}_aw_cnt <= {name}_aw_cnt + 1;
    {name}_awready <= 0;
    {name}_in_w <= 1;
    {name}_wready <= 1;
    {name}_waddr_q <= {name}_awaddr;
    {name}_wsize_q <= {name}_awsize;
    {name}_awid_q <= {name}_awid;
  end
  if ({name}_wvalid && {name}_wready) begin
    for ({name}_bi = 0; {name}_bi < {bytes_w}; {name}_bi = {name}_bi + 1) begin
      if ({name}_wstrb[{name}_bi]) begin
        {name}_mem[((({name}_waddr_q & ~({bytes_w} - 1)) + {name}_bi) >> 2) & 9'h1ff][(({name}_waddr_q + {name}_bi) & 3) * 8 +: 8]
          <= {name}_wdata[{name}_bi * 8 +: 8];
      end
    end
    {name}_waddr_q <= {name}_waddr_q + (32'd1 << {name}_wsize_q);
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
  end else if ({name}_in_r && !{name}_rvalid) begin
    {name}_rvalid <= 1;
    {name}_rresp <= 0;
    {name}_rid <= {name}_arid_q;
    {name}_rlast <= ({name}_rleft == 0);
    {name}_rdata <= 0;
    for ({name}_bi = 0; {name}_bi < {bytes_w}; {name}_bi = {name}_bi + 4) begin
      {name}_rdata[{name}_bi * 8 +: 32] <= {name}_mem[((({name}_raddr_q & ~({bytes_w} - 1)) + {name}_bi) >> 2) & 9'h1ff];
    end
  end else if ({name}_rvalid && {name}_rready) begin
    if ({name}_rleft == 0) begin
      {name}_rvalid <= 0;
      {name}_in_r <= 0;
    end else begin
      {name}_rleft <= {name}_rleft - 1;
      {name}_raddr_q <= {name}_raddr_q + (32'd1 << {name}_rsize_q);
      {name}_rvalid <= 0;
    end
  end
end
"""


def apb_flow_target_sv(name, flow_idx, init_word):
    tag = f"{name}_f{flow_idx}"
    s = f"_{flow_idx}"
    return f"""
integer {tag}_w_cnt = 0, {tag}_r_cnt = 0;
reg [31:0] {tag}_mem = 32'h{init_word:08x};
always @(posedge clk) if (!reset_n) begin
  {name}_pready{s} <= 1'b1; {name}_pslverr{s} <= 1'b0; {name}_prdata{s} <= 32'h{init_word:08x};
end else begin
  {name}_pready{s} <= 1'b1; {name}_pslverr{s} <= 1'b0;
  if ({name}_psel{s} && !{name}_penable{s} && !{name}_pwrite{s})
    {name}_prdata{s} <= {tag}_mem;
  if ({name}_psel{s} && {name}_penable{s}) begin
    if ({name}_pwrite{s}) begin
      {tag}_w_cnt <= {tag}_w_cnt + 1;
      {tag}_mem <= {name}_pwdata{s};
    end else begin
      {tag}_r_cnt <= {tag}_r_cnt + 1;
      {name}_prdata{s} <= {tag}_mem;
    end
  end
end
"""


def axi_source_tasks_sv(name, seen):
    dw = seen[f"{name}_wdata"]
    strb_w = dw // 8
    id_w = seen[f"{name}_awid"]
    return f"""
reg [1:0] {name}_last_bresp = 0;
reg [1:0] {name}_burst = 2'd1;
reg [1:0] {name}_rresp_vec [0:15];
reg [31:0] {name}_rdata_vec [0:15];
task {name}_write;
  input [{id_w - 1}:0] id;
  input [31:0] addr;
  input [7:0] beats_m1;
  input [2:0] sz;
  input [31:0] word0;
  integer bi;
  begin
    @(posedge clk);
    {name}_awvalid <= 1'b1;
    {name}_awid <= id;
    {name}_awaddr <= addr;
    {name}_awlen <= beats_m1;
    {name}_awsize <= sz;
    {name}_awburst <= {name}_burst;
    @(posedge clk);
    while ({name}_awready !== 1'b1) @(posedge clk);
    {name}_awvalid <= 1'b0;
    for (bi = 0; bi <= beats_m1; bi = bi + 1) begin
      {name}_wvalid <= 1'b1;
      {name}_wdata <= {{{dw // 32}{{(word0 + bi)}}}};
      {name}_wstrb <= {{{strb_w}{{1'b1}}}};
      {name}_wlast <= (bi == beats_m1);
      @(posedge clk);
      while ({name}_wready !== 1'b1) @(posedge clk);
    end
    {name}_wvalid <= 1'b0;
    {name}_wlast <= 1'b0;
    while ({name}_bvalid !== 1'b1) @(posedge clk);
    {name}_last_bresp = {name}_bresp;
    @(posedge clk);
  end
endtask

task {name}_read;
  input [{id_w - 1}:0] id;
  input [31:0] addr;
  input [7:0] beats_m1;
  input [2:0] sz;
  integer ri;
  begin
    @(posedge clk);
    {name}_arvalid <= 1'b1;
    {name}_arid <= id;
    {name}_araddr <= addr;
    {name}_arlen <= beats_m1;
    {name}_arsize <= sz;
    {name}_arburst <= {name}_burst;
    @(posedge clk);
    while ({name}_arready !== 1'b1) @(posedge clk);
    {name}_arvalid <= 1'b0;
    ri = 0;
    while (ri <= beats_m1) begin
      @(posedge clk);
      if ({name}_rvalid && {name}_rready) begin
        {name}_rresp_vec[ri] = {name}_rresp;
        {name}_rdata_vec[ri] = {name}_rdata[31:0];
        ri = ri + 1;
      end
    end
  end
endtask
"""


def build_tb(module_name, decls, conns, models_sv, tasks_sv, body_sv, label):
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
      $display("ASSERT_FAIL:SUBPAGE_CLASS.%0s cycle=%0d", tag, cycle);
      $fatal(1);
    end
  end
endtask

always @(posedge clk) if (reset_n) begin
  cycle <= cycle + 1;
  check(cycle < 15000, "PROGRESS");
end

{models_sv}
{tasks_sv}

initial begin
  reset_n = 0;
  repeat (8) @(posedge clk);
  reset_n = 1;
  repeat (4) @(posedge clk);
{body_sv}
  repeat (12) @(posedge clk);
  $display("NOCLOOM_PASS subpage_route_classes {label}");
  $finish;
end
endmodule
"""


def base_target(name, base, size, dw=32, extra=None):
    t = dict(
        name=name,
        clock_domain="main",
        protocol="axi4",
        data_width=dw,
        id_width=4,
        len_width=8,
        max_outstanding=2,
        attributes="amba",
        mappings=[] if base is None else [dict(base=hex(base), size=hex(size))],
    )
    if extra:
        t.update(extra)
    return t


def case_outstanding_and_defaults():
    """Named and automatic default targets, and one or two outstanding bursts per initiator."""
    cfg = dict(
        schema_version=10,
        name="subpage_class_base",
        address_width=32,
        clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk", reset_port="reset_n")],
        initiators=[
            dict(
                name="m0", clock_domain="main", protocol="axi4", data_width=32,
                id_width=2, len_width=8, max_outstanding=2,
                route_classes=["f0", "f1"], default_class="f1",
                id_ranges=[dict(first=0, last=1, **{"class": "f0"})],
            ),
            dict(
                name="m1", clock_domain="main", protocol="axi4", data_width=32,
                id_width=2, len_width=8, max_outstanding=1,
                route_classes=["f0", "f1"], default_class="f1",
                id_ranges=[dict(first=0, last=1, **{"class": "f0"})],
            ),
            dict(
                name="m2", clock_domain="main", protocol="axi4", data_width=32,
                id_width=2, len_width=8, max_outstanding=2, default_target="t2",
                route_classes=["c0", "c1", "c2", "c3"], default_class="c3",
                id_ranges=[
                    dict(first=0, last=0, **{"class": "c0"}),
                    dict(first=1, last=1, **{"class": "c1"}),
                    dict(first=2, last=2, **{"class": "c2"}),
                ],
            ),
            dict(
                name="m3", clock_domain="main", protocol="axi4", data_width=32,
                id_width=2, len_width=8, max_outstanding=1,
                route_classes=["f0", "f1"], default_class="f1",
                id_ranges=[dict(first=0, last=1, **{"class": "f0"})],
            ),
        ],
        targets=[
            base_target("t0", 0x0, 0x400),
            base_target("t1", 0x400, 0x400),
            base_target("t2", 0x1400, 0x400),
            base_target("t3", 0x1000, 0x400),
            base_target("t4", 0x2000, 0x1000),
        ],
        connectivity=dict(
            m0=[
                dict(target="t0", source_path=0),
                dict(target="t1", source_path=0),
                dict(target="t1", source_path=1),
            ],
            m1=[
                dict(target="t2", source_path=0),
                dict(target="t3", source_path=0),
                dict(target="t3", source_path=1),
            ],
            m2=[
                dict(target="t2", source_path=0),
                dict(target="t2", source_path=2),
                dict(target="t3", source_path=0),
                dict(target="t3", source_path=1),
                dict(target="t3", source_path=2),
                dict(target="t4", source_path=3),
            ],
            m3=[
                dict(target="t0", source_path=0),
                dict(target="t1", source_path=0),
                dict(target="t1", source_path=1),
            ],
        ),
        transport=dict(data_width=32),
        output=dict(backend="verilog", language="verilog_2001"),
    )

    def tb(mapping):
        decls, conns, seen = port_wiring(mapping)
        models = "\n".join([
            axi_target_sv("t0", seen, 0x11112222),
            axi_target_sv("t1", seen, 0x33334444),
            axi_target_sv("t2", seen, 0x55556666),
            axi_target_sv("t3", seen, 0x77778888),
            axi_target_sv("t4", seen, 0x9999AAAA),
        ])
        tasks = "\n".join(axi_source_tasks_sv(n, seen) for n in ("m0", "m1", "m2", "m3"))
        body = """
  // m0 (max_outstanding=2, t0@0x0 f0-only, t1@0x400 f0+f1): legal seed then refused f1 write
  m0_write(2'd0, 32'h0000_0020, 8'd0, 3'd2, 32'hAAAA_5555);
  check(m0_last_bresp === 2'd0 && t0_aw_cnt == 1 && t0_mem[8] === 32'hAAAA_5555, "M0_SEED_W");
  m0_write(2'd2, 32'h0000_0020, 8'd0, 3'd2, 32'hDEAD_BEEF);
  check(m0_last_bresp === 2'd3, "M0_F1_W_DECERR");
  check(t0_aw_cnt == 1 && t1_aw_cnt == 0 && t0_mem[8] === 32'hAAAA_5555, "M0_F1_W_NO_HANDSHAKE");
  // Legal access immediately after refused write
  m0_read(2'd1, 32'h0000_0020, 8'd0, 3'd2);
  check(m0_rresp_vec[0] === 2'd0 && m0_rdata_vec[0] === 32'hAAAA_5555 && t0_ar_cnt == 1, "M0_POST_W_LEGAL_R");
  m0_write(2'd2, 32'h0000_0420, 8'd0, 3'd2, 32'h1234_5678);
  check(m0_last_bresp === 2'd0 && t1_aw_cnt == 1 && t1_mem[8] === 32'h1234_5678, "M0_F1_T1_LEGAL_W");
  // Refused f1 read at t0@0x20 followed by legal f0 write and read
  m0_read(2'd3, 32'h0000_0020, 8'd0, 3'd2);
  check(m0_rresp_vec[0] === 2'd3 && m0_rdata_vec[0] === 32'h0 && t0_ar_cnt == 1, "M0_F1_R_DECERR");
  m0_write(2'd0, 32'h0000_0020, 8'd0, 3'd2, 32'h55AA_66BB);
  m0_read(2'd1, 32'h0000_0020, 8'd0, 3'd2);
  check(m0_last_bresp === 2'd0 && m0_rresp_vec[0] === 2'd0 && m0_rdata_vec[0] === 32'h55AA_66BB, "M0_POST_R_LEGAL");
  check(t0_aw_cnt == 2 && t0_ar_cnt == 2, "M0_COUNTS_SINGLE");

  // Crossing 4-beat INCR on f1 from unconnected t0 (0x3F8..0x3FF) into connected t1 (0x400..0x407)
  m0_write(2'd2, 32'h0000_03F8, 8'd3, 3'd2, 32'hCAFE_0000);
  check(m0_last_bresp === 2'd3, "M0_CROSS_W_DECERR");
  check(t0_aw_cnt == 2 && t0_mem[254] === 32'h1111_2222 && t0_mem[255] === 32'h1111_2222, "M0_CROSS_W_T0_INTACT");
  check(t1_aw_cnt == 2 && t1_mem[0] === 32'hCAFE_0002 && t1_mem[1] === 32'hCAFE_0003, "M0_CROSS_W_T1_COMMITTED");
  m0_write(2'd0, 32'h0000_03F8, 8'd1, 3'd2, 32'hBEEF_1000);
  check(m0_last_bresp === 2'd0 && t0_aw_cnt == 3 && t0_mem[254] === 32'hBEEF_1000, "M0_POST_CROSS_W_LEGAL");
  m0_read(2'd3, 32'h0000_03F8, 8'd3, 3'd2);
  check(m0_rresp_vec[0] === 2'd3 && m0_rresp_vec[1] === 2'd3 && m0_rdata_vec[0] === 32'h0 && m0_rdata_vec[1] === 32'h0, "M0_CROSS_R_HEAD_DECERR");
  check(m0_rresp_vec[2] === 2'd0 && m0_rresp_vec[3] === 2'd0 && m0_rdata_vec[2] === 32'hCAFE_0002 && m0_rdata_vec[3] === 32'hCAFE_0003, "M0_CROSS_R_TAIL_OK");
  check(t0_ar_cnt == 2 && t1_ar_cnt == 1, "M0_CROSS_R_COUNTS");
  m0_read(2'd1, 32'h0000_03F8, 8'd0, 3'd2);
  check(m0_rresp_vec[0] === 2'd0 && m0_rdata_vec[0] === 32'hBEEF_1000 && t0_ar_cnt == 3, "M0_POST_CROSS_R_LEGAL");

  // m1 (max_outstanding=1, t2@0x1400 f0-only, t3@0x1000 f0+f1)
  m1_write(2'd0, 32'h0000_1420, 8'd0, 3'd2, 32'h2222_3333);
  check(m1_last_bresp === 2'd0 && t2_aw_cnt == 1 && t2_mem[8] === 32'h2222_3333, "M1_SEED_W");
  m1_write(2'd2, 32'h0000_1420, 8'd0, 3'd2, 32'hDEAD_1420);
  check(m1_last_bresp === 2'd3 && t2_aw_cnt == 1 && t2_mem[8] === 32'h2222_3333, "M1_F1_W_DECERR");
  m1_read(2'd1, 32'h0000_1420, 8'd0, 3'd2);
  check(m1_rresp_vec[0] === 2'd0 && m1_rdata_vec[0] === 32'h2222_3333 && t2_ar_cnt == 1, "M1_POST_W_LEGAL_R");
  m1_read(2'd3, 32'h0000_1420, 8'd0, 3'd2);
  check(m1_rresp_vec[0] === 2'd3 && m1_rdata_vec[0] === 32'h0 && t2_ar_cnt == 1, "M1_F1_R_DECERR");
  m1_write(2'd2, 32'h0000_1020, 8'd0, 3'd2, 32'h7777_0001);
  m1_read(2'd2, 32'h0000_1020, 8'd0, 3'd2);
  check(m1_last_bresp === 2'd0 && m1_rresp_vec[0] === 2'd0 && m1_rdata_vec[0] === 32'h7777_0001, "M1_POST_R_LEGAL_T3");

  // m2 (max_outstanding=2, default_target=t2, 4 route classes c0..c3)
  m2_write(2'd2, 32'h0000_1440, 8'd0, 3'd2, 32'hC2C2_0001);
  check(m2_last_bresp === 2'd0 && t2_aw_cnt == 2 && t2_mem[16] === 32'hC2C2_0001, "M2_C2_SEED_W");
  m2_write(2'd1, 32'h0000_1440, 8'd0, 3'd2, 32'hDEAD_C1C1);
  check(m2_last_bresp === 2'd3 && t2_aw_cnt == 2 && t2_mem[16] === 32'hC2C2_0001, "M2_C1_W_DECERR");
  m2_read(2'd0, 32'h0000_1440, 8'd0, 3'd2);
  check(m2_rresp_vec[0] === 2'd0 && m2_rdata_vec[0] === 32'hC2C2_0001 && t2_ar_cnt == 2, "M2_POST_C1_W_LEGAL");
  m2_read(2'd1, 32'h0000_1440, 8'd0, 3'd2);
  check(m2_rresp_vec[0] === 2'd3 && m2_rdata_vec[0] === 32'h0 && t2_ar_cnt == 2, "M2_C1_R_DECERR");
  m2_read(2'd2, 32'h0000_1440, 8'd0, 3'd2);
  check(m2_rresp_vec[0] === 2'd0 && m2_rdata_vec[0] === 32'hC2C2_0001 && t2_ar_cnt == 3, "M2_POST_C1_R_LEGAL");
  m2_write(2'd3, 32'h0000_1440, 8'd0, 3'd2, 32'hDEAD_C3C3);
  check(m2_last_bresp === 2'd3 && t2_aw_cnt == 2 && t2_mem[16] === 32'hC2C2_0001, "M2_C3_W_DECERR");
  m2_write(2'd3, 32'h0000_2020, 8'd0, 3'd2, 32'hC3C3_9999);
  m2_read(2'd3, 32'h0000_2020, 8'd0, 3'd2);
  check(m2_last_bresp === 2'd0 && m2_rresp_vec[0] === 2'd0 && m2_rdata_vec[0] === 32'hC3C3_9999, "M2_POST_C3_LEGAL_T4");

  // m1: 4-beat INCR on f1 from connected t3 into unconnected t2
  m1_write(2'd2, 32'h0000_13F8, 8'd3, 3'd2, 32'hACE0_0000);
  check(m1_last_bresp === 2'd3 && t2_aw_cnt == 2 && t2_mem[0] === 32'h5555_6666, "M1_LEAVE_W_T2_INTACT");
  check(t3_mem[254] === 32'hACE0_0000 && t3_mem[255] === 32'hACE0_0001, "M1_LEAVE_W_T3_COMMITTED");
  m1_read(2'd3, 32'h0000_13F8, 8'd3, 3'd2);
  check(m1_rresp_vec[0] === 2'd0 && m1_rdata_vec[0] === 32'hACE0_0000 && m1_rresp_vec[1] === 2'd0 && m1_rdata_vec[1] === 32'hACE0_0001, "M1_LEAVE_R_HEAD_OK");
  check(m1_rresp_vec[2] === 2'd3 && m1_rresp_vec[3] === 2'd3 && t2_ar_cnt == 3, "M1_LEAVE_R_TAIL_DECERR");

  // m3 (max_outstanding=1): 8-beat INCR on f1 from unconnected t0 into connected t1
  m3_write(2'd2, 32'h0000_03F0, 8'd7, 3'd2, 32'hD0D0_0000);
  check(m3_last_bresp === 2'd3 && t0_aw_cnt == 3 && t0_mem[252] === 32'h1111_2222 && t0_mem[255] === 32'hBEEF_1001, "M3_ENTER_W_T0_INTACT");
  check(t1_mem[0] === 32'hD0D0_0004 && t1_mem[1] === 32'hD0D0_0005 && t1_mem[2] === 32'hD0D0_0006 && t1_mem[3] === 32'hD0D0_0007, "M3_ENTER_W_T1_COMMITTED");
  m3_read(2'd3, 32'h0000_03F0, 8'd7, 3'd2);
  check(m3_rresp_vec[0] === 2'd3 && m3_rresp_vec[3] === 2'd3 && m3_rdata_vec[3] === 32'h0 && t0_ar_cnt == 3, "M3_ENTER_R_HEAD_DECERR");
  check(m3_rresp_vec[4] === 2'd0 && m3_rdata_vec[4] === 32'hD0D0_0004 && m3_rresp_vec[7] === 2'd0 && m3_rdata_vec[7] === 32'hD0D0_0007, "M3_ENTER_R_TAIL_OK");
"""
        return build_tb(mapping["module"], decls, conns, models, tasks, body, "base_cases")

    return cfg, tb


def case_expanded_subpage():
    """64-bit wide source, non-default sub-page order, nested sub-page, stripe and target flows."""
    cfg = dict(
        schema_version=10,
        name="subpage_class_expanded",
        address_width=32,
        clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk", reset_port="reset_n")],
        initiators=[
            dict(
                name="mw", clock_domain="main", protocol="axi4", data_width=64,
                id_width=2, len_width=8, max_outstanding=1,
                route_classes=["f0", "f1"], default_class="f1",
                id_ranges=[dict(first=0, last=1, **{"class": "f0"})],
            )
        ],
        targets=[
            base_target("t0", 0x400, 0x400, dw=32),
            base_target("t1", 0x0, 0x400, dw=64),
            base_target("tin", 0x2400, 0x400, dw=32),
            base_target("tout", 0x2000, 0x1000, dw=32),
            base_target("s0", None, 0, dw=32),
            base_target("s1", None, 0, dw=32),
            dict(
                name="tp", clock_domain="main", protocol="apb4", data_width=32,
                address_width=12, attributes="amba", flows=2,
                mappings=[
                    dict(base="0x3800", size="0x400", flow=0, local_address="0x0"),
                    dict(base="0x3C00", size="0x400", flow=1, local_address="0x400"),
                ],
            ),
        ],
        address_stripes=[
            dict(
                name="st", base="0x3000", size="0x800", stripe_bytes=64,
                members=[dict(target="s0"), dict(target="s1")],
            )
        ],
        connectivity=dict(
            mw=[
                dict(target="t0", source_path=0),
                dict(target="t1", source_path=0),
                dict(target="t1", source_path=1),
                dict(target="tin", source_path=0),
                dict(target="tout", source_path=0),
                dict(target="tout", source_path=1),
                dict(target="s0", source_path=0),
                dict(target="s1", source_path=0),
                dict(target="tp", source_path=0, target_path=0),
                dict(target="tp", source_path=0, target_path=1),
                dict(target="tp", source_path=1, target_path=1),
            ]
        ),
        transport=dict(data_width=32),
        output=dict(backend="verilog", language="verilog_2001"),
    )

    def tb(mapping):
        decls, conns, seen = port_wiring(mapping)
        models = "\n".join([
            axi_target_sv("t0", seen, 0x10101010),
            axi_target_sv("t1", seen, 0x20202020),
            axi_target_sv("tin", seen, 0x30303030),
            axi_target_sv("tout", seen, 0x40404040),
            axi_target_sv("s0", seen, 0x50505050),
            axi_target_sv("s1", seen, 0x60606060),
            apb_flow_target_sv("tp", 0, 0x70707070),
            apb_flow_target_sv("tp", 1, 0x80808080),
        ])
        tasks = axi_source_tasks_sv("mw", seen)
        body = """
  // 1. t0@0x400 f0-only, t1@0x0 f0+f1 on a 64-bit source
  mw_write(2'd0, 32'h0000_0420, 8'd0, 3'd3, 32'hA1A1_0420);
  check(mw_last_bresp === 2'd0 && t0_aw_cnt == 1 && t0_mem[8] === 32'hA1A1_0420, "MW_T0_SEED");
  mw_write(2'd2, 32'h0000_0420, 8'd0, 3'd3, 32'hDEAD_0420);
  check(mw_last_bresp === 2'd3 && t0_aw_cnt == 1 && t0_mem[8] === 32'hA1A1_0420, "MW_T0_F1_W_DECERR");
  mw_read(2'd1, 32'h0000_0420, 8'd0, 3'd2);
  check(mw_rresp_vec[0] === 2'd0 && mw_rdata_vec[0] === 32'hA1A1_0420 && t0_ar_cnt == 1, "MW_T0_POST_W_LEGAL");
  mw_read(2'd3, 32'h0000_0420, 8'd0, 3'd3);
  check(mw_rresp_vec[0] === 2'd3 && mw_rdata_vec[0] === 32'h0 && t0_ar_cnt == 1, "MW_T0_F1_R_DECERR");
  mw_read(2'd0, 32'h0000_0420, 8'd0, 3'd2);
  check(mw_rresp_vec[0] === 2'd0 && mw_rdata_vec[0] === 32'hA1A1_0420 && t0_ar_cnt == 2, "MW_T0_POST_R_LEGAL");

  // 2. Nested sub-page tin@0x2400 (f0-only) inside tout@0x2000 (f0+f1): f1 must DECERR, not hit tout
  mw_write(2'd0, 32'h0000_2420, 8'd0, 3'd2, 32'hB2B2_2420);
  check(mw_last_bresp === 2'd0 && tin_aw_cnt == 1 && tin_mem[8] === 32'hB2B2_2420, "MW_TIN_SEED");
  mw_write(2'd2, 32'h0000_2420, 8'd0, 3'd2, 32'hDEAD_2420);
  check(mw_last_bresp === 2'd3 && tin_aw_cnt == 1 && tout_aw_cnt == 0 && tin_mem[8] === 32'hB2B2_2420, "MW_TIN_F1_W_NO_FALLTHROUGH");
  mw_read(2'd0, 32'h0000_2420, 8'd0, 3'd2);
  check(mw_rresp_vec[0] === 2'd0 && mw_rdata_vec[0] === 32'hB2B2_2420 && tin_ar_cnt == 1, "MW_TIN_POST_W_LEGAL");
  mw_read(2'd3, 32'h0000_2420, 8'd0, 3'd2);
  check(mw_rresp_vec[0] === 2'd3 && mw_rdata_vec[0] === 32'h0 && tin_ar_cnt == 1 && tout_ar_cnt == 0, "MW_TIN_F1_R_NO_FALLTHROUGH");
  mw_write(2'd2, 32'h0000_2100, 8'd0, 3'd2, 32'hC3C3_2100);
  mw_read(2'd2, 32'h0000_2100, 8'd0, 3'd2);
  check(mw_last_bresp === 2'd0 && mw_rresp_vec[0] === 2'd0 && mw_rdata_vec[0] === 32'hC3C3_2100 && tout_aw_cnt == 1, "MW_TOUT_F1_LEGAL");

  // 3. Cut-page striped region [0x3000, 0x3800) (f0-only) + multi-flow APB target tp@0x3800/0x3C00
  mw_write(2'd0, 32'h0000_3010, 8'd0, 3'd2, 32'hD4D4_3010);
  mw_write(2'd0, 32'h0000_3050, 8'd0, 3'd2, 32'hD4D4_3050);
  mw_write(2'd0, 32'h0000_3820, 8'd0, 3'd2, 32'hE5E5_3820);
  check(s0_aw_cnt == 1 && s1_aw_cnt == 1 && tp_f0_w_cnt == 1, "MW_STRIPE_APB_SEED");
  mw_write(2'd2, 32'h0000_3010, 8'd0, 3'd2, 32'hDEAD_3010);
  check(mw_last_bresp === 2'd3 && s0_aw_cnt == 1 && s0_mem[4] === 32'hD4D4_3010, "MW_STRIPE_S0_F1_W_DECERR");
  mw_read(2'd1, 32'h0000_3010, 8'd0, 3'd2);
  check(mw_rresp_vec[0] === 2'd0 && mw_rdata_vec[0] === 32'hD4D4_3010 && s0_ar_cnt == 1, "MW_STRIPE_S0_POST_W_LEGAL");
  mw_read(2'd3, 32'h0000_3050, 8'd0, 3'd2);
  check(mw_rresp_vec[0] === 2'd3 && mw_rdata_vec[0] === 32'h0 && s1_ar_cnt == 0, "MW_STRIPE_S1_F1_R_DECERR");
  mw_read(2'd0, 32'h0000_3050, 8'd0, 3'd2);
  check(mw_rresp_vec[0] === 2'd0 && mw_rdata_vec[0] === 32'hD4D4_3050 && s1_ar_cnt == 1, "MW_STRIPE_S1_POST_R_LEGAL");
  mw_write(2'd2, 32'h0000_3820, 8'd0, 3'd2, 32'hDEAD_3820);
  check(mw_last_bresp === 2'd3 && tp_f0_w_cnt == 1 && tp_f0_mem === 32'hE5E5_3820, "MW_APB_F0_F1_W_DECERR");
  mw_read(2'd3, 32'h0000_3820, 8'd0, 3'd2);
  check(mw_rresp_vec[0] === 2'd3 && mw_rdata_vec[0] === 32'h0 && tp_f0_r_cnt == 0, "MW_APB_F0_F1_R_DECERR");
  mw_read(2'd0, 32'h0000_3820, 8'd0, 3'd2);
  check(mw_rresp_vec[0] === 2'd0 && mw_rdata_vec[0] === 32'hE5E5_3820 && tp_f0_r_cnt == 1, "MW_APB_F0_POST_LEGAL");
  mw_write(2'd2, 32'h0000_3C20, 8'd0, 3'd2, 32'hF6F6_3C20);
  mw_read(2'd3, 32'h0000_3C20, 8'd0, 3'd2);
  check(mw_last_bresp === 2'd0 && mw_rresp_vec[0] === 2'd0 && mw_rdata_vec[0] === 32'hF6F6_3C20 && tp_f1_w_cnt == 1, "MW_APB_F1_LEGAL");
"""
        return build_tb(mapping["module"], decls, conns, models, tasks, body, "expanded_cases")

    return cfg, tb


def case_wrap():
    """WRAP containers larger than a window: refused and connected parts alternate in one burst."""
    cfg = dict(
        schema_version=10,
        name="subpage_class_wrap",
        address_width=32,
        clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk", reset_port="reset_n")],
        initiators=[
            dict(
                name="m0", clock_domain="main", protocol="axi4", data_width=32,
                id_width=2, len_width=8, max_outstanding=1,
                route_classes=["f0", "f1"], default_class="f1",
                id_ranges=[dict(first=0, last=1, **{"class": "f0"})],
                default_target="t2",
            )
        ],
        targets=[
            base_target("t0", 0x1000, 0x20),
            base_target("t1", 0x1020, 0x20),
            base_target("t2", 0x2000, 0x1000),
        ],
        connectivity=dict(
            m0=[
                dict(target="t0", source_path=0),
                dict(target="t1", source_path=0),
                dict(target="t1", source_path=1),
                dict(target="t2", source_path=0),
                dict(target="t2", source_path=1),
            ]
        ),
        transport=dict(data_width=32),
        output=dict(backend="verilog", language="verilog_2001"),
    )

    def tb(mapping):
        decls, conns, seen = port_wiring(mapping)
        models = "\n".join([
            axi_target_sv("t0", seen, 0x11112222),
            axi_target_sv("t1", seen, 0x33334444),
            axi_target_sv("t2", seen, 0x55556666),
        ])
        body = """
  // 16-beat WRAP over 0x1000..0x103F from 0x1030: t1 beats 0..3, t0 beats 4..11, t1 beats 12..15
  m0_burst = 2'd2;
  m0_write(2'd2, 32'h0000_1030, 8'd15, 3'd2, 32'hA0A0_0000);
  check(m0_last_bresp === 2'd3 && t0_aw_cnt == 0 && t0_mem[0] === 32'h1111_2222 && t0_mem[7] === 32'h1111_2222, "WRAP_F1_W_T0_INTACT");
  check(t1_mem[4] === 32'hA0A0_0000 && t1_mem[7] === 32'hA0A0_0003, "WRAP_F1_W_T1_HEAD");
  check(t1_mem[0] === 32'hA0A0_000C && t1_mem[3] === 32'hA0A0_000F, "WRAP_F1_W_T1_TAIL");
  m0_read(2'd3, 32'h0000_1030, 8'd15, 3'd2);
  check(m0_rresp_vec[0] === 2'd0 && m0_rdata_vec[0] === 32'hA0A0_0000 && m0_rdata_vec[3] === 32'hA0A0_0003, "WRAP_F1_R_HEAD");
  check(m0_rresp_vec[4] === 2'd3 && m0_rresp_vec[11] === 2'd3 && m0_rdata_vec[4] === 32'h0 && t0_ar_cnt == 0, "WRAP_F1_R_DECERR");
  check(m0_rresp_vec[12] === 2'd0 && m0_rdata_vec[12] === 32'hA0A0_000C && m0_rdata_vec[15] === 32'hA0A0_000F, "WRAP_F1_R_TAIL");
  // From the refused window: t0 beats 0..3, t1 beats 4..11, t0 beats 12..15
  m0_write(2'd3, 32'h0000_1010, 8'd15, 3'd2, 32'hB0B0_0000);
  check(m0_last_bresp === 2'd3 && t0_aw_cnt == 0 && t0_mem[4] === 32'h1111_2222, "WRAP_F1_W2_T0_INTACT");
  check(t1_mem[0] === 32'hB0B0_0004 && t1_mem[7] === 32'hB0B0_000B, "WRAP_F1_W2_T1");
  // The connected class reaches both windows
  m0_write(2'd0, 32'h0000_1030, 8'd15, 3'd2, 32'hC0C0_0000);
  m0_read(2'd1, 32'h0000_1030, 8'd15, 3'd2);
  check(m0_last_bresp === 2'd0 && t0_mem[0] === 32'hC0C0_0004 && t0_mem[7] === 32'hC0C0_000B, "WRAP_F0_W");
  check(m0_rresp_vec[4] === 2'd0 && m0_rdata_vec[4] === 32'hC0C0_0004 && m0_rdata_vec[15] === 32'hC0C0_000F, "WRAP_F0_R");
"""
        return build_tb(mapping["module"], decls, conns, models, axi_source_tasks_sv("m0", seen),
                        body, "wrap_cases")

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
    add_arguments(parser)
    args = parser.parse_args()
    work = args.work.resolve()
    for label, builder in (
        ("base", case_outstanding_and_defaults),
        ("expanded", case_expanded_subpage),
        ("wrap", case_wrap),
    ):
        cfg, tb_fn = builder()
        run_case(args.cli, work, label, cfg, tb_fn,
                 engine=args.sim, sim_config=args.sim_config)


if __name__ == "__main__":
    main()
