"""Verify initiator width clamp ignores unreachable overlapping target and stripe windows."""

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


def expected_byte(offset, seed):
    return ((seed + ((offset & 0xFF) * 37)) ^ ((offset >> 4) & 0xFF)) & 0xFF


def apb_target_sv(name, seen, mem_bytes, seed):
    dw = seen[f"{name}_pwdata"]
    bw = dw // 8
    mask = mem_bytes - 1
    strb = f"{name}_pstrb" if f"{name}_pstrb" in seen else f"{{{bw}{{1'b1}}}}"
    return f"""
integer {name}_rd_cnt = 0, {name}_wr_cnt = 0;
reg [7:0] {name}_mem [0:{mem_bytes - 1}];
integer {name}_mi, {name}_bi;
initial begin
  for ({name}_mi = 0; {name}_mi < {mem_bytes}; {name}_mi = {name}_mi + 1)
    {name}_mem[{name}_mi] = (8'h{seed:02x} + ({name}_mi[7:0] * 8'd37)) ^ {name}_mi[11:4];
end
always @(posedge clk) if (!reset_n) begin
  {name}_pready <= 1'b1; {name}_pslverr <= 1'b0; {name}_prdata <= 0;
end else begin
  {name}_pready <= 1'b1; {name}_pslverr <= 1'b0;
  if ({name}_psel && !{name}_penable && !{name}_pwrite) begin
    for ({name}_bi = 0; {name}_bi < {bw}; {name}_bi = {name}_bi + 1)
      {name}_prdata[{name}_bi*8 +: 8] <=
        {name}_mem[(({name}_paddr & ~({bw} - 1)) + {name}_bi) & {mask}];
  end
  if ({name}_psel && {name}_penable && {name}_pready) begin
    if ({name}_pwrite) begin
      {name}_wr_cnt <= {name}_wr_cnt + 1;
      for ({name}_bi = 0; {name}_bi < {bw}; {name}_bi = {name}_bi + 1)
        if (({strb} >> {name}_bi) & 1'b1)
          {name}_mem[(({name}_paddr & ~({bw} - 1)) + {name}_bi) & {mask}] <=
            {name}_pwdata[{name}_bi*8 +: 8];
    end else begin
      {name}_rd_cnt <= {name}_rd_cnt + 1;
    end
  end
end
"""


def axi4_target_sv(name, seen, mem_bytes, seed, max_len=255):
    dw = seen[f"{name}_wdata"]
    bw = dw // 8
    id_w = seen[f"{name}_awid"]
    mask = mem_bytes - 1
    return f"""
integer {name}_rd_cnt = 0, {name}_wr_cnt = 0, {name}_bad_len = 0;
reg [7:0] {name}_mem [0:{mem_bytes - 1}];
integer {name}_mi, {name}_bi;
initial begin
  for ({name}_mi = 0; {name}_mi < {mem_bytes}; {name}_mi = {name}_mi + 1)
    {name}_mem[{name}_mi] = (8'h{seed:02x} + ({name}_mi[7:0] * 8'd37)) ^ {name}_mi[11:4];
end
reg {name}_in_w = 0, {name}_in_r = 0;
reg [31:0] {name}_waddr_q = 0, {name}_raddr_q = 0;
reg [{id_w - 1}:0] {name}_awid_q = 0, {name}_arid_q = 0;
reg [7:0] {name}_rleft = 0, {name}_rlen_q = 0, {name}_wlen_q = 0;
reg [2:0] {name}_wsize_q = 2, {name}_rsize_q = 2;
reg [1:0] {name}_wburst_q = 1, {name}_rburst_q = 1;
reg [31:0] {name}_wnext = 0, {name}_wmask = 0, {name}_rnext = 0, {name}_rmask = 0;
always @(posedge clk) if (!reset_n) begin
  {name}_awready <= 0; {name}_wready <= 0; {name}_bvalid <= 0; {name}_bresp <= 0; {name}_bid <= 0;
  {name}_arready <= 0; {name}_rvalid <= 0; {name}_rresp <= 0; {name}_rid <= 0; {name}_rlast <= 0;
  {name}_rdata <= 0; {name}_in_w <= 0; {name}_in_r <= 0;
end else begin
  {name}_awready <= !{name}_in_w && !{name}_bvalid;
  if ({name}_awvalid && {name}_awready) begin
    {name}_wr_cnt <= {name}_wr_cnt + 1;
    if ({name}_awlen > {max_len}) {name}_bad_len <= {name}_bad_len + 1;
    {name}_awready <= 0; {name}_in_w <= 1; {name}_wready <= 1;
    {name}_waddr_q <= {name}_awaddr; {name}_wsize_q <= {name}_awsize;
    {name}_wlen_q <= {name}_awlen; {name}_wburst_q <= {name}_awburst; {name}_awid_q <= {name}_awid;
  end
  if ({name}_wvalid && {name}_wready) begin
    for ({name}_bi = 0; {name}_bi < {bw}; {name}_bi = {name}_bi + 1)
      if ({name}_wstrb[{name}_bi])
        {name}_mem[(({name}_waddr_q & ~({bw} - 1)) + {name}_bi) & {mask}] <=
          {name}_wdata[{name}_bi*8 +: 8];
    {name}_wnext = ({name}_waddr_q & ~((32'd1 << {name}_wsize_q) - 32'd1)) + (32'd1 << {name}_wsize_q);
    {name}_wmask = (({name}_wlen_q + 32'd1) << {name}_wsize_q) - 32'd1;
    if ({name}_wburst_q == 2'd0) {name}_waddr_q <= {name}_waddr_q;
    else if ({name}_wburst_q == 2'd2)
      {name}_waddr_q <= ({name}_waddr_q & ~{name}_wmask) | ({name}_wnext & {name}_wmask);
    else {name}_waddr_q <= {name}_wnext;
    if ({name}_wlast) begin
      {name}_wready <= 0; {name}_in_w <= 0; {name}_bvalid <= 1; {name}_bresp <= 0;
      {name}_bid <= {name}_awid_q;
    end
  end
  if ({name}_bvalid && {name}_bready) {name}_bvalid <= 0;

  {name}_arready <= !{name}_in_r && !{name}_rvalid;
  if ({name}_arvalid && {name}_arready) begin
    {name}_rd_cnt <= {name}_rd_cnt + 1;
    if ({name}_arlen > {max_len}) {name}_bad_len <= {name}_bad_len + 1;
    {name}_arready <= 0; {name}_in_r <= 1; {name}_arid_q <= {name}_arid;
    {name}_raddr_q <= {name}_araddr; {name}_rsize_q <= {name}_arsize;
    {name}_rleft <= {name}_arlen; {name}_rlen_q <= {name}_arlen; {name}_rburst_q <= {name}_arburst;
  end else if ({name}_in_r && !{name}_rvalid) begin
    {name}_rvalid <= 1; {name}_rresp <= 0; {name}_rid <= {name}_arid_q;
    {name}_rlast <= ({name}_rleft == 0);
    for ({name}_bi = 0; {name}_bi < {bw}; {name}_bi = {name}_bi + 1)
      {name}_rdata[{name}_bi*8 +: 8] <=
        {name}_mem[(({name}_raddr_q & ~({bw} - 1)) + {name}_bi) & {mask}];
  end else if ({name}_rvalid && {name}_rready) begin
    if ({name}_rleft == 0) begin
      {name}_rvalid <= 0; {name}_in_r <= 0;
    end else begin
      {name}_rleft <= {name}_rleft - 1;
      {name}_rnext = ({name}_raddr_q & ~((32'd1 << {name}_rsize_q) - 32'd1)) + (32'd1 << {name}_rsize_q);
      {name}_rmask = (({name}_rlen_q + 32'd1) << {name}_rsize_q) - 32'd1;
      if ({name}_rburst_q == 2'd0) {name}_raddr_q <= {name}_raddr_q;
      else if ({name}_rburst_q == 2'd2)
        {name}_raddr_q <= ({name}_raddr_q & ~{name}_rmask) | ({name}_rnext & {name}_rmask);
      else {name}_raddr_q <= {name}_rnext;
      {name}_rvalid <= 0;
    end
  end
end
"""


def axi4lite_target_sv(name, seen, mem_bytes, seed):
    dw = seen[f"{name}_wdata"]
    bw = dw // 8
    mask = mem_bytes - 1
    return f"""
integer {name}_rd_cnt = 0, {name}_wr_cnt = 0;
reg [7:0] {name}_mem [0:{mem_bytes - 1}];
integer {name}_mi, {name}_bi;
initial begin
  for ({name}_mi = 0; {name}_mi < {mem_bytes}; {name}_mi = {name}_mi + 1)
    {name}_mem[{name}_mi] = (8'h{seed:02x} + ({name}_mi[7:0] * 8'd37)) ^ {name}_mi[11:4];
end
reg {name}_got_aw = 0, {name}_got_w = 0;
reg [31:0] {name}_aw_q = 0, {name}_aw_eff = 0;
reg [{dw - 1}:0] {name}_wd_q = 0, {name}_wd_eff = 0;
reg [{bw - 1}:0] {name}_ws_q = 0, {name}_ws_eff = 0;
always @(posedge clk) if (!reset_n) begin
  {name}_awready <= 1; {name}_wready <= 1; {name}_bvalid <= 0; {name}_bresp <= 0;
  {name}_arready <= 1; {name}_rvalid <= 0; {name}_rresp <= 0; {name}_rdata <= 0;
  {name}_got_aw <= 0; {name}_got_w <= 0;
end else begin
  if ({name}_bvalid && {name}_bready) {name}_bvalid <= 0;
  if ({name}_awvalid && {name}_awready) begin
    {name}_aw_q <= {name}_awaddr; {name}_got_aw <= 1; {name}_awready <= 0;
  end
  if ({name}_wvalid && {name}_wready) begin
    {name}_wd_q <= {name}_wdata; {name}_ws_q <= {name}_wstrb; {name}_got_w <= 1; {name}_wready <= 0;
  end
  if (({name}_got_aw || ({name}_awvalid && {name}_awready)) &&
      ({name}_got_w || ({name}_wvalid && {name}_wready)) && !{name}_bvalid) begin
    {name}_wr_cnt <= {name}_wr_cnt + 1;
    {name}_aw_eff = {name}_got_aw ? {name}_aw_q : {name}_awaddr;
    {name}_wd_eff = {name}_got_w ? {name}_wd_q : {name}_wdata;
    {name}_ws_eff = {name}_got_w ? {name}_ws_q : {name}_wstrb;
    for ({name}_bi = 0; {name}_bi < {bw}; {name}_bi = {name}_bi + 1)
      if ({name}_ws_eff[{name}_bi])
        {name}_mem[(({name}_aw_eff & ~({bw} - 1)) + {name}_bi) & {mask}] <=
          {name}_wd_eff[{name}_bi*8 +: 8];
    {name}_got_aw <= 0; {name}_got_w <= 0; {name}_awready <= 1; {name}_wready <= 1;
    {name}_bvalid <= 1; {name}_bresp <= 0;
  end
  if ({name}_rvalid && {name}_rready) begin
    {name}_rvalid <= 0; {name}_arready <= 1;
  end else if ({name}_arvalid && {name}_arready) begin
    {name}_rd_cnt <= {name}_rd_cnt + 1;
    {name}_arready <= 0; {name}_rvalid <= 1; {name}_rresp <= 0;
    for ({name}_bi = 0; {name}_bi < {bw}; {name}_bi = {name}_bi + 1)
      {name}_rdata[{name}_bi*8 +: 8] <=
        {name}_mem[(({name}_araddr & ~({bw} - 1)) + {name}_bi) & {mask}];
  end
end
"""


def ahblite_target_sv(name, seen, mem_bytes, seed):
    dw = seen[f"{name}_hwdata"]
    bw = dw // 8
    mask = mem_bytes - 1
    hready_in = f"{name}_hready" if f"{name}_hready" in seen else "1'b1"
    return f"""
integer {name}_rd_cnt = 0, {name}_wr_cnt = 0;
reg [7:0] {name}_mem [0:{mem_bytes - 1}];
integer {name}_mi, {name}_bi;
initial begin
  for ({name}_mi = 0; {name}_mi < {mem_bytes}; {name}_mi = {name}_mi + 1)
    {name}_mem[{name}_mi] = (8'h{seed:02x} + ({name}_mi[7:0] * 8'd37)) ^ {name}_mi[11:4];
end
reg {name}_dp_valid = 0, {name}_dp_write = 0;
reg [31:0] {name}_dp_addr = 0;
reg [2:0] {name}_dp_size = 2;
always @(posedge clk) if (!reset_n) begin
  {name}_hreadyout <= 1'b1; {name}_hresp <= 0; {name}_hrdata <= 0;
  {name}_dp_valid <= 0; {name}_dp_write <= 0;
end else begin
  {name}_hreadyout <= 1'b1; {name}_hresp <= 0;
  if ({name}_dp_valid && {name}_dp_write) begin
    {name}_wr_cnt <= {name}_wr_cnt + 1;
    for ({name}_bi = 0; {name}_bi < (1 << {name}_dp_size); {name}_bi = {name}_bi + 1)
      {name}_mem[({name}_dp_addr + {name}_bi) & {mask}] <=
        {name}_hwdata[(({name}_dp_addr + {name}_bi) & ({bw} - 1))*8 +: 8];
  end
  if ({name}_hsel && {hready_in} && {name}_htrans[1]) begin
    {name}_dp_valid <= 1'b1; {name}_dp_write <= {name}_hwrite;
    {name}_dp_addr <= {name}_haddr; {name}_dp_size <= {name}_hsize;
    if (!{name}_hwrite) begin
      {name}_rd_cnt <= {name}_rd_cnt + 1;
      for ({name}_bi = 0; {name}_bi < {bw}; {name}_bi = {name}_bi + 1)
        {name}_hrdata[{name}_bi*8 +: 8] <=
          {name}_mem[(({name}_haddr & ~({bw} - 1)) + {name}_bi) & {mask}];
    end
  end else begin
    {name}_dp_valid <= 1'b0;
  end
end
"""


def initiator_tasks_sv(name, seen):
    dw = seen[f"{name}_wdata"]
    bw = dw // 8
    id_w = seen[f"{name}_awid"]
    return f"""
integer {name}_r_beats = 0;
reg [1:0] {name}_r_resp [0:31];
reg [{dw - 1}:0] {name}_r_data [0:31];
reg [1:0] {name}_b_resp = 0;

task {name}_read;
  input [{id_w - 1}:0] id;
  input [31:0] addr;
  input [7:0] len_m1;
  input [2:0] sz;
  input [1:0] burst;
  integer wc, done;
  begin
    {name}_r_beats = 0;
    @(negedge clk);
    {name}_arvalid = 1'b1; {name}_arid = id; {name}_araddr = addr;
    {name}_arlen = len_m1; {name}_arsize = sz; {name}_arburst = burst;
    {name}_arcache = 4'b0011; {name}_arprot = 3'b000; {name}_rready = 1'b1;
    wc = 0;
    @(posedge clk);
    while ({name}_arready !== 1'b1) begin
      wc = wc + 1;
      check(wc < 600, "AR_TIMEOUT");
      @(posedge clk);
    end
    @(negedge clk); {name}_arvalid = 1'b0;
    done = 0; wc = 0;
    while (!done) begin
      @(posedge clk);
      if ({name}_rvalid && {name}_rready) begin
        check({name}_rid === id, "RID");
        if ({name}_r_beats < 32) begin
          {name}_r_data[{name}_r_beats] = {name}_rdata;
          {name}_r_resp[{name}_r_beats] = {name}_rresp;
        end
        if ({name}_rlast) done = 1;
        {name}_r_beats = {name}_r_beats + 1;
        wc = 0;
      end else begin
        wc = wc + 1;
        check(wc < 600, "R_TIMEOUT");
      end
    end
    check({name}_r_beats == len_m1 + 1, "READ_BEATS");
    repeat (4) @(posedge clk);
  end
endtask

task {name}_write;
  input [{id_w - 1}:0] id;
  input [31:0] addr;
  input [7:0] len_m1;
  input [2:0] sz;
  input [1:0] burst;
  input [7:0] val_base;
  integer bi, li, wc, l0, l1;
  reg [31:0] cur_a, nxt_a, wmask;
  reg [{bw - 1}:0] stb;
  reg [{dw - 1}:0] dat;
  begin
    cur_a = addr;
    wmask = ((len_m1 + 32'd1) << sz) - 32'd1;
    @(negedge clk);
    {name}_awvalid = 1'b1; {name}_awid = id; {name}_awaddr = addr;
    {name}_awlen = len_m1; {name}_awsize = sz; {name}_awburst = burst;
    {name}_awcache = 4'b0011; {name}_awprot = 3'b000; {name}_bready = 1'b1;
    wc = 0;
    @(posedge clk);
    while ({name}_awready !== 1'b1) begin
      wc = wc + 1;
      check(wc < 600, "AW_TIMEOUT");
      @(posedge clk);
    end
    @(negedge clk); {name}_awvalid = 1'b0;
    for (bi = 0; bi <= len_m1; bi = bi + 1) begin
      l0 = cur_a & ({bw} - 1);
      l1 = ((cur_a & ~((32'd1 << sz) - 32'd1)) & ({bw} - 1)) + (1 << sz);
      stb = 0; dat = 0;
      for (li = 0; li < {bw}; li = li + 1) begin
        dat[li*8 +: 8] = val_base + bi[7:0]*8'd16 + li[7:0];
        if (li >= l0 && li < l1) stb[li] = 1'b1;
      end
      {name}_wvalid = 1'b1; {name}_wdata = dat; {name}_wstrb = stb;
      {name}_wlast = (bi == len_m1);
      wc = 0;
      @(posedge clk);
      while ({name}_wready !== 1'b1) begin
        wc = wc + 1;
        check(wc < 600, "W_TIMEOUT");
        @(posedge clk);
      end
      @(negedge clk);
      nxt_a = (cur_a & ~((32'd1 << sz) - 32'd1)) + (32'd1 << sz);
      if (burst == 2'd0) cur_a = cur_a;
      else if (burst == 2'd2) cur_a = (cur_a & ~wmask) | (nxt_a & wmask);
      else cur_a = nxt_a;
    end
    {name}_wvalid = 1'b0; {name}_wlast = 1'b0; {name}_wstrb = 0;
    wc = 0;
    @(posedge clk);
    while ({name}_bvalid !== 1'b1) begin
      wc = wc + 1;
      check(wc < 600, "B_TIMEOUT");
      @(posedge clk);
    end
    check({name}_bid === id, "BID");
    {name}_b_resp = {name}_bresp;
    repeat (4) @(posedge clk);
  end
endtask
"""


def build_tb(mod, decls, conns, targets_sv, inits_sv, body, label):
    return f"""`timescale 1ns/1ps
module tb;
reg clk = 0;
reg reset_n = 0;
always #5 clk = ~clk;
integer cycle = 0;
always @(posedge clk) if (reset_n) cycle <= cycle + 1;
{chr(10).join(decls)}
{mod} dut ({", ".join(conns)});
task check;
  input ok;
  input [255:0] tag;
  begin
    if (ok !== 1'b1) begin
      $display("ASSERT_FAIL:OWN_WINDOW.%0s cycle=%0d", tag, cycle);
      $fatal(1);
    end
  end
endtask
{targets_sv}
{inits_sv}
initial begin
  reset_n = 0;
  repeat (6) @(posedge clk);
  @(negedge clk);
  reset_n = 1;
  repeat (4) @(posedge clk);
{body}
  $display("NOCLOOM_PASS own_window case={label}");
  $finish;
end
endmodule
"""


def check_read_incr(src, addr, beats, size, mem_bytes, seed, tag="READ_DATA", stripe=False):
    lines = [f"  {src}_read(2'd0, 32'h{addr:x}, 8'd{beats - 1}, 3'd{size}, 2'd1);"]
    for b in range(beats):
        ba0 = addr + b * (1 << size)
        exp = 0
        for i in range(1 << size):
            ba = ba0 + i
            lane = ba & 7
            if stripe:
                t_idx = (ba >> 6) & 1
                loc = ((ba >> 7) << 6) | (ba & 63)
                bv = expected_byte(loc, seed[t_idx])
            else:
                bv = expected_byte(ba & (mem_bytes - 1), seed)
            exp |= bv << (lane * 8)
        lines.append(f'  check({src}_r_resp[{b}] === 2\'d0, "READ_RESP");')
        lines.append(f'  check({src}_r_data[{b}] === 64\'h{exp:016x}, "{tag}");')
    return "\n".join(lines)


def check_write_incr(src, target, addr, beats, size, mem_bytes, val_base,
                     tag="WRITE_MEM", stripe_targets=None):
    lines = [
        f"  {src}_write(2'd1, 32'h{addr:x}, 8'd{beats - 1}, 3'd{size}, 2'd1, 8'h{val_base:02x});",
        f'  check({src}_b_resp === 2\'d0, "WRITE_RESP");',
    ]
    for b in range(beats):
        ba0 = addr + b * (1 << size)
        for i in range(1 << size):
            ba = ba0 + i
            lane = ba & 7
            exp_b = (val_base + b * 16 + lane) & 0xFF
            if stripe_targets:
                t_idx = (ba >> 6) & 1
                loc = ((ba >> 7) << 6) | (ba & 63)
                t = stripe_targets[t_idx]
                lines.append(f'  check({t}_mem[{loc}] === 8\'h{exp_b:02x}, "{tag}");')
            else:
                loc = ba & (mem_bytes - 1)
                lines.append(f'  check({target}_mem[{loc}] === 8\'h{exp_b:02x}, "{tag}");')
    return "\n".join(lines)


def base_cfg(initiators, targets, connectivity, stripes=None):
    cfg = {
        "schema_version": 10,
        "name": "own_window",
        "address_width": 32,
        "reset_ports": [{"name": "reset_n"}],
        "clock_domains": [{"name": "d0", "clock_port": "clk", "reset_port": "reset_n", "gated": False}],
        "initiators": initiators,
        "targets": targets,
        "connectivity": connectivity,
        "transport": {"data_width": 64},
        "output": {"backend": "verilog", "language": "verilog_2001"},
    }
    if stripes:
        cfg["address_stripes"] = stripes
    return cfg


def narrow_overlap_case(proto, write_first=False):
    s0 = {"name": "s0", "clock_domain": "d0", "protocol": "axi4", "data_width": 64,
          "id_width": 2, "len_width": 4, "max_outstanding": 4}
    s1 = {"name": "s1", "clock_domain": "d0", "protocol": "axi4", "data_width": 64,
          "id_width": 2, "len_width": 4, "max_outstanding": 4}
    ta = {"name": "ta", "clock_domain": "d0", "protocol": "axi4", "data_width": 64,
          "len_width": 8, "max_outstanding": 1, "attributes": "amba",
          "mappings": [{"base": "0x0", "size": "0x1000"}]}
    tb = {"name": "tb", "clock_domain": "d0", "protocol": proto, "data_width": 32,
          "max_outstanding": 1, "attributes": "amba",
          "mappings": [{"base": "0x0", "size": "0x2000"}]}
    if proto == "axi4":
        tb["len_width"] = 8
    cfg = base_cfg([s0, s1], [ta, tb], {"s0": ["tb"], "s1": ["ta"]})

    def tb_fn(mapping):
        decls, conns, seen = port_wiring(mapping)
        tb_sv = {
            "apb4": apb_target_sv,
            "ahb_lite": ahblite_target_sv,
            "axi4_lite": axi4lite_target_sv,
            "axi4": axi4_target_sv,
        }[proto]("tb", seen, 8192, 0x33)
        targets_sv = axi4_target_sv("ta", seen, 4096, 0xA1) + tb_sv
        inits_sv = initiator_tasks_sv("s0", seen)
        writes = [
            check_write_incr("s0", "tb", 0xFF8, 1, 3, 8192, 0x41, "WRITE_MEM"),
            check_write_incr("s0", "tb", 0xFE0, 2, 3, 8192, 0x61, "WRITE_MEM"),
        ]
        reads = [
            check_read_incr("s0", 0xFF8, 1, 3, 8192, 0x33, "READ_DATA"),
            check_read_incr("s0", 0xFF0, 2, 3, 8192, 0x33, "READ_DATA"),
            check_read_incr("s0", 0x1008, 1, 3, 8192, 0x33, "READ_OUTSIDE"),
        ]
        body_steps = ["  tb_rd_cnt = 0; tb_wr_cnt = 0;"]
        body_steps.extend(writes if write_first else (reads + writes))
        body_steps.extend([
            # Negative control on reached narrow target: wide FIXED still answers SLVERR.
            "  s0_read(2'd2, 32'hff8, 8'd1, 3'd3, 2'd0);",
            '  check(s0_r_resp[0] === 2\'d2 && s0_r_resp[1] === 2\'d2, "NARROW_FIXED_SLVERR");',
            # Unmapped address still answers DECERR.
            "  s0_read(2'd3, 32'h8000, 8'd0, 3'd3, 2'd0);",
            '  check(s0_r_resp[0] === 2\'d3, "UNMAPPED_DECERR");',
            '  check(ta_rd_cnt == 0 && ta_wr_cnt == 0, "TA_QUIET");',
        ])
        tag = f"{proto}_write" if write_first else proto
        return build_tb(mapping["module"], decls, conns, targets_sv, inits_sv, "\n".join(body_steps), tag)

    return cfg, tb_fn


def case_axi4_piece_len():
    s0 = {"name": "s0", "clock_domain": "d0", "protocol": "axi4", "data_width": 64,
          "id_width": 2, "len_width": 8, "max_outstanding": 4}
    s1 = {"name": "s1", "clock_domain": "d0", "protocol": "axi4", "data_width": 64,
          "id_width": 2, "len_width": 8, "max_outstanding": 4}
    ta = {"name": "ta", "clock_domain": "d0", "protocol": "axi4", "data_width": 32,
          "len_width": 6, "max_outstanding": 1, "attributes": "amba",
          "mappings": [{"base": "0x0", "size": "0x1000"}]}
    tb = {"name": "tb", "clock_domain": "d0", "protocol": "axi4", "data_width": 32,
          "len_width": 4, "max_outstanding": 1, "attributes": "amba",
          "mappings": [{"base": "0x0", "size": "0x2000"}]}
    cfg = base_cfg([s0, s1], [ta, tb], {"s0": ["tb"], "s1": ["ta"]})

    def tb_fn(mapping):
        decls, conns, seen = port_wiring(mapping)
        targets_sv = (axi4_target_sv("ta", seen, 4096, 0xA1, max_len=63) +
                      axi4_target_sv("tb", seen, 8192, 0x33, max_len=15))
        inits_sv = initiator_tasks_sv("s0", seen)
        body = "\n".join([
            check_read_incr("s0", 0x0, 16, 3, 8192, 0x33, "PIECE_LEN_READ"),
            check_write_incr("s0", "tb", 0x100, 16, 3, 8192, 0x25, "PIECE_LEN_WRITE"),
            '  check(tb_bad_len == 0 && ta_rd_cnt == 0 && ta_wr_cnt == 0, "PIECE_LEN_LIMIT");',
        ])
        return build_tb(mapping["module"], decls, conns, targets_sv, inits_sv, body, "axi4_piece_len")

    return cfg, tb_fn


def case_reverse_fixed():
    s0 = {"name": "s0", "clock_domain": "d0", "protocol": "axi4", "data_width": 64,
          "id_width": 2, "len_width": 4, "max_outstanding": 4}
    s1 = {"name": "s1", "clock_domain": "d0", "protocol": "axi4", "data_width": 64,
          "id_width": 2, "len_width": 4, "max_outstanding": 4}
    ta = {"name": "ta", "clock_domain": "d0", "protocol": "apb4", "data_width": 32,
          "max_outstanding": 1, "attributes": "amba",
          "mappings": [{"base": "0x0", "size": "0x1000"}]}
    tb = {"name": "tb", "clock_domain": "d0", "protocol": "axi4", "data_width": 64,
          "len_width": 8, "max_outstanding": 1, "attributes": "amba",
          "mappings": [{"base": "0x0", "size": "0x2000"}]}
    tc = {"name": "tc", "clock_domain": "d0", "protocol": "apb4", "data_width": 32,
          "max_outstanding": 1, "attributes": "amba",
          "mappings": [{"base": "0x4000", "size": "0x1000"}]}
    cfg = base_cfg([s0, s1], [ta, tb, tc], {"s0": ["tb", "tc"], "s1": ["ta"]})

    def tb_fn(mapping):
        decls, conns, seen = port_wiring(mapping)
        targets_sv = (apb_target_sv("ta", seen, 4096, 0xA1) +
                      axi4_target_sv("tb", seen, 8192, 0x33) +
                      apb_target_sv("tc", seen, 4096, 0x77))
        inits_sv = initiator_tasks_sv("s0", seen)
        exp = 0
        for i in range(8):
            exp |= expected_byte(0xFF8 + i, 0x33) << (i * 8)
        body = "\n".join([
            "  s0_read(2'd0, 32'hff8, 8'd1, 3'd3, 2'd0);",
            '  check(s0_r_resp[0] === 2\'d0 && s0_r_resp[1] === 2\'d0, "FIXED_READ_RESP");',
            f'  check(s0_r_data[0] === 64\'h{exp:016x} && s0_r_data[1] === 64\'h{exp:016x}, "FIXED_READ_DATA");',
            "  s0_write(2'd1, 32'hff8, 8'd1, 3'd3, 2'd0, 8'h51);",
            '  check(s0_b_resp === 2\'d0, "FIXED_WRITE_RESP");',
            # Reached narrow target tc still rejects wide FIXED with SLVERR.
            "  s0_read(2'd2, 32'h4008, 8'd1, 3'd3, 2'd0);",
            '  check(s0_r_resp[0] === 2\'d2 && s0_r_resp[1] === 2\'d2, "TC_FIXED_SLVERR");',
            '  check(ta_rd_cnt == 0 && ta_wr_cnt == 0, "TA_QUIET");',
        ])
        return build_tb(mapping["module"], decls, conns, targets_sv, inits_sv, body, "reverse_fixed")

    return cfg, tb_fn


def case_stripe():
    s0 = {"name": "s0", "clock_domain": "d0", "protocol": "axi4", "data_width": 64,
          "id_width": 2, "len_width": 8, "max_outstanding": 4}
    s1 = {"name": "s1", "clock_domain": "d0", "protocol": "axi4", "data_width": 64,
          "id_width": 2, "len_width": 8, "max_outstanding": 4}
    ta0 = {"name": "ta0", "clock_domain": "d0", "protocol": "axi4", "data_width": 32,
           "len_width": 4, "max_outstanding": 1, "attributes": "amba"}
    ta1 = {"name": "ta1", "clock_domain": "d0", "protocol": "axi4", "data_width": 32,
           "len_width": 4, "max_outstanding": 1, "attributes": "amba"}
    tb = {"name": "tb", "clock_domain": "d0", "protocol": "apb4", "data_width": 32,
          "max_outstanding": 1, "attributes": "amba",
          "mappings": [{"base": "0x4000", "size": "0x1000"}]}
    stripes = [{
        "name": "st", "base": "0x0", "size": "0x2000", "stripe_bytes": 64, "line_bytes": 64,
        "members": [{"target": "ta0", "local_address": "0x0"},
                    {"target": "ta1", "local_address": "0x0"}],
    }]
    cfg = base_cfg([s0, s1], [ta0, ta1, tb], {"s0": ["tb"], "s1": ["ta0", "ta1"]}, stripes=stripes)

    def tb_fn(mapping):
        decls, conns, seen = port_wiring(mapping)
        targets_sv = (axi4_target_sv("ta0", seen, 4096, 0x21, max_len=15) +
                      axi4_target_sv("ta1", seen, 4096, 0x55, max_len=15) +
                      apb_target_sv("tb", seen, 4096, 0x33))
        inits_sv = initiator_tasks_sv("s0", seen) + initiator_tasks_sv("s1", seen)
        body = "\n".join([
            # s0 does not reach the stripe: wide FIXED to 0x0 must answer DECERR without stripe access.
            "  s0_read(2'd0, 32'h0, 8'd0, 3'd3, 2'd0);",
            '  check(s0_r_resp[0] === 2\'d3, "UNREACHED_STRIPE_RD_DECERR");',
            "  s0_write(2'd1, 32'h0, 8'd0, 3'd3, 2'd0, 8'h91);",
            '  check(s0_b_resp === 2\'d3, "UNREACHED_STRIPE_WR_DECERR");',
            '  check(ta0_rd_cnt == 0 && ta0_wr_cnt == 0 && ta1_rd_cnt == 0 && ta1_wr_cnt == 0, "STRIPE_QUIET");',
            # s0 reads and writes its own narrow target tb.
            check_read_incr("s0", 0x4008, 1, 3, 4096, 0x33, "S0_TB_READ"),
            check_write_incr("s0", "tb", 0x4008, 1, 3, 4096, 0x44, "S0_TB_WRITE"),
            # s1 reaches the narrow stripe: wide INCR reads and writes split across both members.
            check_read_incr("s1", 0x0, 2, 3, 4096, [0x21, 0x55], "S1_STRIPE_READ0", stripe=True),
            check_read_incr("s1", 0x40, 2, 3, 4096, [0x21, 0x55], "S1_STRIPE_READ1", stripe=True),
            check_write_incr("s1", "ta0", 0x0, 2, 3, 4096, 0x71, "S1_STRIPE_WR0", ["ta0", "ta1"]),
            check_write_incr("s1", "ta1", 0x40, 2, 3, 4096, 0x81, "S1_STRIPE_WR1", ["ta0", "ta1"]),
            # s1 wide FIXED to reached narrow stripe answers SLVERR.
            "  s1_read(2'd2, 32'h0, 8'd1, 3'd3, 2'd0);",
            '  check(s1_r_resp[0] === 2\'d2 && s1_r_resp[1] === 2\'d2, "S1_STRIPE_FIXED_SLVERR");',
            '  check(ta0_bad_len == 0 && ta1_bad_len == 0, "STRIPE_LEN_OK");',
        ])
        return build_tb(mapping["module"], decls, conns, targets_sv, inits_sv, body, "stripe")

    return cfg, tb_fn


def run_case(cli, work_root, label, cfg, tb_fn, engine=None, sim_config=None):
    work_root.mkdir(parents=True, exist_ok=True)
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
    (work / "tb.sv").write_text(tb_fn(mapping), encoding="utf-8")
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
        ("apb4", lambda: narrow_overlap_case("apb4")),
        ("ahb_lite", lambda: narrow_overlap_case("ahb_lite")),
        ("axi4_lite", lambda: narrow_overlap_case("axi4_lite")),
        ("axi4", lambda: narrow_overlap_case("axi4")),
        ("axi4_write", lambda: narrow_overlap_case("axi4", write_first=True)),
        ("axi4_piece_len", case_axi4_piece_len),
        ("reverse_fixed", case_reverse_fixed),
        ("stripe", case_stripe),
    ]
    selected = set(args.case) if args.case else None
    ran = 0
    for label, builder in cases:
        if selected and label not in selected:
            continue
        cfg, tb_fn = builder()
        run_case(args.cli, work, label, cfg, tb_fn, engine=args.sim, sim_config=args.sim_config)
        ran += 1
    assert ran > 0, f"No case matched {selected}"


if __name__ == "__main__":
    main()
