#!/usr/bin/env python3
"""Transaction simulation and Yosys synthesis checks for striped address regions.

All testbenches run through sim_engine.Simulation. Each transaction bench
verifies every byte against an independent global byte memory mapped through
the generated C header's _GLOBAL(member, offset) macro.
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

import sim_engine


def run_cli(cli: str, yaml_path: Path, out_dir: Path, extra=()) -> None:
    cmd = [cli, "generate", str(yaml_path), "--out-dir", str(out_dir),
           "--address-table", "--c-header", *extra]
    res = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if res.returncode != 0:
        raise AssertionError(f"nocloom generate failed:\n{res.stdout}\n{res.stderr}")


def run_sim(case_dir: Path, sim_args, timeout: int = 180) -> None:
    res = sim_engine.Simulation(case_dir, "network.v", engine=sim_args.sim,
                                config=sim_args.sim_config, run_timeout=timeout).run()
    if res.returncode != 0:
        raise AssertionError(f"simulation failed in {case_dir}:\n{res.stdout}\n{res.stderr}")


def verify_mem_with_c_header(cc: str, out_dir: Path, work: Path, header_name: str,
                             macro_prefix: str, base: int, mem_size: int,
                             member_dump: Path, expected_global: Path) -> None:
    """Compile and execute a C11 checker that includes the generated address header and maps
    every (member, local_off) byte through <PREFIX>_GLOBAL(member, offset) to compare against
    the initiator's expected global byte image.
    """
    checker_c = work / "verify_global.c"
    checker_bin = work / "verify_global"
    checker_c.write_text(f"""#include "{header_name}"
#include <stdio.h>
#include <stdlib.h>

static unsigned char got[{mem_size}];
static unsigned char got_seen[{mem_size}];
static unsigned char want[{mem_size}];
static unsigned char want_seen[{mem_size}];

int main(int argc, char **argv) {{
  if (argc != 3) return 2;
  FILE *fm = fopen(argv[1], "r");
  FILE *fe = fopen(argv[2], "r");
  if (!fm || !fe) {{
    fprintf(stderr, "cannot open trace files\\n");
    return 3;
  }}
  unsigned long long member = 0, local_off = 0, val = 0;
  unsigned long long mapped_count = 0;
  while (fscanf(fm, "%llu %llx %llx", &member, &local_off, &val) == 3) {{
    unsigned long long gaddr = {macro_prefix}_GLOBAL(member, local_off);
    unsigned long long base = (unsigned long long){macro_prefix}_BASE;
    if (gaddr < base || gaddr - base >= {mem_size}ULL) {{
      fprintf(stderr, "GLOBAL out of bounds: member=%llu local=0x%llx -> 0x%llx\\n",
              member, local_off, gaddr);
      return 4;
    }}
    unsigned long long idx = gaddr - base;
    if ({macro_prefix}_MEMBER(gaddr) != member || {macro_prefix}_LOCAL(gaddr) != local_off) {{
      fprintf(stderr, "Inverse mismatch at 0x%llx\\n", gaddr);
      return 5;
    }}
    got[idx] = (unsigned char)val;
    got_seen[idx] = 1;
    mapped_count++;
  }}
  unsigned long long gaddr = 0;
  unsigned long long want_count = 0;
  while (fscanf(fe, "%llx %llx", &gaddr, &val) == 2) {{
    unsigned long long base = (unsigned long long){macro_prefix}_BASE;
    if (gaddr < base || gaddr - base >= {mem_size}ULL) {{
      fprintf(stderr, "expected addr out of bounds: 0x%llx\\n", gaddr);
      return 6;
    }}
    want[gaddr - base] = (unsigned char)val;
    want_seen[gaddr - base] = 1;
    want_count++;
  }}
  fclose(fm);
  fclose(fe);
  if (want_count == 0 || mapped_count == 0) {{
    fprintf(stderr, "empty memory trace: want=%llu got=%llu\\n", want_count, mapped_count);
    return 7;
  }}
  for (unsigned long long i = 0; i < {mem_size}ULL; ++i) {{
    if (want_seen[i] != got_seen[i] || (want_seen[i] && want[i] != got[i])) {{
      fprintf(stderr, "byte mismatch at global 0x%llx: want=%u(0x%02x) got=%u(0x%02x)\\n",
              (unsigned long long){base}ULL + i, (unsigned)want_seen[i], (unsigned)want[i],
              (unsigned)got_seen[i], (unsigned)got[i]);
      return 8;
    }}
  }}
  return 0;
}}
""", encoding="utf-8")
    comp = subprocess.run(
        [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", f"-I{out_dir}",
         str(checker_c), "-o", str(checker_bin)],
        capture_output=True, text=True, check=False,
    )
    if comp.returncode != 0:
        raise AssertionError(f"C header verifier compile failed:\n{comp.stderr}")
    run = subprocess.run(
        [str(checker_bin), str(member_dump), str(expected_global)],
        capture_output=True, text=True, check=False,
    )
    if run.returncode != 0:
        raise AssertionError(f"C header global memory check failed:\n{run.stderr}")


def axi4_target_bfm(name: str, member: int, clk: str, rst: str,
                    dw: int, aw: int, iw: int, lw: int,
                    local_base: int, slice_bytes: int, stripe_bytes: int,
                    delay: int, seed: str, err_off: int = -1, axi3: bool = False) -> str:
    """Independent AXI4/AXI3 subordinate BFM with local byte storage, stripe-containment
    assertions, asymmetric response latency, LFSR backpressure, and optional SLVERR address.
    """
    sb = dw // 8
    err_cond = (
        f"(r_addr >= {aw}'d{local_base + err_off} && r_addr < {aw}'d{local_base + err_off + 16})"
        if err_off >= 0 else "1'b0"
    )
    werr_cond = (
        f"(w_addr >= {aw}'d{local_base + err_off} && w_addr < {aw}'d{local_base + err_off + 16})"
        if err_off >= 0 else "1'b0"
    )
    wid_chk = (
        f"if (nl_t_{name}_wid !== {name}_w_id) begin "
        f"$display(\"CHECK_FAIL: {name} WID mismatch\"); $finish(1); end"
        if axi3 else ""
    )
    return f"""
// --- Target BFM {name} (member {member}) ---
reg [7:0] {name}_mem [0:{slice_bytes - 1}];
reg {name}_mem_written [0:{slice_bytes - 1}];
integer {name}_aw_count, {name}_ar_count;
reg [15:0] {name}_lfsr;

// Write channel state (single outstanding per BFM step, decoupled AW/W/B with delay)
reg {name}_aw_held, {name}_w_done, {name}_b_pend;
reg [{aw - 1}:0] {name}_w_addr, {name}_w_start;
reg [{lw - 1}:0] {name}_w_len, {name}_w_cnt;
reg [2:0] {name}_w_size;
reg [1:0] {name}_w_burst, {name}_b_resp_q;
reg [{iw - 1}:0] {name}_w_id, {name}_b_id_q;
integer {name}_b_timer;

// Read channel state
reg {name}_r_active;
reg [{aw - 1}:0] {name}_r_addr, {name}_r_start;
reg [{lw - 1}:0] {name}_r_len, {name}_r_cnt;
reg [2:0] {name}_r_size;
reg [1:0] {name}_r_burst;
reg [{iw - 1}:0] {name}_r_id;
integer {name}_r_timer;

function [{aw - 1}:0] {name}_next_addr;
  input [{aw - 1}:0] cur, start_a;
  input [2:0] sz;
  input [{lw - 1}:0] ln;
  input [1:0] bt;
  reg [{aw - 1}:0] stride, aligned, wrap_sz, wrap_base, nxt;
  begin
    stride = ({aw}'d1 << sz);
    aligned = (cur / stride) * stride;
    nxt = aligned + stride;
    if (bt == 2'd0) {name}_next_addr = cur;
    else if (bt == 2'd2) begin
      wrap_sz = ({aw}'d1 << sz) * (ln + 1);
      wrap_base = (start_a / wrap_sz) * wrap_sz;
      if (nxt >= wrap_base + wrap_sz) {name}_next_addr = wrap_base;
      else {name}_next_addr = nxt;
    end else {name}_next_addr = nxt;
  end
endfunction

integer {name}_i;
initial begin
  for ({name}_i = 0; {name}_i < {slice_bytes}; {name}_i = {name}_i + 1) begin
    {name}_mem[{name}_i] = 8'h00;
    {name}_mem_written[{name}_i] = 1'b0;
  end
  {name}_aw_count = 0;
  {name}_ar_count = 0;
  {name}_lfsr = 16'h{seed};
  {name}_aw_held = 0; {name}_w_done = 0; {name}_b_pend = 0;
  {name}_r_active = 0;
  {name}_b_timer = 0; {name}_r_timer = 0;
  nl_t_{name}_awready = 0; nl_t_{name}_wready = 0;
  nl_t_{name}_bvalid = 0; nl_t_{name}_bresp = 0; nl_t_{name}_bid = 0;
  nl_t_{name}_arready = 0;
  nl_t_{name}_rvalid = 0; nl_t_{name}_rdata = 0; nl_t_{name}_rresp = 0;
  nl_t_{name}_rlast = 0; nl_t_{name}_rid = 0;
end

always @(posedge {clk}) begin : blk_{name}
  integer bi, lane;
  reg [{aw - 1}:0] w_addr, r_addr, w_off, r_off, w_s0, r_s0;
  reg [{dw - 1}:0] rword;
  reg [1:0] rresp_v;
  reg aw_fire, w_last_fire, b_fire, ar_fire, r_last_fire;
  if (!{rst}) begin
    {name}_aw_held <= 0; {name}_w_done <= 0; {name}_b_pend <= 0;
    {name}_r_active <= 0;
    {name}_b_timer <= 0; {name}_r_timer <= 0;
    nl_t_{name}_awready <= 0; nl_t_{name}_wready <= 0;
    nl_t_{name}_bvalid <= 0; nl_t_{name}_arready <= 0; nl_t_{name}_rvalid <= 0;
  end else begin
    {name}_lfsr <= {{{name}_lfsr[14:0], {name}_lfsr[15] ^ {name}_lfsr[13] ^ {name}_lfsr[12] ^ {name}_lfsr[10]}};
    aw_fire = nl_t_{name}_awvalid && nl_t_{name}_awready;
    w_last_fire = {name}_aw_held && !{name}_w_done && nl_t_{name}_wvalid && nl_t_{name}_wready && ({name}_w_cnt == {name}_w_len);
    b_fire = nl_t_{name}_bvalid && nl_t_{name}_bready;
    ar_fire = nl_t_{name}_arvalid && nl_t_{name}_arready;
    r_last_fire = nl_t_{name}_rvalid && nl_t_{name}_rready && nl_t_{name}_rlast;

    // AW accept
    if (nl_t_{name}_awvalid && nl_t_{name}_awready) begin
      {name}_aw_count = {name}_aw_count + 1;
      if (nl_t_{name}_awaddr < {aw}'d{local_base} || nl_t_{name}_awaddr >= {aw}'d{local_base + slice_bytes}) begin
        $display("CHECK_FAIL: {name} AW local addr 0x%h out of slice [0x%h, 0x%h)",
                 nl_t_{name}_awaddr, {aw}'d{local_base}, {aw}'d{local_base + slice_bytes});
        $finish(1);
      end
      {name}_aw_held <= 1;
      {name}_w_done <= 0;
      {name}_w_addr <= nl_t_{name}_awaddr;
      {name}_w_start <= nl_t_{name}_awaddr;
      {name}_w_len <= nl_t_{name}_awlen;
      {name}_w_cnt <= 0;
      {name}_w_size <= nl_t_{name}_awsize;
      {name}_w_burst <= nl_t_{name}_awburst;
      {name}_w_id <= nl_t_{name}_awid;
      {name}_b_resp_q <= 2'b00;
    end

    // W accept
    if ({name}_aw_held && !{name}_w_done && nl_t_{name}_wvalid && nl_t_{name}_wready) begin
      {wid_chk}
      w_addr = {name}_w_addr;
      w_off = w_addr - {aw}'d{local_base};
      w_s0 = ({name}_w_start - {aw}'d{local_base}) / {stripe_bytes};
      if (w_addr < {aw}'d{local_base} || w_addr >= {aw}'d{local_base + slice_bytes}) begin
        $display("CHECK_FAIL: {name} W beat addr 0x%h out of slice", w_addr);
        $finish(1);
      end
      if ((w_off / {stripe_bytes}) != w_s0) begin
        $display("CHECK_FAIL: {name} W packet crossed stripe edge: start=0x%h beat=0x%h",
                 {name}_w_start, w_addr);
        $finish(1);
      end
      if ({werr_cond}) begin
        {name}_b_resp_q <= 2'b10;
      end else begin
        for (bi = 0; bi < {sb}; bi = bi + 1) begin
          if (nl_t_{name}_wstrb[bi]) begin
            lane = (w_off & ~({aw}'d{sb - 1})) + bi;
            if (lane >= {slice_bytes} || (lane / {stripe_bytes}) != w_s0) begin
              $display("CHECK_FAIL: {name} W strobe lane 0x%h crossed stripe", lane);
              $finish(1);
            end
            {name}_mem[lane] = nl_t_{name}_wdata[bi * 8 +: 8];
            {name}_mem_written[lane] = 1'b1;
          end
        end
      end
      if ({name}_w_cnt == {name}_w_len) begin
        if (!nl_t_{name}_wlast) begin
          $display("CHECK_FAIL: {name} missing WLAST");
          $finish(1);
        end
        {name}_w_done <= 1;
        {name}_b_pend <= 1;
        {name}_b_id_q <= {name}_w_id;
        {name}_b_timer <= {delay};
      end else begin
        if (nl_t_{name}_wlast) begin
          $display("CHECK_FAIL: {name} early WLAST");
          $finish(1);
        end
        {name}_w_cnt <= {name}_w_cnt + 1;
        {name}_w_addr <= {name}_next_addr(w_addr, {name}_w_start, {name}_w_size, {name}_w_len, {name}_w_burst);
      end
    end

    // B response
    if (nl_t_{name}_bvalid && nl_t_{name}_bready) begin
      nl_t_{name}_bvalid <= 0;
      {name}_aw_held <= 0;
      {name}_w_done <= 0;
    end else if ({name}_b_pend && !nl_t_{name}_bvalid) begin
      if ({name}_b_timer > 0) begin
        {name}_b_timer <= {name}_b_timer - 1;
      end else begin
        nl_t_{name}_bvalid <= 1;
        nl_t_{name}_bid <= {name}_b_id_q;
        nl_t_{name}_bresp <= {name}_b_resp_q;
        {name}_b_pend <= 0;
      end
    end

    // AR accept
    if (nl_t_{name}_arvalid && nl_t_{name}_arready) begin
      {name}_ar_count = {name}_ar_count + 1;
      if (nl_t_{name}_araddr < {aw}'d{local_base} || nl_t_{name}_araddr >= {aw}'d{local_base + slice_bytes}) begin
        $display("CHECK_FAIL: {name} AR local addr 0x%h out of slice [0x%h, 0x%h)",
                 nl_t_{name}_araddr, {aw}'d{local_base}, {aw}'d{local_base + slice_bytes});
        $finish(1);
      end
      {name}_r_active <= 1;
      {name}_r_addr <= nl_t_{name}_araddr;
      {name}_r_start <= nl_t_{name}_araddr;
      {name}_r_len <= nl_t_{name}_arlen;
      {name}_r_cnt <= 0;
      {name}_r_size <= nl_t_{name}_arsize;
      {name}_r_burst <= nl_t_{name}_arburst;
      {name}_r_id <= nl_t_{name}_arid;
      {name}_r_timer <= {delay};
    end

    // R response
    if (nl_t_{name}_rvalid && nl_t_{name}_rready) begin
      nl_t_{name}_rvalid <= 0;
      if (nl_t_{name}_rlast) begin
        {name}_r_active <= 0;
      end else begin
        {name}_r_cnt <= {name}_r_cnt + 1;
        {name}_r_addr <= {name}_next_addr({name}_r_addr, {name}_r_start, {name}_r_size, {name}_r_len, {name}_r_burst);
      end
    end else if ({name}_r_active && !nl_t_{name}_rvalid) begin
      if ({name}_r_timer > 0) begin
        {name}_r_timer <= {name}_r_timer - 1;
      end else begin
        r_addr = {name}_r_addr;
        r_off = r_addr - {aw}'d{local_base};
        r_s0 = ({name}_r_start - {aw}'d{local_base}) / {stripe_bytes};
        if (r_addr < {aw}'d{local_base} || r_addr >= {aw}'d{local_base + slice_bytes}) begin
          $display("CHECK_FAIL: {name} R beat addr 0x%h out of slice", r_addr);
          $finish(1);
        end
        if ((r_off / {stripe_bytes}) != r_s0) begin
          $display("CHECK_FAIL: {name} R packet crossed stripe edge: start=0x%h beat=0x%h",
                   {name}_r_start, r_addr);
          $finish(1);
        end
        rword = {dw}'d0;
        rresp_v = ({err_cond}) ? 2'b10 : 2'b00;
        for (bi = 0; bi < {sb}; bi = bi + 1) begin
          lane = (r_off & ~({aw}'d{sb - 1})) + bi;
          if (lane < {slice_bytes})
            rword[bi * 8 +: 8] = {name}_mem[lane];
        end
        nl_t_{name}_rvalid <= 1;
        nl_t_{name}_rid <= {name}_r_id;
        nl_t_{name}_rdata <= rword;
        nl_t_{name}_rresp <= rresp_v;
        nl_t_{name}_rlast <= ({name}_r_cnt == {name}_r_len);
      end
    end

    // Ready generation with LFSR backpressure (account for same-cycle handshakes)
    nl_t_{name}_awready <= !(({name}_aw_held && !b_fire) || aw_fire) && !(nl_t_{name}_bvalid && !b_fire) && ({name}_lfsr[1:0] != 2'b00);
    nl_t_{name}_wready  <= (({name}_aw_held && !b_fire) || aw_fire) && !({name}_w_done && !b_fire) && !w_last_fire && ({name}_lfsr[3:2] != 2'b00);
    nl_t_{name}_arready <= !(({name}_r_active && !r_last_fire) || ar_fire) && !(nl_t_{name}_rvalid && !r_last_fire) && ({name}_lfsr[5:4] != 2'b00);
  end
end
"""


def axi_lite_target_bfm(name: str, member: int, clk: str, rst: str,
                        dw: int, aw: int, local_base: int, slice_bytes: int,
                        delay: int, seed: str) -> str:
    sb = dw // 8
    return f"""
reg [7:0] {name}_mem [0:{slice_bytes - 1}];
reg {name}_mem_written [0:{slice_bytes - 1}];
reg [15:0] {name}_lfsr;
reg {name}_aw_got, {name}_w_got, {name}_b_pend, {name}_r_pend;
reg [{aw - 1}:0] {name}_w_addr, {name}_r_addr;
reg [{dw - 1}:0] {name}_w_data;
reg [{sb - 1}:0] {name}_w_strb;
integer {name}_b_timer, {name}_r_timer, {name}_i;

initial begin
  for ({name}_i = 0; {name}_i < {slice_bytes}; {name}_i = {name}_i + 1) begin
    {name}_mem[{name}_i] = 8'h00;
    {name}_mem_written[{name}_i] = 1'b0;
  end
  {name}_lfsr = 16'h{seed};
  {name}_aw_got = 0; {name}_w_got = 0; {name}_b_pend = 0; {name}_r_pend = 0;
  {name}_b_timer = 0; {name}_r_timer = 0;
  nl_t_{name}_awready = 0; nl_t_{name}_wready = 0;
  nl_t_{name}_bvalid = 0; nl_t_{name}_bresp = 0;
  nl_t_{name}_arready = 0; nl_t_{name}_rvalid = 0; nl_t_{name}_rdata = 0; nl_t_{name}_rresp = 0;
end

always @(posedge {clk}) begin : blk_{name}
  integer bi, lane;
  reg [{aw - 1}:0] off;
  reg [{dw - 1}:0] rword;
  reg aw_fire, w_fire, b_fire, ar_fire, r_fire;
  if (!{rst}) begin
    {name}_aw_got <= 0; {name}_w_got <= 0; {name}_b_pend <= 0; {name}_r_pend <= 0;
    nl_t_{name}_awready <= 0; nl_t_{name}_wready <= 0; nl_t_{name}_bvalid <= 0;
    nl_t_{name}_arready <= 0; nl_t_{name}_rvalid <= 0;
  end else begin
    {name}_lfsr <= {{{name}_lfsr[14:0], {name}_lfsr[15] ^ {name}_lfsr[13] ^ {name}_lfsr[12] ^ {name}_lfsr[10]}};
    aw_fire = nl_t_{name}_awvalid && nl_t_{name}_awready;
    w_fire = nl_t_{name}_wvalid && nl_t_{name}_wready;
    b_fire = nl_t_{name}_bvalid && nl_t_{name}_bready;
    ar_fire = nl_t_{name}_arvalid && nl_t_{name}_arready;
    r_fire = nl_t_{name}_rvalid && nl_t_{name}_rready;
    if (nl_t_{name}_awvalid && nl_t_{name}_awready) begin
      if (nl_t_{name}_awaddr < {aw}'d{local_base} || nl_t_{name}_awaddr >= {aw}'d{local_base + slice_bytes}) begin
        $display("CHECK_FAIL: {name} Lite AW addr 0x%h out of slice", nl_t_{name}_awaddr);
        $finish(1);
      end
      {name}_aw_got <= 1;
      {name}_w_addr <= nl_t_{name}_awaddr;
    end
    if (nl_t_{name}_wvalid && nl_t_{name}_wready) begin
      {name}_w_got <= 1;
      {name}_w_data <= nl_t_{name}_wdata;
      {name}_w_strb <= nl_t_{name}_wstrb;
    end
    if ({name}_aw_got && {name}_w_got && !{name}_b_pend && !nl_t_{name}_bvalid) begin
      off = {name}_w_addr - {aw}'d{local_base};
      for (bi = 0; bi < {sb}; bi = bi + 1) begin
        if ({name}_w_strb[bi]) begin
          lane = (off & ~({sb - 1})) + bi;
          {name}_mem[lane] = {name}_w_data[bi * 8 +: 8];
          {name}_mem_written[lane] = 1'b1;
        end
      end
      {name}_b_pend <= 1;
      {name}_b_timer <= {delay};
    end
    if (nl_t_{name}_bvalid && nl_t_{name}_bready) begin
      nl_t_{name}_bvalid <= 0;
      {name}_aw_got <= 0;
      {name}_w_got <= 0;
    end else if ({name}_b_pend && !nl_t_{name}_bvalid) begin
      if ({name}_b_timer > 0) {name}_b_timer <= {name}_b_timer - 1;
      else begin
        nl_t_{name}_bvalid <= 1;
        nl_t_{name}_bresp <= 2'b00;
        {name}_b_pend <= 0;
      end
    end

    if (nl_t_{name}_arvalid && nl_t_{name}_arready) begin
      if (nl_t_{name}_araddr < {aw}'d{local_base} || nl_t_{name}_araddr >= {aw}'d{local_base + slice_bytes}) begin
        $display("CHECK_FAIL: {name} Lite AR addr 0x%h out of slice", nl_t_{name}_araddr);
        $finish(1);
      end
      {name}_r_pend <= 1;
      {name}_r_addr <= nl_t_{name}_araddr;
      {name}_r_timer <= {delay};
    end
    if (nl_t_{name}_rvalid && nl_t_{name}_rready) begin
      nl_t_{name}_rvalid <= 0;
    end else if ({name}_r_pend && !nl_t_{name}_rvalid) begin
      if ({name}_r_timer > 0) {name}_r_timer <= {name}_r_timer - 1;
      else begin
        off = {name}_r_addr - {aw}'d{local_base};
        rword = {dw}'d0;
        for (bi = 0; bi < {sb}; bi = bi + 1) begin
          lane = (off & ~({sb - 1})) + bi;
          rword[bi * 8 +: 8] = {name}_mem[lane];
        end
        nl_t_{name}_rvalid <= 1;
        nl_t_{name}_rdata <= rword;
        nl_t_{name}_rresp <= 2'b00;
        {name}_r_pend <= 0;
      end
    end

    nl_t_{name}_awready <= !(({name}_aw_got && !b_fire) || aw_fire) && !(nl_t_{name}_bvalid && !b_fire) && ({name}_lfsr[1:0] != 2'b00);
    nl_t_{name}_wready  <= !(({name}_w_got && !b_fire) || w_fire) && !(nl_t_{name}_bvalid && !b_fire) && ({name}_lfsr[3:2] != 2'b00);
    nl_t_{name}_arready <= !(({name}_r_pend && !r_fire) || ar_fire) && !(nl_t_{name}_rvalid && !r_fire) && ({name}_lfsr[5:4] != 2'b00);
  end
end
"""


def port_decls_and_conns(rtl_path: Path, module_name: str):
    """Parse module port list from generated Verilog to produce clean reg/wire declarations."""
    text = rtl_path.read_text(encoding="utf-8")
    m = re.search(rf"module\s+{re.escape(module_name)}\s*\((.*?)\);", text, re.S)
    if not m:
        raise AssertionError(f"module {module_name} not found in {rtl_path}")
    decls, conns = [], []
    for raw in m.group(1).split(","):
        line = raw.strip()
        if not line:
            continue
        pm = re.match(r"^(input|output)\s+wire\s+(?:\[(\d+):0\]\s+)?(\w+)$", line)
        if not pm:
            raise AssertionError(f"cannot parse port: {line}")
        direction, msb, name = pm.groups()
        vec = f"[{msb}:0] " if msb is not None else ""
        kind = "reg" if direction == "input" else "wire"
        decls.append(f"{kind} {vec}{name};")
        conns.append(f".{name}({name})")
    return "\n".join(decls), ",\n    ".join(conns)


def axi_initiator_helpers(name: str, clk: str, dw: int, iw: int, lw: int,
                          base: int, mem_size: int, seed: str, axi3: bool = False,
                          aw: int = 32) -> str:
    sb = dw // 8
    max_beats = 16 if axi3 else 128
    wid_drive = f"nl_i_{name}_wid = id;" if axi3 else ""
    lock_bits = "2" if axi3 else "1"
    return f"""
// --- Initiator helpers for {name} (dw={dw}, aw={aw}) ---
reg [{dw - 1}:0] {name}_wbuf [0:{max_beats - 1}];
reg [{sb - 1}:0] {name}_sbuf [0:{max_beats - 1}];
reg [{dw - 1}:0] {name}_rbuf [0:{max_beats - 1}];
reg [1:0] {name}_rresp [0:{max_beats - 1}];
reg [1:0] {name}_bresp;
reg [15:0] {name}_lfsr;
integer {name}_bp;

initial begin
  {name}_lfsr = 16'h{seed};
  {name}_bp = 1;
  nl_i_{name}_awvalid = 0; nl_i_{name}_awaddr = 0; nl_i_{name}_awlen = 0;
  nl_i_{name}_awsize = 0; nl_i_{name}_awburst = 0; nl_i_{name}_awlock = 0;
  nl_i_{name}_awcache = 0; nl_i_{name}_awprot = 0; nl_i_{name}_awid = 0;
  nl_i_{name}_wvalid = 0; nl_i_{name}_wdata = 0; nl_i_{name}_wstrb = 0; nl_i_{name}_wlast = 0;
  {"nl_i_" + name + "_wid = 0;" if axi3 else ""}
  nl_i_{name}_bready = 0;
  nl_i_{name}_arvalid = 0; nl_i_{name}_araddr = 0; nl_i_{name}_arlen = 0;
  nl_i_{name}_arsize = 0; nl_i_{name}_arburst = 0; nl_i_{name}_arlock = 0;
  nl_i_{name}_arcache = 0; nl_i_{name}_arprot = 0; nl_i_{name}_arid = 0;
  nl_i_{name}_rready = 0;
end

always @(negedge {clk}) begin
  {name}_lfsr <= {{{name}_lfsr[14:0], {name}_lfsr[15] ^ {name}_lfsr[13] ^ {name}_lfsr[12] ^ {name}_lfsr[10]}};
  nl_i_{name}_bready <= ({name}_bp == 0) || ({name}_lfsr[1:0] != 2'b00);
  nl_i_{name}_rready <= ({name}_bp == 0) || ({name}_lfsr[3:2] != 2'b00);
end

function [{aw - 1}:0] {name}_beat_addr;
  input [{aw - 1}:0] start_a;
  input integer beat;
  input [2:0] sz;
  input [{lw - 1}:0] ln;
  input [1:0] bt;
  reg [{aw - 1}:0] stride, aligned, wrap_sz, wrap_base, off;
  begin
    stride = ({aw}'d1 << sz);
    aligned = (start_a / stride) * stride;
    if (bt == 2'd0) {name}_beat_addr = start_a;
    else if (bt == 2'd2) begin
      wrap_sz = stride * (ln + 1);
      wrap_base = (start_a / wrap_sz) * wrap_sz;
      off = (aligned - wrap_base + beat * stride) % wrap_sz;
      {name}_beat_addr = wrap_base + off;
    end else begin
      {name}_beat_addr = (beat == 0) ? start_a : (aligned + beat * stride);
    end
  end
endfunction

task automatic write_{name};
  input [{aw - 1}:0] addr;
  input [{lw - 1}:0] len;
  input [2:0] size;
  input [1:0] burst;
  input [{lock_bits} - 1:0] lock;
  input [{iw - 1}:0] id;
  input [1:0] exp_resp;
  input integer update_ref;
  integer k, bi;
  reg [{aw - 1}:0] baddr, lane, gidx;
  begin
    @(negedge {clk});
    nl_i_{name}_awaddr = addr; nl_i_{name}_awlen = len; nl_i_{name}_awsize = size;
    nl_i_{name}_awburst = burst; nl_i_{name}_awlock = lock; nl_i_{name}_awid = id;
    nl_i_{name}_awcache = 4'b0011; nl_i_{name}_awprot = 3'b000;
    nl_i_{name}_awvalid = 1;
    @(posedge {clk});
    while (!nl_i_{name}_awready) @(posedge {clk});
    for (k = 0; k <= len; k = k + 1) begin
      @(negedge {clk});
      nl_i_{name}_awvalid = 0;
      nl_i_{name}_wvalid = 1;
      nl_i_{name}_wdata = {name}_wbuf[k];
      nl_i_{name}_wstrb = {name}_sbuf[k];
      nl_i_{name}_wlast = (k == len);
      {wid_drive}
      @(posedge {clk});
      while (!nl_i_{name}_wready) @(posedge {clk});
    end
    @(negedge {clk});
    nl_i_{name}_wvalid = 0; nl_i_{name}_wlast = 0;
    @(posedge {clk});
    while (!(nl_i_{name}_bvalid && nl_i_{name}_bready)) @(posedge {clk});
    {name}_bresp = nl_i_{name}_bresp;
    if (nl_i_{name}_bid !== id) begin
      $display("CHECK_FAIL: {name} BID got %0d want %0d", nl_i_{name}_bid, id);
      $finish(1);
    end
    if ({name}_bresp !== exp_resp) begin
      $display("CHECK_FAIL: {name} BRESP at 0x%h got %0d want %0d", addr, {name}_bresp, exp_resp);
      $finish(1);
    end
    if (update_ref) begin
      for (k = 0; k <= len; k = k + 1) begin
        baddr = {name}_beat_addr(addr, k, size, len, burst);
        for (bi = 0; bi < {sb}; bi = bi + 1) begin
          if ({name}_sbuf[k][bi]) begin
            lane = (baddr & ~({aw}'d{sb - 1})) + bi;
            if (lane >= {aw}'h{base:x}) begin
              gidx = lane - {aw}'h{base:x};
              if (gidx < {aw}'d{mem_size}) begin
                ref_mem[gidx] = {name}_wbuf[k][bi * 8 +: 8];
                ref_written[gidx] = 1'b1;
              end
            end
          end
        end
      end
    end
  end
endtask

task automatic read_check_{name};
  input [{aw - 1}:0] addr;
  input [{lw - 1}:0] len;
  input [2:0] size;
  input [1:0] burst;
  input [{lock_bits} - 1:0] lock;
  input [{iw - 1}:0] id;
  input [1:0] exp_resp;
  input integer check_data;
  integer k, bi, lo_lane, hi_lane, stride;
  reg [{aw - 1}:0] baddr, lane, gidx;
  begin
    @(negedge {clk});
    nl_i_{name}_araddr = addr; nl_i_{name}_arlen = len; nl_i_{name}_arsize = size;
    nl_i_{name}_arburst = burst; nl_i_{name}_arlock = lock; nl_i_{name}_arid = id;
    nl_i_{name}_arcache = 4'b0011; nl_i_{name}_arprot = 3'b000;
    nl_i_{name}_arvalid = 1;
    @(posedge {clk});
    while (!nl_i_{name}_arready) @(posedge {clk});
    @(negedge {clk});
    nl_i_{name}_arvalid = 0;
    k = 0;
    while (k <= len) begin
      @(posedge {clk});
      if (nl_i_{name}_rvalid && nl_i_{name}_rready) begin
        {name}_rbuf[k] = nl_i_{name}_rdata;
        {name}_rresp[k] = nl_i_{name}_rresp;
        if (nl_i_{name}_rid !== id) begin
          $display("CHECK_FAIL: {name} RID got %0d want %0d", nl_i_{name}_rid, id);
          $finish(1);
        end
        if (nl_i_{name}_rlast !== (k == len)) begin
          $display("CHECK_FAIL: {name} RLAST at beat %0d/%0d", k, len);
          $finish(1);
        end
        if (exp_resp != 2'b11 && {name}_rresp[k] !== exp_resp) begin
          $display("CHECK_FAIL: {name} RRESP at 0x%h beat %0d got %0d want %0d",
                   addr, k, {name}_rresp[k], exp_resp);
          $finish(1);
        end
        if (check_data && ({name}_rresp[k] == 2'b00 || {name}_rresp[k] == 2'b01)) begin
          baddr = {name}_beat_addr(addr, k, size, len, burst);
          stride = (1 << size);
          lo_lane = baddr & ({sb - 1});
          hi_lane = ((baddr / stride) * stride + stride - 1) & ({sb - 1});
          for (bi = lo_lane; bi <= hi_lane; bi = bi + 1) begin
            lane = (baddr & ~({aw}'d{sb - 1})) + bi;
            if (lane >= {aw}'h{base:x}) begin
              gidx = lane - {aw}'h{base:x};
              if (gidx < {aw}'d{mem_size} && ref_written[gidx]) begin
                if ({name}_rbuf[k][bi * 8 +: 8] !== ref_mem[gidx]) begin
                  $display("CHECK_FAIL: {name} RDATA mismatch at global 0x%h (beat %0d lane %0d): got 0x%02x want 0x%02x",
                           lane, k, bi, {name}_rbuf[k][bi * 8 +: 8], ref_mem[gidx]);
                  $finish(1);
                end
              end
            end
          end
        end
        k = k + 1;
      end
    end
  end
endtask
"""


def run_partial_pages(cli, case_dir, sim_args):
    from stripe_header import make_yaml

    for members, grain, base, size, slots in ((2, 64, 0x80001000, 0x1100, 4),
                                               (4, 256, 0x80000000, 0x1400, 1)):
        work = case_dir / str(members)
        work.mkdir()
        name = f"stripe_pages_{members}"
        yaml = make_yaml(name, 32, base, size, grain, members)
        local_bits = 32 if members == 2 else 30
        id_bits = 6 if members == 2 else 8
        yaml = yaml.replace("max_outstanding: 4", f"max_outstanding: {slots}")
        locals_ = [0x1000, 0x2000] if members == 2 else [i * 0x1000 for i in range(4)]
        if members == 2:
            yaml = yaml.replace("address_width: 31", "address_width: 32").replace(
                "id_width: 8", "id_width: 6").replace("local_address: '0x1000'",
                "local_address: '0x2000'").replace("local_address: '0x0'", "local_address: '0x1000'")
        path = work / "stripe.yaml"
        path.write_text(yaml)
        run_cli(cli, path, work / "out")
        top = "nocloom_" + name
        rtl = work / "out" / (top + ".v")
        (work / "network.v").write_text(sim_engine.generated_rtl(rtl))
        decl, connect = port_decls_and_conns(rtl, top)
        bfms = "\n".join(axi4_target_bfm(f"m{i}", i, "aclk", "aresetn", 64, local_bits,
                                         id_bits, 8, locals_[i], size // members, grain, 2,
                                         ("ACE1", "BEE2", "CAFE", "D00D")[i])
                         for i in range(members))
        helpers = axi_initiator_helpers("cpu", "aclk", 64, 4, 8, base, size, "1234")
        steps = []
        for tag, offset in enumerate((0, grain, 0x1000, size - 1), start=1):
            member = offset // grain % members
            local = offset // (grain * members) * grain + offset % grain
            steps.extend([f"m{member}_mem[{local}] = 8'd{tag};",
                          f"ref_mem[{offset}] = 8'd{tag}; ref_written[{offset}] = 1;",
                          f"read_check_cpu(32'h{base + offset:x}, 0, 0, 1, 0, 0, 0, 1);"])
        count = " + ".join(f"m{i}_ar_count" for i in range(members))
        body = "\n".join(steps)
        (work / "tb.sv").write_text(f"""
`timescale 1ns/1ps
module tb;
{decl}
{top} dut({connect});
initial aclk = 0;
always #5 aclk = ~aclk;
reg [7:0] ref_mem[0:{size - 1}];
reg ref_written[0:{size - 1}];
{bfms}
{helpers}
initial begin
  aresetn = 0;
  repeat (10) @(negedge aclk);
  aresetn = 1;
  repeat (10) @(negedge aclk);
  {body}
  read_check_cpu(32'h{base + size:x}, 0, 0, 1, 0, 0, 3, 0);
  if (cpu_rresp[0] !== 3 || ({count}) != 4) $fatal(1, "decode miss");
  $display("CHECK_PASS");
  $finish;
end
initial begin #100000; $fatal(1, "read timeout"); end
endmodule
""")
        run_sim(work, sim_args)


def run_case_axi4(cli: str, cc: str, case_dir: Path, sim_args) -> None:
    """Config A: 2 AXI4 initiators (128-bit, 32-bit), 4 x 64-bit AXI4 members, G = 64,
    non-zero local bases, ddr3 behind async crossing, exclusive: network, asymmetric latencies,
    SLVERR on 2nd member, unaligned INCR, WRAP 4/16, narrow beats, concurrent IDs + same-ID.
    """
    out_dir = case_dir / "out"
    base = 0x80000000
    size = 0x4000       # 16 KiB = 256 stripes (64 rounds x 4 members)
    slice_bytes = 0x1000
    g = 64
    local_bases = [0x0, 0x1000, 0x2000, 0x3000]
    err_off = 0x0180    # in ddr1: round 6 -> global 0x80000000 + 6*256 + 64 = 0x80000640

    yaml_text = f"""schema_version: 10
name: stripe_axi4
address_width: 32
clock_domains:
  - name: main
    clock_port: aclk
    reset_port: aresetn
    gated: false
  - name: slow
    clock_port: clk_slow
    reset_port: rst_slow_n
    gated: false
reset_ports:
  - name: aresetn
  - name: rst_slow_n
initiators:
  - name: cpu0
    clock_domain: main
    protocol: axi4
    data_width: 128
    address_width: 32
    id_width: 4
    len_width: 8
    max_outstanding: 4
  - name: cpu1
    clock_domain: main
    protocol: axi4
    data_width: 32
    address_width: 32
    id_width: 4
    len_width: 8
    max_outstanding: 4
targets:
  - name: ddr0
    clock_domain: main
    protocol: axi4
    data_width: 64
    address_width: 16
    id_width: 8
    len_width: 8
    exclusive: network
    attributes: amba
  - name: ddr1
    clock_domain: main
    protocol: axi4
    data_width: 64
    address_width: 16
    id_width: 8
    len_width: 8
    exclusive: network
    attributes: amba
  - name: ddr2
    clock_domain: main
    protocol: axi4
    data_width: 64
    address_width: 16
    id_width: 8
    len_width: 8
    exclusive: network
    attributes: amba
  - name: ddr3
    clock_domain: slow
    protocol: axi4
    data_width: 64
    address_width: 16
    id_width: 8
    len_width: 8
    exclusive: network
    attributes: amba
topology:
  request:
    nodes:
      - name: sw0
        clock_domain: main
    links: []
    entries:
      - {{endpoint: cpu0, node: sw0}}
      - {{endpoint: cpu1, node: sw0}}
    exits:
      - {{endpoint: ddr0, node: sw0}}
      - {{endpoint: ddr1, node: sw0}}
      - {{endpoint: ddr2, node: sw0}}
      - {{endpoint: ddr3, node: sw0}}
  response:
    nodes:
      - name: sw0
        clock_domain: main
    links: []
    entries:
      - {{endpoint: ddr0, node: sw0}}
      - {{endpoint: ddr1, node: sw0}}
      - {{endpoint: ddr2, node: sw0}}
      - {{endpoint: ddr3, node: sw0}}
    exits:
      - {{endpoint: cpu0, node: sw0}}
      - {{endpoint: cpu1, node: sw0}}
address_stripes:
  - name: dram
    base: '0x{base:x}'
    size: '0x{size:x}'
    stripe_bytes: {g}
    line_bytes: 64
    members:
      - target: ddr0
        local_address: '0x{local_bases[0]:x}'
      - target: ddr1
        local_address: '0x{local_bases[1]:x}'
      - target: ddr2
        local_address: '0x{local_bases[2]:x}'
      - target: ddr3
        local_address: '0x{local_bases[3]:x}'
connectivity: all
output: {{backend: verilog, language: verilog_2001}}
"""
    yaml_path = case_dir / "stripe_axi4.yaml"
    yaml_path.write_text(yaml_text, encoding="utf-8")
    run_cli(cli, yaml_path, out_dir)

    rtl_file = case_dir / "network.v"
    rtl_file.write_text(sim_engine.generated_rtl(out_dir / "nocloom_stripe_axi4.v"), encoding="utf-8")
    decls, conns = port_decls_and_conns(out_dir / "nocloom_stripe_axi4.v", "nocloom_stripe_axi4")

    bfms = "\n".join([
        axi4_target_bfm("ddr0", 0, "aclk", "aresetn", 64, 16, 8, 8, local_bases[0], slice_bytes, g, 12, "ACE1"),
        axi4_target_bfm("ddr1", 1, "aclk", "aresetn", 64, 16, 8, 8, local_bases[1], slice_bytes, g, 1,  "BEE2", err_off=err_off),
        axi4_target_bfm("ddr2", 2, "aclk", "aresetn", 64, 16, 8, 8, local_bases[2], slice_bytes, g, 4,  "CAFE"),
        axi4_target_bfm("ddr3", 3, "clk_slow", "rst_slow_n", 64, 16, 8, 8, local_bases[3], slice_bytes, g, 2, "D00D"),
    ])

    member_dump = case_dir / "member_mem.txt"
    expected_dump = case_dir / "expected_global.txt"

    tb = f"""`timescale 1ns/1ps
module tb;
{decls}
nocloom_stripe_axi4 dut (
    {conns}
);

initial aclk = 0;
always #5 aclk = ~aclk;
initial clk_slow = 0;
always #7 clk_slow = ~clk_slow;

reg [7:0] ref_mem [0:{size - 1}];
reg ref_written [0:{size - 1}];
integer ri;
initial begin
  for (ri = 0; ri < {size}; ri = ri + 1) begin
    ref_mem[ri] = 8'h00;
    ref_written[ri] = 1'b0;
  end
end

{bfms}
{axi_initiator_helpers("cpu0", "aclk", 128, 4, 8, base, size, "1234")}
{axi_initiator_helpers("cpu1", "aclk", 32,  4, 8, base, size, "5678")}

// Watchdog timeout
initial begin
  #4000000;
  $display("CHECK_FAIL: simulation timeout");
  $finish(1);
end

// Helper to fill cpu0 write buffers with deterministic pattern
task automatic fill_cpu0;
  input integer beats;
  input [7:0] seed_b;
  input [15:0] strb_mask;
  integer k, b;
  begin
    for (k = 0; k < beats; k = k + 1) begin
      for (b = 0; b < 16; b = b + 1)
        cpu0_wbuf[k][b * 8 +: 8] = (seed_b + k * 17 + b * 3) & 8'hff;
      cpu0_sbuf[k] = strb_mask;
    end
  end
endtask

task automatic fill_cpu1;
  input integer beats;
  input [7:0] seed_b;
  input [3:0] strb_mask;
  integer k, b;
  begin
    for (k = 0; k < beats; k = k + 1) begin
      for (b = 0; b < 4; b = b + 1)
        cpu1_wbuf[k][b * 8 +: 8] = (seed_b + k * 13 + b * 5) & 8'hff;
      cpu1_sbuf[k] = strb_mask;
    end
  end
endtask

integer fd_m, fd_e, i, snap_aw0, snap_aw1, snap_aw2, snap_aw3, snap_ar0, snap_ar1, snap_ar2, snap_ar3;
integer saw_err, saw_ok, b_done_cnt, r_done_cnt, m_id, bi_chk, gidx_chk;
integer rid_beat [0:3];
reg [3:0] conc_id;

initial begin
  aresetn = 0;
  rst_slow_n = 0;
  repeat (10) @(posedge aclk);
  aresetn = 1;
  rst_slow_n = 1;
  repeat (10) @(posedge aclk);

  // 1. Multi-stripe INCR across all 4 members (including async ddr3) and into round 1:
  //    ddr0 is slow (12 cycles) and ddr1 is fast (1 cycle) -> catches serialize=off!
  fill_cpu0(20, 8'h11, 16'hffff);
  write_cpu0(32'h80000000, 8'd19, 3'd4, 2'd1, 1'b0, 4'd0, 2'b00, 1);
  read_check_cpu0(32'h80000000, 8'd19, 3'd4, 2'd1, 1'b0, 4'd0, 2'b00, 1);

  // 2. Unaligned INCR starting 1 byte, 3 bytes, and 4 bytes before stripe edges (G = 64)
  fill_cpu0(8, 8'h22, 16'hffff);
  cpu0_sbuf[0] = 16'h8000; // byte 15 at 0x8000013f (1 byte before stripe edge 0x80000140)
  write_cpu0(32'h8000013f, 8'd7, 3'd4, 2'd1, 1'b0, 4'd1, 2'b00, 1);
  read_check_cpu0(32'h8000013f, 8'd7, 3'd4, 2'd1, 1'b0, 4'd1, 2'b00, 1);

  fill_cpu1(20, 8'h33, 4'hf);
  cpu1_sbuf[0] = 4'b1110; // unaligned 0x8000023d (3 bytes before 0x80000240)
  write_cpu1(32'h8000023d, 8'd19, 3'd2, 2'd1, 1'b0, 4'd2, 2'b00, 1);
  read_check_cpu1(32'h8000023d, 8'd19, 3'd2, 2'd1, 1'b0, 4'd2, 2'b00, 1);

  // 3. Narrow beats (32-bit and 8-bit) and partial byte strobes from 128-bit cpu0 across edges
  for (i = 0; i < 20; i = i + 1) begin
    cpu0_wbuf[i] = {{4{{8'h40 + i[7:0], 8'h50 + i[7:0], 8'h60 + i[7:0], 8'h70 + i[7:0]}}}};
    cpu0_sbuf[i] = (16'h000f << (((32'h80000338 + i * 4) & 32'h0f)));
  end
  cpu0_sbuf[1] = cpu0_sbuf[1] & 16'haaaa; // sparse partial strobes
  write_cpu0(32'h80000338, 8'd19, 3'd2, 2'd1, 1'b0, 4'd3, 2'b00, 1);
  read_check_cpu0(32'h80000338, 8'd19, 3'd2, 2'd1, 1'b0, 4'd3, 2'b00, 1);
  // Read back whole 128-bit words covering the narrow writes
  read_check_cpu0(32'h80000330, 8'd5, 3'd4, 2'd1, 1'b0, 4'd3, 2'b00, 1);

  // 4. WRAP bursts:
  //    4a) 4-beat x 16B = 64B WRAP strictly INSIDE one stripe (starts at +32, wraps [0x400, 0x440))
  fill_cpu0(4, 8'h55, 16'hffff);
  write_cpu0(32'h80000420, 8'd3, 3'd4, 2'd2, 1'b0, 4'd4, 2'b00, 1);
  read_check_cpu0(32'h80000420, 8'd3, 3'd4, 2'd2, 1'b0, 4'd4, 2'b00, 1);
  //    4b) 16-beat x 16B = 256B WRAP CROSSING all 4 members (starts in ddr2 at 0x80000590)
  fill_cpu0(16, 8'h66, 16'hffff);
  write_cpu0(32'h80000590, 8'd15, 3'd4, 2'd2, 1'b0, 4'd5, 2'b00, 1);
  read_check_cpu0(32'h80000590, 8'd15, 3'd4, 2'd2, 1'b0, 4'd5, 2'b00, 1);
  //    4c) 4-beat x 4B = 16B WRAP from 32-bit cpu1 inside ddr3 (async!)
  fill_cpu1(4, 8'h77, 4'hf);
  write_cpu1(32'h800004c8, 8'd3, 3'd2, 2'd2, 1'b0, 4'd6, 2'b00, 1);
  read_check_cpu1(32'h800004c8, 8'd3, 3'd2, 2'd2, 1'b0, 4'd6, 2'b00, 1);

  // 5. SLVERR from 2nd member (ddr1 at global 0x80000640) inside a multi-stripe burst
  //    Burst covers 0x80000620..0x8000069f (ddr0 -> ddr1 [error at 0x80000640] -> ddr2)
  fill_cpu0(8, 8'h88, 16'hffff);
  // Write burst returns ONE B with merged SLVERR (2'b10)
  write_cpu0(32'h80000620, 8'd7, 3'd4, 2'd1, 1'b0, 4'd7, 2'b10, 0);
  // Read burst returns all 8 beats with original RLAST, OKAY on healthy beats and SLVERR on ddr1 error beat
  read_check_cpu0(32'h80000620, 8'd7, 3'd4, 2'd1, 1'b0, 4'd7, 2'b11, 0);
  saw_err = 0; saw_ok = 0;
  for (i = 0; i < 8; i = i + 1) begin
    if (cpu0_rresp[i] == 2'b10) saw_err = saw_err + 1;
    else if (cpu0_rresp[i] == 2'b00) saw_ok = saw_ok + 1;
    else begin
      $display("CHECK_FAIL: unexpected RRESP %0d on SLVERR burst beat %0d", cpu0_rresp[i], i);
      $finish(1);
    end
  end
  if (saw_err == 0 || saw_ok == 0) begin
    $display("CHECK_FAIL: expected mixed OKAY and SLVERR beats, got ok=%0d err=%0d", saw_ok, saw_err);
    $finish(1);
  end
  // Rewrite clean healthy round 6 (avoiding error offset 0x80000640) so member dump matches ref
  // (Clear any partial writes from the error burst in ddr0/ddr1/ddr2 round 6 by syncing ref on clean addresses only)
  // Actually, write 0x80000620..0x8000063f and 0x80000650..0x8000069f cleanly and update ref:
  fill_cpu0(2, 8'h8a, 16'hffff);
  write_cpu0(32'h80000620, 8'd1, 3'd4, 2'd1, 1'b0, 4'd7, 2'b00, 1);
  fill_cpu0(5, 8'h8b, 16'hffff);
  write_cpu0(32'h80000650, 8'd4, 3'd4, 2'd1, 1'b0, 4'd7, 2'b00, 1);

  // 6. Exclusive access:
  //    6a) Inside one stripe (0x80000800, 16B aligned inside ddr0): EXOKAY read + EXOKAY write
  read_check_cpu0(32'h80000800, 8'd0, 3'd4, 2'd1, 1'b1, 4'd8, 2'b01, 0);
  fill_cpu0(1, 8'h91, 16'hffff);
  write_cpu0(32'h80000800, 8'd0, 3'd4, 2'd1, 1'b1, 4'd8, 2'b01, 1);
  read_check_cpu0(32'h80000800, 8'd0, 3'd4, 2'd1, 1'b0, 4'd8, 2'b00, 1);
  //    6b) Reservation broken by cpu1 normal write -> cpu0 exclusive write answers OKAY, no overwrite
  read_check_cpu0(32'h80000800, 8'd0, 3'd4, 2'd1, 1'b1, 4'd8, 2'b01, 1);
  fill_cpu1(1, 8'h92, 4'hf);
  write_cpu1(32'h80000800, 8'd0, 3'd2, 2'd1, 1'b0, 4'd1, 2'b00, 1);
  fill_cpu0(1, 8'h99, 16'hffff);
  write_cpu0(32'h80000800, 8'd0, 3'd4, 2'd1, 1'b1, 4'd8, 2'b00, 0); // failed exclusive -> OKAY, memory unchanged
  read_check_cpu0(32'h80000800, 8'd0, 3'd4, 2'd1, 1'b0, 4'd8, 2'b00, 1);
  //    6c) Exclusive ACROSS a stripe edge (G=64): MUST return SLVERR and ZERO member accesses!
  repeat (6) @(posedge aclk);
  snap_aw0 = ddr0_aw_count; snap_aw1 = ddr1_aw_count; snap_aw2 = ddr2_aw_count; snap_aw3 = ddr3_aw_count;
  snap_ar0 = ddr0_ar_count; snap_ar1 = ddr1_ar_count; snap_ar2 = ddr2_ar_count; snap_ar3 = ddr3_ar_count;
  // 128-byte aligned exclusive at 0x80000900 (crosses ddr0 -> ddr1)
  read_check_cpu0(32'h80000900, 8'd7, 3'd4, 2'd1, 1'b1, 4'd9, 2'b10, 0);
  fill_cpu0(8, 8'haa, 16'hffff);
  write_cpu0(32'h80000900, 8'd7, 3'd4, 2'd1, 1'b1, 4'd9, 2'b10, 0);
  // 64-byte unaligned exclusive crossing 0x80000940 edge
  read_check_cpu0(32'h80000920, 8'd3, 3'd4, 2'd1, 1'b1, 4'd9, 2'b10, 0);
  fill_cpu0(4, 8'hab, 16'hffff);
  write_cpu0(32'h80000920, 8'd3, 3'd4, 2'd1, 1'b1, 4'd9, 2'b10, 0);
  repeat (10) @(posedge aclk);
  if (ddr0_aw_count != snap_aw0 || ddr1_aw_count != snap_aw1 ||
      ddr2_aw_count != snap_aw2 || ddr3_aw_count != snap_aw3 ||
      ddr0_ar_count != snap_ar0 || ddr1_ar_count != snap_ar1 ||
      ddr2_ar_count != snap_ar2 || ddr3_ar_count != snap_ar3) begin
    $display("CHECK_FAIL: exclusive across stripe edge reached a member target");
    $finish(1);
  end

  // 7. Concurrent multi-ID overlapped reads/writes AND concurrent cpu0 + cpu1 traffic
  fork
    begin
      // cpu0 back-to-back same-ID bursts across members + different IDs to all 4 members
      fill_cpu0(12, 8'hb1, 16'hffff);
      write_cpu0(32'h80000a00, 8'd11, 3'd4, 2'd1, 1'b0, 4'd0, 2'b00, 1);
      fill_cpu0(12, 8'hb2, 16'hffff);
      write_cpu0(32'h80000b00, 8'd11, 3'd4, 2'd1, 1'b0, 4'd0, 2'b00, 1);
      read_check_cpu0(32'h80000a00, 8'd11, 3'd4, 2'd1, 1'b0, 4'd0, 2'b00, 1);
      read_check_cpu0(32'h80000b00, 8'd11, 3'd4, 2'd1, 1'b0, 4'd0, 2'b00, 1);
    end
    begin
      // cpu1 concurrently writes & reads round 12..13 across all 4 members
      fill_cpu1(24, 8'hc1, 4'hf);
      write_cpu1(32'h80000c20, 8'd23, 3'd2, 2'd1, 1'b0, 4'd1, 2'b00, 1);
      read_check_cpu1(32'h80000c20, 8'd23, 3'd2, 2'd1, 1'b0, 4'd1, 2'b00, 1);
    end
  join

  // 8. Different-ID pipelined reads in flight simultaneously to all 4 members on cpu0
  //    Issue 4 ARs with IDs 10, 11, 12, 13 to ddr0, ddr1, ddr2, ddr3 without waiting for R!
  cpu0_bp = 0;
  for (i = 0; i < 4; i = i + 1) rid_beat[i] = 0;
  @(negedge aclk);
  for (i = 0; i < 4; i = i + 1) begin
    nl_i_cpu0_araddr = 32'h80000000 + i * 64;
    nl_i_cpu0_arlen = 8'd1;
    nl_i_cpu0_arsize = 3'd4;
    nl_i_cpu0_arburst = 2'd1;
    nl_i_cpu0_arlock = 1'b0;
    nl_i_cpu0_arid = 4'd10 + i[3:0];
    nl_i_cpu0_arcache = 4'b0011;
    nl_i_cpu0_arprot = 3'b000;
    nl_i_cpu0_arvalid = 1'b1;
    @(posedge aclk);
    while (!nl_i_cpu0_arready) @(posedge aclk);
    @(negedge aclk);
    nl_i_cpu0_arvalid = 1'b0;
  end
  r_done_cnt = 0;
  while (r_done_cnt < 4) begin
    @(posedge aclk);
    if (nl_i_cpu0_rvalid && nl_i_cpu0_rready) begin
      if (nl_i_cpu0_rresp !== 2'b00) begin
        $display("CHECK_FAIL: pipelined multi-ID RRESP=%0d", nl_i_cpu0_rresp);
        $finish(1);
      end
      if (nl_i_cpu0_rid < 4'd10 || nl_i_cpu0_rid > 4'd13) begin
        $display("CHECK_FAIL: pipelined multi-ID unexpected RID=%0d", nl_i_cpu0_rid);
        $finish(1);
      end
      m_id = nl_i_cpu0_rid - 4'd10;
      for (bi_chk = 0; bi_chk < 16; bi_chk = bi_chk + 1) begin
        gidx_chk = m_id * 64 + rid_beat[m_id] * 16 + bi_chk;
        if (nl_i_cpu0_rdata[bi_chk * 8 +: 8] !== ref_mem[gidx_chk]) begin
          $display("CHECK_FAIL: pipelined multi-ID RDATA mismatch m=%0d beat=%0d byte=%0d",
                   m_id, rid_beat[m_id], bi_chk);
          $finish(1);
        end
      end
      rid_beat[m_id] = rid_beat[m_id] + 1;
      if (nl_i_cpu0_rlast) r_done_cnt = r_done_cnt + 1;
    end
  end

  // 9. Same-ID pipelined reads across two different members (slow ddr0 then fast ddr1):
  //    ddr0 (delay 12) MUST return both beats before ddr1 (delay 1) for same ARID=0.
  @(negedge aclk);
  for (i = 0; i < 2; i = i + 1) begin
    nl_i_cpu0_araddr = 32'h80000000 + i * 64;
    nl_i_cpu0_arlen = 8'd1;
    nl_i_cpu0_arsize = 3'd4;
    nl_i_cpu0_arburst = 2'd1;
    nl_i_cpu0_arlock = 1'b0;
    nl_i_cpu0_arid = 4'd0;
    nl_i_cpu0_arcache = 4'b0011;
    nl_i_cpu0_arprot = 3'b000;
    nl_i_cpu0_arvalid = 1'b1;
    @(posedge aclk);
    while (!nl_i_cpu0_arready) @(posedge aclk);
    @(negedge aclk);
    nl_i_cpu0_arvalid = 1'b0;
  end
  r_done_cnt = 0;
  m_id = 0;
  while (r_done_cnt < 2) begin
    @(posedge aclk);
    if (nl_i_cpu0_rvalid && nl_i_cpu0_rready) begin
      if (nl_i_cpu0_rid !== 4'd0 || nl_i_cpu0_rresp !== 2'b00) begin
        $display("CHECK_FAIL: same-ID pipelined RID=%0d RRESP=%0d", nl_i_cpu0_rid, nl_i_cpu0_rresp);
        $finish(1);
      end
      for (bi_chk = 0; bi_chk < 16; bi_chk = bi_chk + 1) begin
        gidx_chk = r_done_cnt * 64 + m_id * 16 + bi_chk;
        if (nl_i_cpu0_rdata[bi_chk * 8 +: 8] !== ref_mem[gidx_chk]) begin
          $display("CHECK_FAIL: same-ID order violation burst=%0d beat=%0d byte=%0d got=0x%02x want=0x%02x",
                   r_done_cnt, m_id, bi_chk, nl_i_cpu0_rdata[bi_chk * 8 +: 8], ref_mem[gidx_chk]);
          $finish(1);
        end
      end
      if (nl_i_cpu0_rlast) begin
        r_done_cnt = r_done_cnt + 1;
        m_id = 0;
      end else begin
        m_id = m_id + 1;
      end
    end
  end

  // Dump member memories and expected global memory for C header _GLOBAL verification
  fd_m = $fopen("{member_dump}", "w");
  fd_e = $fopen("{expected_dump}", "w");
  for (i = 0; i < {slice_bytes}; i = i + 1) begin
    if (ddr0_mem_written[i]) $fwrite(fd_m, "0 %x %x\\n", i, ddr0_mem[i]);
    if (ddr1_mem_written[i]) $fwrite(fd_m, "1 %x %x\\n", i, ddr1_mem[i]);
    if (ddr2_mem_written[i]) $fwrite(fd_m, "2 %x %x\\n", i, ddr2_mem[i]);
    if (ddr3_mem_written[i]) $fwrite(fd_m, "3 %x %x\\n", i, ddr3_mem[i]);
  end
  for (i = 0; i < {size}; i = i + 1) begin
    if (ref_written[i]) $fwrite(fd_e, "%x %x\\n", 32'h{base:x} + i, ref_mem[i]);
  end
  $fclose(fd_m);
  $fclose(fd_e);

  $display("NOCLOOM_PASS");
  $finish;
end
endmodule
"""
    (case_dir / "tb.sv").write_text(tb, encoding="utf-8")
    run_sim(case_dir, sim_args)
    verify_mem_with_c_header(cc, out_dir, case_dir,
                             "nocloom_stripe_axi4.cpu0.addresses.h",
                             "NOCLOOM_STRIPE_AXI4_CPU0_DRAM",
                             base, size, member_dump, expected_dump)


def run_case_axi4_48b(cli: str, cc: str, case_dir: Path, sim_args, rows: bool = False) -> None:
    """Config E: 48-bit address space with non-zero base above 4 GiB, 48-bit member address ports,
    G = 256, slow first member (ddr0 delay 20) vs fast second member (ddr1 delay 0), half-rate link
    on member ddr2, same-ID cross-member writes and reads, unaligned INCR, WRAP and exclusive.
    With rows, ddr0 and ddr1 keep 64 shared target rows and ddr2 and ddr3 split 16 rows into 8 reads
    and 8 writes, so every member uses the row-table layout.
    """
    name = "stripe_axi4_rows" if rows else "stripe_axi4_48b"
    extra = ["", "", "", ""]
    if rows:
        split = ", max_outstanding: 16, capacity_split: {reads: 8, writes: 8}"
        extra = [", max_outstanding: 64"] * 2 + [split] * 2
    out_dir = case_dir / "out"
    base = 0x100000000000
    size = 0x10000      # 64 KiB = 256 stripes (64 rounds x 4 members)
    slice_bytes = 0x4000
    g = 256
    local_bases = [0x0, 0x10000, 0x20000, 0x30000]

    yaml_text = f"""schema_version: 10
name: {name}
address_width: 48
clock_domains:
  - {{name: main, clock_port: aclk, reset_port: aresetn, gated: false}}
reset_ports:
  - {{name: aresetn}}
initiators:
  - name: cpu0
    clock_domain: main
    protocol: axi4
    data_width: 64
    address_width: 48
    id_width: 4
    len_width: 8
    max_outstanding: 4
targets:
  - {{name: ddr0, clock_domain: main, protocol: axi4, data_width: 64, address_width: 48, id_width: 8, len_width: 8, exclusive: network, attributes: amba{extra[0]}}}
  - {{name: ddr1, clock_domain: main, protocol: axi4, data_width: 64, address_width: 48, id_width: 8, len_width: 8, exclusive: network, attributes: amba{extra[1]}}}
  - {{name: ddr2, clock_domain: main, protocol: axi4, data_width: 64, address_width: 48, id_width: 8, len_width: 8, exclusive: network, attributes: amba{extra[2]}}}
  - {{name: ddr3, clock_domain: main, protocol: axi4, data_width: 64, address_width: 48, id_width: 8, len_width: 8, exclusive: network, attributes: amba{extra[3]}}}
topology:
  request:
    nodes:
      - {{name: sw0, clock_domain: main}}
      - {{name: sw_half, clock_domain: main}}
    links:
      - {{from: sw0, to: sw_half, pipeline: {{slice: half}}}}
    entries:
      - {{endpoint: cpu0, node: sw0}}
    exits:
      - {{endpoint: ddr0, node: sw0}}
      - {{endpoint: ddr1, node: sw0}}
      - {{endpoint: ddr2, node: sw_half}}
      - {{endpoint: ddr3, node: sw0}}
  response:
    nodes:
      - {{name: sw0, clock_domain: main}}
      - {{name: sw_half, clock_domain: main}}
    links:
      - {{from: sw_half, to: sw0, pipeline: {{slice: half}}}}
    entries:
      - {{endpoint: ddr0, node: sw0}}
      - {{endpoint: ddr1, node: sw0}}
      - {{endpoint: ddr2, node: sw_half}}
      - {{endpoint: ddr3, node: sw0}}
    exits:
      - {{endpoint: cpu0, node: sw0}}
address_stripes:
  - name: dram
    base: '0x{base:x}'
    size: '0x{size:x}'
    stripe_bytes: {g}
    line_bytes: 64
    members:
      - {{target: ddr0, local_address: '0x{local_bases[0]:x}'}}
      - {{target: ddr1, local_address: '0x{local_bases[1]:x}'}}
      - {{target: ddr2, local_address: '0x{local_bases[2]:x}'}}
      - {{target: ddr3, local_address: '0x{local_bases[3]:x}'}}
connectivity: all
output: {{backend: verilog, language: verilog_2001}}
"""
    yaml_path = case_dir / f"{name}.yaml"
    yaml_path.write_text(yaml_text, encoding="utf-8")
    run_cli(cli, yaml_path, out_dir)

    rtl_file = case_dir / "network.v"
    rtl_file.write_text(sim_engine.generated_rtl(out_dir / f"nocloom_{name}.v"), encoding="utf-8")
    decls, conns = port_decls_and_conns(out_dir / f"nocloom_{name}.v", f"nocloom_{name}")

    bfms = "\n".join([
        axi4_target_bfm("ddr0", 0, "aclk", "aresetn", 64, 48, 8, 8, local_bases[0], slice_bytes, g, 20, "E001"),
        axi4_target_bfm("ddr1", 1, "aclk", "aresetn", 64, 48, 8, 8, local_bases[1], slice_bytes, g, 0,  "E002"),
        axi4_target_bfm("ddr2", 2, "aclk", "aresetn", 64, 48, 8, 8, local_bases[2], slice_bytes, g, 3,  "E003"),
        axi4_target_bfm("ddr3", 3, "aclk", "aresetn", 64, 48, 8, 8, local_bases[3], slice_bytes, g, 1,  "E004"),
    ])

    member_dump = case_dir / "member_mem.txt"
    expected_dump = case_dir / "expected_global.txt"

    tb = f"""`timescale 1ns/1ps
module tb;
{decls}
nocloom_{name} dut (
    {conns}
);

initial aclk = 0;
always #5 aclk = ~aclk;

reg [7:0] ref_mem [0:{size - 1}];
reg ref_written [0:{size - 1}];
integer ri, i, k, b, fd_m, fd_e, r_done, r_beat, b_done, bi_chk;
integer snap_aw0, snap_aw1, snap_aw2, snap_aw3, snap_ar0, snap_ar1, snap_ar2, snap_ar3;
reg [47:0] gidx_chk;
initial begin
  for (ri = 0; ri < {size}; ri = ri + 1) begin
    ref_mem[ri] = 8'h00;
    ref_written[ri] = 1'b0;
  end
end

{bfms}
{axi_initiator_helpers("cpu0", "aclk", 64, 4, 8, base, size, "6123", aw=48)}

initial begin
  #4000000;
  $display("CHECK_FAIL: 48-bit simulation timeout");
  $finish(1);
end

task automatic fill_cpu0;
  input integer beats;
  input [7:0] seed_b;
  input [7:0] strb_mask;
  integer kb, bb;
  begin
    for (kb = 0; kb < beats; kb = kb + 1) begin
      for (bb = 0; bb < 8; bb = bb + 1)
        cpu0_wbuf[kb][bb * 8 +: 8] = (seed_b + kb * 19 + bb * 7) & 8'hff;
      cpu0_sbuf[kb] = strb_mask;
    end
  end
endtask

initial begin
  aresetn = 0;
  repeat (10) @(posedge aclk);
  aresetn = 1;
  repeat (10) @(posedge aclk);

  // 1. Multi-stripe INCR crossing slow ddr0 -> fast ddr1 -> half-rate ddr2 -> ddr3 (G = 256).
  //    Catches missing serialize at G = 256 (ddr1 delay 0 overtakes ddr0 delay 20) and missing
  //    region-base subtraction on 48-bit member address ports.
  cpu0_bp = 0;
  fill_cpu0(128, 8'h15, 8'hff);
  write_cpu0(48'h100000000000, 8'd127, 3'd3, 2'd1, 1'b0, 4'd0, 2'b00, 1);
  read_check_cpu0(48'h100000000000, 8'd127, 3'd3, 2'd1, 1'b0, 4'd0, 2'b00, 1);

  // 2. Same-ID pipelined cross-member writes (slow ddr0 then fast ddr1, AWID = 0) and reads.
  //    Collect responses in parallel with issuing so cross-member ID serialization never stalls.
  cpu0_bp = 0;
  b_done = 0;
  fork
    begin : same_id_w_issue
      for (i = 0; i < 2; i = i + 1) begin
        @(negedge aclk);
        nl_i_cpu0_awaddr = 48'h100000000400 + i * 256;
        nl_i_cpu0_awlen = 8'd1;
        nl_i_cpu0_awsize = 3'd3;
        nl_i_cpu0_awburst = 2'd1;
        nl_i_cpu0_awlock = 1'b0;
        nl_i_cpu0_awid = 4'd0;
        nl_i_cpu0_awcache = 4'b0011;
        nl_i_cpu0_awprot = 3'b000;
        nl_i_cpu0_awvalid = 1'b1;
        @(posedge aclk);
        while (!nl_i_cpu0_awready) @(posedge aclk);
        for (k = 0; k < 2; k = k + 1) begin
          @(negedge aclk);
          nl_i_cpu0_awvalid = 1'b0;
          nl_i_cpu0_wvalid = 1'b1;
          for (b = 0; b < 8; b = b + 1) begin
            nl_i_cpu0_wdata[b * 8 +: 8] = (8'h70 + i * 32 + k * 8 + b) & 8'hff;
            ref_mem[48'h400 + i * 256 + k * 8 + b] = (8'h70 + i * 32 + k * 8 + b) & 8'hff;
            ref_written[48'h400 + i * 256 + k * 8 + b] = 1'b1;
          end
          nl_i_cpu0_wstrb = 8'hff;
          nl_i_cpu0_wlast = (k == 1);
          @(posedge aclk);
          while (!nl_i_cpu0_wready) @(posedge aclk);
        end
        @(negedge aclk);
        nl_i_cpu0_wvalid = 1'b0;
        nl_i_cpu0_wlast = 1'b0;
      end
    end
    begin : same_id_w_collect
      while (b_done < 2) begin
        @(posedge aclk);
        if (nl_i_cpu0_bvalid && nl_i_cpu0_bready) begin
          if (nl_i_cpu0_bid !== 4'd0 || nl_i_cpu0_bresp !== 2'b00) begin
            $display("CHECK_FAIL: 48b same-ID pipelined B got id=%0d resp=%0d", nl_i_cpu0_bid, nl_i_cpu0_bresp);
            $finish(1);
          end
          b_done = b_done + 1;
        end
      end
    end
  join

  // Issue 2 pipelined same-ID reads (ARID = 0): slow ddr0 then fast ddr1; ddr0 must finish first.
  r_done = 0;
  r_beat = 0;
  fork
    begin : same_id_r_issue
      for (i = 0; i < 2; i = i + 1) begin
        @(negedge aclk);
        nl_i_cpu0_araddr = 48'h100000000400 + i * 256;
        nl_i_cpu0_arlen = 8'd1;
        nl_i_cpu0_arsize = 3'd3;
        nl_i_cpu0_arburst = 2'd1;
        nl_i_cpu0_arlock = 1'b0;
        nl_i_cpu0_arid = 4'd0;
        nl_i_cpu0_arcache = 4'b0011;
        nl_i_cpu0_arprot = 3'b000;
        nl_i_cpu0_arvalid = 1'b1;
        @(posedge aclk);
        while (!nl_i_cpu0_arready) @(posedge aclk);
        @(negedge aclk);
        nl_i_cpu0_arvalid = 1'b0;
      end
    end
    begin : same_id_r_collect
      while (r_done < 2) begin
        @(posedge aclk);
        if (nl_i_cpu0_rvalid && nl_i_cpu0_rready) begin
          if (nl_i_cpu0_rid !== 4'd0 || nl_i_cpu0_rresp !== 2'b00) begin
            $display("CHECK_FAIL: 48b same-ID pipelined R got id=%0d resp=%0d", nl_i_cpu0_rid, nl_i_cpu0_rresp);
            $finish(1);
          end
          for (bi_chk = 0; bi_chk < 8; bi_chk = bi_chk + 1) begin
            gidx_chk = 48'h400 + r_done * 256 + r_beat * 8 + bi_chk;
            if (nl_i_cpu0_rdata[bi_chk * 8 +: 8] !== ref_mem[gidx_chk]) begin
              $display("CHECK_FAIL: 48b same-ID order violation burst=%0d beat=%0d byte=%0d got=0x%02x want=0x%02x",
                       r_done, r_beat, bi_chk, nl_i_cpu0_rdata[bi_chk * 8 +: 8], ref_mem[gidx_chk]);
              $finish(1);
            end
          end
          if (nl_i_cpu0_rlast) begin
            r_done = r_done + 1;
            r_beat = 0;
          end else begin
            r_beat = r_beat + 1;
          end
        end
      end
    end
  join
  cpu0_bp = 1;

  // 3. Unaligned INCR 1 byte before 256B edge (ddr0 -> ddr1) and narrow beats into half-rate ddr2.
  fill_cpu0(16, 8'h31, 8'hff);
  cpu0_sbuf[0] = 8'h80;
  write_cpu0(48'h1000000008ff, 8'd15, 3'd3, 2'd1, 1'b0, 4'd1, 2'b00, 1);
  read_check_cpu0(48'h1000000008ff, 8'd15, 3'd3, 2'd1, 1'b0, 4'd1, 2'b00, 1);

  for (i = 0; i < 16; i = i + 1) begin
    cpu0_wbuf[i] = {{2{{8'h40 + i[7:0], 8'h50 + i[7:0], 8'h60 + i[7:0], 8'h70 + i[7:0]}}}};
    cpu0_sbuf[i] = (8'h0f << (((48'h1000000009e8 + i * 4) & 48'h7)));
  end
  write_cpu0(48'h1000000009e8, 8'd15, 3'd2, 2'd1, 1'b0, 4'd2, 2'b00, 1);
  read_check_cpu0(48'h1000000009e8, 8'd15, 3'd2, 2'd1, 1'b0, 4'd2, 2'b00, 1);

  // 4. 16-beat x 8B = 128B WRAP inside half-rate member ddr2.
  fill_cpu0(16, 8'h52, 8'hff);
  write_cpu0(48'h100000000e40, 8'd15, 3'd3, 2'd2, 1'b0, 4'd3, 2'b00, 1);
  read_check_cpu0(48'h100000000e40, 8'd15, 3'd3, 2'd2, 1'b0, 4'd3, 2'b00, 1);

  // 4b. 4-beat FIXED write and read on one address of half-rate member ddr2.
  fill_cpu0(4, 8'h61, 8'hff);
  write_cpu0(48'h100000000a10, 8'd3, 3'd3, 2'd0, 1'b0, 4'd3, 2'b00, 1);
  read_check_cpu0(48'h100000000a10, 8'd3, 3'd3, 2'd0, 1'b0, 4'd3, 2'b00, 1);

  // 5. Exclusive inside one 256B stripe succeeds; unaligned exclusive crossing 256B edge -> SLVERR, 0 accesses.
  read_check_cpu0(48'h100000001000, 8'd0, 3'd3, 2'd1, 1'b1, 4'd4, 2'b01, 0);
  fill_cpu0(1, 8'h95, 8'hff);
  write_cpu0(48'h100000001000, 8'd0, 3'd3, 2'd1, 1'b1, 4'd4, 2'b01, 1);
  read_check_cpu0(48'h100000001000, 8'd0, 3'd3, 2'd1, 1'b0, 4'd4, 2'b00, 1);

  repeat (6) @(posedge aclk);
  snap_aw0 = ddr0_aw_count; snap_aw1 = ddr1_aw_count; snap_aw2 = ddr2_aw_count; snap_aw3 = ddr3_aw_count;
  snap_ar0 = ddr0_ar_count; snap_ar1 = ddr1_ar_count; snap_ar2 = ddr2_ar_count; snap_ar3 = ddr3_ar_count;
  read_check_cpu0(48'h1000000010c0, 8'd15, 3'd3, 2'd1, 1'b1, 4'd5, 2'b10, 0);
  fill_cpu0(16, 8'h96, 8'hff);
  write_cpu0(48'h1000000010c0, 8'd15, 3'd3, 2'd1, 1'b1, 4'd5, 2'b10, 0);
  repeat (10) @(posedge aclk);
  if (ddr0_aw_count != snap_aw0 || ddr1_aw_count != snap_aw1 ||
      ddr2_aw_count != snap_aw2 || ddr3_aw_count != snap_aw3 ||
      ddr0_ar_count != snap_ar0 || ddr1_ar_count != snap_ar1 ||
      ddr2_ar_count != snap_ar2 || ddr3_ar_count != snap_ar3) begin
    $display("CHECK_FAIL: 48b exclusive across stripe edge reached a member target");
    $finish(1);
  end

  fd_m = $fopen("{member_dump}", "w");
  fd_e = $fopen("{expected_dump}", "w");
  for (i = 0; i < {slice_bytes}; i = i + 1) begin
    if (ddr0_mem_written[i]) $fwrite(fd_m, "0 %x %x\\n", i, ddr0_mem[i]);
    if (ddr1_mem_written[i]) $fwrite(fd_m, "1 %x %x\\n", i, ddr1_mem[i]);
    if (ddr2_mem_written[i]) $fwrite(fd_m, "2 %x %x\\n", i, ddr2_mem[i]);
    if (ddr3_mem_written[i]) $fwrite(fd_m, "3 %x %x\\n", i, ddr3_mem[i]);
  end
  for (i = 0; i < {size}; i = i + 1) begin
    if (ref_written[i]) $fwrite(fd_e, "%x %x\\n", 48'h{base:x} + i, ref_mem[i]);
  end
  $fclose(fd_m);
  $fclose(fd_e);

  $display("NOCLOOM_PASS");
  $finish;
end
endmodule
"""
    (case_dir / "tb.sv").write_text(tb, encoding="utf-8")
    run_sim(case_dir, sim_args)
    verify_mem_with_c_header(cc, out_dir, case_dir,
                             f"nocloom_{name}.cpu0.addresses.h",
                             f"NOCLOOM_{name.upper()}_CPU0_DRAM",
                             base, size, member_dump, expected_dump)


def run_case_axi3_wide(cli: str, cc: str, case_dir: Path, sim_args) -> None:
    """Config B (64-bit initiator -> 4 x 256-bit AXI4 members, G = 256, width conversion)
    and Config C (64-bit AXI3 initiator -> 8 x 64-bit AXI3 members, G = 4096, WID check).
    """
    # --- Config B: 256-bit AXI4 members behind 64-bit path, G = 256 ---
    case_b = case_dir / "wide256"
    case_b.mkdir(parents=True, exist_ok=True)
    out_b = case_b / "out"
    base_b, size_b, slice_b, g_b = 0x80000000, 0x4000, 0x1000, 256
    yaml_b = f"""schema_version: 10
name: stripe_wide
address_width: 32
clock_domains:
  - name: main
    clock_port: aclk
    reset_port: aresetn
    gated: false
reset_ports:
  - name: aresetn
initiators:
  - name: cpu0
    clock_domain: main
    protocol: axi4
    data_width: 64
    address_width: 32
    id_width: 4
    len_width: 8
    max_outstanding: 4
targets:
  - {{name: m0, clock_domain: main, protocol: axi4, data_width: 256, address_width: 16, id_width: 8, len_width: 8, attributes: amba}}
  - {{name: m1, clock_domain: main, protocol: axi4, data_width: 256, address_width: 16, id_width: 8, len_width: 8, attributes: amba}}
  - {{name: m2, clock_domain: main, protocol: axi4, data_width: 256, address_width: 16, id_width: 8, len_width: 8, attributes: amba}}
  - {{name: m3, clock_domain: main, protocol: axi4, data_width: 256, address_width: 16, id_width: 8, len_width: 8, attributes: amba}}
address_stripes:
  - name: dram
    base: '0x{base_b:x}'
    size: '0x{size_b:x}'
    stripe_bytes: {g_b}
    members:
      - {{target: m0, local_address: '0x0'}}
      - {{target: m1, local_address: '0x1000'}}
      - {{target: m2, local_address: '0x2000'}}
      - {{target: m3, local_address: '0x3000'}}
connectivity: all
output: {{backend: verilog, language: verilog_2001}}
"""
    (case_b / "d.yaml").write_text(yaml_b, encoding="utf-8")
    run_cli(cli, case_b / "d.yaml", out_b)
    (case_b / "network.v").write_text(sim_engine.generated_rtl(out_b / "nocloom_stripe_wide.v"), encoding="utf-8")
    decls_b, conns_b = port_decls_and_conns(out_b / "nocloom_stripe_wide.v", "nocloom_stripe_wide")
    bfms_b = "\n".join([
        axi4_target_bfm(f"m{h}", h, "aclk", "aresetn", 256, 16, 8, 8, h * 0x1000, slice_b, g_b,
                        [20, 0, 3, 2][h], f"B00{h}")
        for h in range(4)
    ])
    md_b, ed_b = case_b / "m.txt", case_b / "e.txt"
    tb_b = f"""`timescale 1ns/1ps
module tb;
{decls_b}
nocloom_stripe_wide dut ({conns_b});
initial aclk = 0; always #5 aclk = ~aclk;
reg [7:0] ref_mem [0:{size_b - 1}];
reg ref_written [0:{size_b - 1}];
integer ri, i, k, b, fd_m, fd_e;
initial begin
  for (ri = 0; ri < {size_b}; ri = ri + 1) begin ref_mem[ri] = 0; ref_written[ri] = 0; end
end
{bfms_b}
{axi_initiator_helpers("cpu0", "aclk", 64, 4, 8, base_b, size_b, "9911")}
initial begin #3000000; $display("CHECK_FAIL: timeout"); $finish(1); end
initial begin
  aresetn = 0; repeat (8) @(posedge aclk); aresetn = 1; repeat (8) @(posedge aclk);
  // Cross all 4 x 256B stripes with 64-bit beats (64 beats = 512 bytes = 2 stripes) + unaligned + WRAP
  for (k = 0; k < 64; k = k + 1) begin
    for (b = 0; b < 8; b = b + 1) cpu0_wbuf[k][b * 8 +: 8] = (8'h21 + k * 7 + b) & 8'hff;
    cpu0_sbuf[k] = 8'hff;
  end
  write_cpu0(32'h800000e0, 8'd63, 3'd3, 2'd1, 1'b0, 4'd0, 2'b00, 1);
  read_check_cpu0(32'h800000e0, 8'd63, 3'd3, 2'd1, 1'b0, 4'd0, 2'b00, 1);
  write_cpu0(32'h800002f0, 8'd47, 3'd3, 2'd1, 1'b0, 4'd1, 2'b00, 1);
  read_check_cpu0(32'h800002f0, 8'd47, 3'd3, 2'd1, 1'b0, 4'd1, 2'b00, 1);
  // 16-beat x 8B = 128B WRAP inside one 256B stripe
  write_cpu0(32'h80000540, 8'd15, 3'd3, 2'd2, 1'b0, 4'd2, 2'b00, 1);
  read_check_cpu0(32'h80000540, 8'd15, 3'd3, 2'd2, 1'b0, 4'd2, 2'b00, 1);
  fd_m = $fopen("{md_b}", "w"); fd_e = $fopen("{ed_b}", "w");
  for (i = 0; i < {slice_b}; i = i + 1) begin
    if (m0_mem_written[i]) $fwrite(fd_m, "0 %x %x\\n", i, m0_mem[i]);
    if (m1_mem_written[i]) $fwrite(fd_m, "1 %x %x\\n", i, m1_mem[i]);
    if (m2_mem_written[i]) $fwrite(fd_m, "2 %x %x\\n", i, m2_mem[i]);
    if (m3_mem_written[i]) $fwrite(fd_m, "3 %x %x\\n", i, m3_mem[i]);
  end
  for (i = 0; i < {size_b}; i = i + 1) if (ref_written[i]) $fwrite(fd_e, "%x %x\\n", 32'h{base_b:x} + i, ref_mem[i]);
  $fclose(fd_m); $fclose(fd_e);
  $display("NOCLOOM_PASS"); $finish;
end
endmodule
"""
    (case_b / "tb.sv").write_text(tb_b, encoding="utf-8")
    run_sim(case_b, sim_args)
    verify_mem_with_c_header(cc, out_b, case_b,
                             "nocloom_stripe_wide.cpu0.addresses.h",
                             "NOCLOOM_STRIPE_WIDE_CPU0_DRAM",
                             base_b, size_b, md_b, ed_b)

    # --- Config C: 8-member AXI3 region with G = 4096 ---
    case_c = case_dir / "axi3_8m"
    case_c.mkdir(parents=True, exist_ok=True)
    out_c = case_c / "out"
    base_c, size_c, slice_c, g_c = 0x80000000, 0x10000, 0x2000, 4096
    targets_c = "\n".join(
        f"  - {{name: m{h}, clock_domain: main, protocol: axi3, data_width: 64, address_width: 16, id_width: 8, len_width: 4, attributes: amba}}"
        for h in range(8)
    )
    members_c = "\n".join(f"      - {{target: m{h}, local_address: '0x0'}}" for h in range(8))
    yaml_c = f"""schema_version: 10
name: stripe_axi3
address_width: 32
clock_domains:
  - name: main
    clock_port: aclk
    reset_port: aresetn
    gated: false
reset_ports:
  - name: aresetn
initiators:
  - name: cpu0
    clock_domain: main
    protocol: axi3
    data_width: 64
    address_width: 32
    id_width: 4
    len_width: 4
    max_outstanding: 4
targets:
{targets_c}
address_stripes:
  - name: dram
    base: '0x{base_c:x}'
    size: '0x{size_c:x}'
    stripe_bytes: {g_c}
    members:
{members_c}
connectivity: all
output: {{backend: verilog, language: verilog_2001}}
"""
    (case_c / "d.yaml").write_text(yaml_c, encoding="utf-8")
    run_cli(cli, case_c / "d.yaml", out_c)
    (case_c / "network.v").write_text(sim_engine.generated_rtl(out_c / "nocloom_stripe_axi3.v"), encoding="utf-8")
    decls_c, conns_c = port_decls_and_conns(out_c / "nocloom_stripe_axi3.v", "nocloom_stripe_axi3")
    bfms_c = "\n".join([
        axi4_target_bfm(f"m{h}", h, "aclk", "aresetn", 64, 16, 8, 4, 0, slice_c, g_c,
                        1 + (h % 4), f"C00{h}", axi3=True)
        for h in range(8)
    ])
    md_c, ed_c = case_c / "m.txt", case_c / "e.txt"
    dump_c = "\n".join(
        f'    if (m{h}_mem_written[i]) $fwrite(fd_m, "{h} %x %x\\n", i, m{h}_mem[i]);'
        for h in range(8)
    )
    tb_c = f"""`timescale 1ns/1ps
module tb;
{decls_c}
nocloom_stripe_axi3 dut ({conns_c});
initial aclk = 0; always #5 aclk = ~aclk;
reg [7:0] ref_mem [0:{size_c - 1}];
reg ref_written [0:{size_c - 1}];
integer ri, i, k, b, m_idx, rnd, fd_m, fd_e;
initial begin
  for (ri = 0; ri < {size_c}; ri = ri + 1) begin ref_mem[ri] = 0; ref_written[ri] = 0; end
end
{bfms_c}
{axi_initiator_helpers("cpu0", "aclk", 64, 4, 4, base_c, size_c, "7733", axi3=True)}
initial begin #3000000; $display("CHECK_FAIL: timeout"); $finish(1); end
initial begin
  aresetn = 0; repeat (8) @(posedge aclk); aresetn = 1; repeat (8) @(posedge aclk);
  // Hit all 8 AXI3 members across both rounds (0 and 1) with 4-beat INCR bursts
  for (rnd = 0; rnd < 2; rnd = rnd + 1) begin
    for (m_idx = 0; m_idx < 8; m_idx = m_idx + 1) begin
      for (k = 0; k < 4; k = k + 1) begin
        for (b = 0; b < 8; b = b + 1)
          cpu0_wbuf[k][b * 8 +: 8] = (8'h30 + rnd * 64 + m_idx * 8 + k * 2 + b) & 8'hff;
        cpu0_sbuf[k] = 8'hff;
      end
      write_cpu0(32'h80000000 + rnd * 32768 + m_idx * 4096 + 32'h10, 4'd3, 3'd3, 2'd1, 2'b00, m_idx[3:0], 2'b00, 1);
      read_check_cpu0(32'h80000000 + rnd * 32768 + m_idx * 4096 + 32'h10, 4'd3, 3'd3, 2'd1, 2'b00, m_idx[3:0], 2'b00, 1);
    end
  end
  fd_m = $fopen("{md_c}", "w"); fd_e = $fopen("{ed_c}", "w");
  for (i = 0; i < {slice_c}; i = i + 1) begin
{dump_c}
  end
  for (i = 0; i < {size_c}; i = i + 1) if (ref_written[i]) $fwrite(fd_e, "%x %x\\n", 32'h{base_c:x} + i, ref_mem[i]);
  $fclose(fd_m); $fclose(fd_e);
  $display("NOCLOOM_PASS"); $finish;
end
endmodule
"""
    (case_c / "tb.sv").write_text(tb_c, encoding="utf-8")
    run_sim(case_c, sim_args)
    verify_mem_with_c_header(cc, out_c, case_c,
                             "nocloom_stripe_axi3.cpu0.addresses.h",
                             "NOCLOOM_STRIPE_AXI3_CPU0_DRAM",
                             base_c, size_c, md_c, ed_c)


def run_case_lite(cli: str, cc: str, case_d: Path, sim_args) -> None:
    """Config D: 4 AXI4-Lite members with both AXI4 and AXI4-Lite initiators."""
    out_d = case_d / "out"
    base_d, size_d, slice_d, g_d = 0x80000000, 0x1000, 0x400, 64
    yaml_d = f"""schema_version: 10
name: stripe_lite
address_width: 32
clock_domains:
  - name: main
    clock_port: aclk
    reset_port: aresetn
    gated: false
reset_ports:
  - name: aresetn
initiators:
  - name: cpu0
    clock_domain: main
    protocol: axi4
    data_width: 32
    address_width: 32
    id_width: 4
    len_width: 8
    max_outstanding: 4
  - name: cpu1
    clock_domain: main
    protocol: axi4_lite
    data_width: 32
    address_width: 32
targets:
  - {{name: l0, clock_domain: main, protocol: axi4_lite, data_width: 32, address_width: 16, attributes: amba}}
  - {{name: l1, clock_domain: main, protocol: axi4_lite, data_width: 32, address_width: 16, attributes: amba}}
  - {{name: l2, clock_domain: main, protocol: axi4_lite, data_width: 32, address_width: 16, attributes: amba}}
  - {{name: l3, clock_domain: main, protocol: axi4_lite, data_width: 32, address_width: 16, attributes: amba}}
address_stripes:
  - name: regs
    base: '0x{base_d:x}'
    size: '0x{size_d:x}'
    stripe_bytes: {g_d}
    members:
      - {{target: l0, local_address: '0x0'}}
      - {{target: l1, local_address: '0x400'}}
      - {{target: l2, local_address: '0x800'}}
      - {{target: l3, local_address: '0xc00'}}
connectivity: all
output: {{backend: verilog, language: verilog_2001}}
"""
    (case_d / "d.yaml").write_text(yaml_d, encoding="utf-8")
    run_cli(cli, case_d / "d.yaml", out_d)
    for kind in ("map", "bundle"):
        product = json.loads(next(out_d.glob(f"*.{kind}.json")).read_text())
        address = product["definition"]["contract"]["dedicated_dialects"]["address"]
        assert address == {"stripes": {"decode": "member_local_base_plus_compact_stripe_offset",
                                      "window": "base_and_size_aligned_to_one_full_member_round"}}, address
    (case_d / "network.v").write_text(sim_engine.generated_rtl(out_d / "nocloom_stripe_lite.v"), encoding="utf-8")
    decls_d, conns_d = port_decls_and_conns(out_d / "nocloom_stripe_lite.v", "nocloom_stripe_lite")
    bfms_d = "\n".join([
        axi_lite_target_bfm(f"l{h}", h, "aclk", "aresetn", 32, 16, h * 0x400, slice_d,
                            [6, 1, 4, 2][h], f"D00{h}")
        for h in range(4)
    ])
    md_d, ed_d = case_d / "m.txt", case_d / "e.txt"
    tb_d = f"""`timescale 1ns/1ps
module tb;
{decls_d}
nocloom_stripe_lite dut ({conns_d});
initial aclk = 0; always #5 aclk = ~aclk;
reg [7:0] ref_mem [0:{size_d - 1}];
reg ref_written [0:{size_d - 1}];
integer ri, i, k, b, m_idx, fd_m, fd_e;
initial begin
  for (ri = 0; ri < {size_d}; ri = ri + 1) begin ref_mem[ri] = 0; ref_written[ri] = 0; end
  nl_i_cpu1_awvalid = 0; nl_i_cpu1_awaddr = 0; nl_i_cpu1_awprot = 0;
  nl_i_cpu1_wvalid = 0; nl_i_cpu1_wdata = 0; nl_i_cpu1_wstrb = 0;
  nl_i_cpu1_bready = 1;
  nl_i_cpu1_arvalid = 0; nl_i_cpu1_araddr = 0; nl_i_cpu1_arprot = 0;
  nl_i_cpu1_rready = 1;
end
{bfms_d}
{axi_initiator_helpers("cpu0", "aclk", 32, 4, 8, base_d, size_d, "4422")}

task automatic write_lite_cpu1;
  input [31:0] addr;
  input [31:0] data;
  input [3:0] strb;
  integer bi, gidx;
  reg aw_done, w_done;
  begin
    @(negedge aclk);
    nl_i_cpu1_awaddr = addr; nl_i_cpu1_awprot = 3'b000; nl_i_cpu1_awvalid = 1;
    nl_i_cpu1_wdata = data; nl_i_cpu1_wstrb = strb; nl_i_cpu1_wvalid = 1;
    aw_done = 0; w_done = 0;
    while (!(aw_done && w_done)) begin
      @(posedge aclk);
      if (nl_i_cpu1_awvalid && nl_i_cpu1_awready) aw_done = 1;
      if (nl_i_cpu1_wvalid && nl_i_cpu1_wready) w_done = 1;
      @(negedge aclk);
      if (aw_done) nl_i_cpu1_awvalid = 0;
      if (w_done) nl_i_cpu1_wvalid = 0;
    end
    @(posedge aclk);
    while (!(nl_i_cpu1_bvalid && nl_i_cpu1_bready)) @(posedge aclk);
    if (nl_i_cpu1_bresp !== 2'b00) begin
      $display("CHECK_FAIL: cpu1 Lite BRESP at 0x%h got %0d", addr, nl_i_cpu1_bresp);
      $finish(1);
    end
    for (bi = 0; bi < 4; bi = bi + 1) begin
      if (strb[bi]) begin
        gidx = (addr & ~32'd3) + bi - 32'h{base_d:x};
        ref_mem[gidx] = data[bi * 8 +: 8];
        ref_written[gidx] = 1'b1;
      end
    end
  end
endtask

task automatic read_check_lite_cpu1;
  input [31:0] addr;
  integer bi, gidx;
  begin
    @(negedge aclk);
    nl_i_cpu1_araddr = addr; nl_i_cpu1_arprot = 3'b000; nl_i_cpu1_arvalid = 1;
    @(posedge aclk);
    while (!nl_i_cpu1_arready) @(posedge aclk);
    @(negedge aclk);
    nl_i_cpu1_arvalid = 0;
    @(posedge aclk);
    while (!(nl_i_cpu1_rvalid && nl_i_cpu1_rready)) @(posedge aclk);
    if (nl_i_cpu1_rresp !== 2'b00) begin
      $display("CHECK_FAIL: cpu1 Lite RRESP at 0x%h got %0d", addr, nl_i_cpu1_rresp);
      $finish(1);
    end
    for (bi = 0; bi < 4; bi = bi + 1) begin
      gidx = (addr & ~32'd3) + bi - 32'h{base_d:x};
      if (ref_written[gidx] && nl_i_cpu1_rdata[bi * 8 +: 8] !== ref_mem[gidx]) begin
        $display("CHECK_FAIL: cpu1 Lite RDATA mismatch at 0x%h byte %0d: got 0x%02x want 0x%02x",
                 addr, bi, nl_i_cpu1_rdata[bi * 8 +: 8], ref_mem[gidx]);
        $finish(1);
      end
    end
  end
endtask

initial begin #3000000; $display("CHECK_FAIL: timeout"); $finish(1); end
initial begin
  aresetn = 0; repeat (8) @(posedge aclk); aresetn = 1; repeat (8) @(posedge aclk);
  // Single beats to every member across two rounds from AXI4 initiator cpu0
  for (m_idx = 0; m_idx < 8; m_idx = m_idx + 1) begin
    cpu0_wbuf[0] = 32'hA5000000 + m_idx * 32'h010203;
    cpu0_sbuf[0] = 4'hf;
    write_cpu0(32'h80000000 + m_idx * 64 + 4, 8'd0, 3'd2, 2'd1, 1'b0, m_idx[3:0], 2'b00, 1);
    read_check_cpu0(32'h80000000 + m_idx * 64 + 4, 8'd0, 3'd2, 2'd1, 1'b0, m_idx[3:0], 2'b00, 1);
  end
  // Single beats to every member across two rounds from AXI4-Lite initiator cpu1
  for (m_idx = 0; m_idx < 8; m_idx = m_idx + 1) begin
    write_lite_cpu1(32'h80000400 + m_idx * 64 + 8, 32'h5A000000 + m_idx * 32'h030201, 4'hf);
    read_check_lite_cpu1(32'h80000400 + m_idx * 64 + 8);
  end
  // Cross-initiator readback: cpu0 reads what AXI4-Lite cpu1 wrote
  for (m_idx = 0; m_idx < 4; m_idx = m_idx + 1) begin
    read_check_cpu0(32'h80000400 + m_idx * 64 + 8, 8'd0, 3'd2, 2'd1, 1'b0, m_idx[3:0], 2'b00, 1);
  end
  // Multi-beat INCR burst cut across all 4 Lite members (36 beats = 144 bytes)
  for (k = 0; k < 36; k = k + 1) begin
    for (b = 0; b < 4; b = b + 1) cpu0_wbuf[k][b * 8 +: 8] = (8'h41 + k * 5 + b) & 8'hff;
    cpu0_sbuf[k] = 4'hf;
  end
  write_cpu0(32'h80000230, 8'd35, 3'd2, 2'd1, 1'b0, 4'd0, 2'b00, 1);
  read_check_cpu0(32'h80000230, 8'd35, 3'd2, 2'd1, 1'b0, 4'd0, 2'b00, 1);
  fd_m = $fopen("{md_d}", "w"); fd_e = $fopen("{ed_d}", "w");
  for (i = 0; i < {slice_d}; i = i + 1) begin
    if (l0_mem_written[i]) $fwrite(fd_m, "0 %x %x\\n", i, l0_mem[i]);
    if (l1_mem_written[i]) $fwrite(fd_m, "1 %x %x\\n", i, l1_mem[i]);
    if (l2_mem_written[i]) $fwrite(fd_m, "2 %x %x\\n", i, l2_mem[i]);
    if (l3_mem_written[i]) $fwrite(fd_m, "3 %x %x\\n", i, l3_mem[i]);
  end
  for (i = 0; i < {size_d}; i = i + 1) if (ref_written[i]) $fwrite(fd_e, "%x %x\\n", 32'h{base_d:x} + i, ref_mem[i]);
  $fclose(fd_m); $fclose(fd_e);
  $display("NOCLOOM_PASS"); $finish;
end
endmodule
"""
    (case_d / "tb.sv").write_text(tb_d, encoding="utf-8")
    run_sim(case_d, sim_args)
    verify_mem_with_c_header(cc, out_d, case_d,
                             "nocloom_stripe_lite.cpu0.addresses.h",
                             "NOCLOOM_STRIPE_LITE_CPU0_REGS",
                             base_d, size_d, md_d, ed_d)


def yosys_cells(yosys: str, out_dir: Path, top: str) -> int:
    env = dict(os.environ, COLUMNS="4096")
    res = subprocess.run(
        [yosys, "-p", f"read_verilog *.v; synth -top {top} -flatten; stat"],
        cwd=out_dir, capture_output=True, text=True, env=env, check=False,
    )
    if res.returncode != 0:
        raise AssertionError(f"yosys synth failed:\n{res.stdout[-2000:]}\n{res.stderr[-2000:]}")
    report = res.stdout[res.stdout.rindex("Printing statistics."):]
    m = re.search(r"Number of cells:\s+(\d+)|^\s*(\d+)\s+cells$", report, re.M)
    if not m:
        raise AssertionError(f"cannot parse cell count from yosys output:\n{report[-2000:]}")
    return int(m.group(1) or m.group(2))


def decode_cone_stats(out_dir: Path, top: str) -> dict:
    """Measure exact combinational depth and node count of admission decode cones from netlist."""
    map_data = json.loads((out_dir / f"{top}.map.json").read_text(encoding="utf-8"))
    adm = map_data["network"]["admission"][0]
    ops = []
    for raw in (out_dir / f"{top}.netlist.txt").read_text(encoding="utf-8").splitlines():
        if raw.startswith("value "):
            parts = raw.split()
            ops.append((parts[2], [int(x) for x in parts[3:]]))

    def cone(vid: int):
        memo = {}

        def dfs(v: int):
            if v in memo:
                return memo[v]
            op, args = ops[v]
            if op in ("input", "constant", "state", "clock_gate"):
                res = (0, 0)
            elif op in ("zero_extend", "slice", "keep"):
                res = dfs(args[0])
            elif op == "bit_not":
                d_all, d_sel = dfs(args[0])
                res = (d_all + 1, d_sel)
            elif op == "select":
                cs = [dfs(a) for a in args]
                res = (1 + max(x[0] for x in cs), 1 + max(x[1] for x in cs))
            else:
                cs = [dfs(a) for a in args[:2]]
                res = (1 + max(x[0] for x in cs), max(x[1] for x in cs))
            memo[v] = res
            return res

        d_all, d_sel = dfs(vid)
        return {"op_depth": d_all, "select_depth": d_sel, "nodes": len(memo)}

    return {
        key: cone(int(adm[key].split("/")[1]))
        for key in ("write_route_match", "read_route_match",
                    "write_route_target", "read_route_target")
    }


def run_case_yosys(cli: str, yosys: str, case_y: Path) -> None:
    """Compare 4-member 64-stripe region vs 64 hand-written sub-page mappings with Yosys,
    and verify logarithmic mux-tree decode depth from N = 32 to N = 256 via emitted netlists.
    """

    # 1. 4 members, 64 stripes of 64 bytes (total 4096 bytes) as striped region
    yaml_region = case_y / "region.yaml"
    yaml_region.write_text("""schema_version: 10
name: cmp_region
address_width: 32
clock_domains:
  - {name: main, clock_port: aclk, reset_port: aresetn, gated: false}
reset_ports: [{name: aresetn}]
initiators:
  - {name: cpu0, clock_domain: main, protocol: axi4, data_width: 64, address_width: 32, id_width: 4, len_width: 8, max_outstanding: 2}
targets:
  - {name: m0, clock_domain: main, protocol: axi4, data_width: 64, address_width: 16, id_width: 6, len_width: 8, attributes: amba}
  - {name: m1, clock_domain: main, protocol: axi4, data_width: 64, address_width: 16, id_width: 6, len_width: 8, attributes: amba}
  - {name: m2, clock_domain: main, protocol: axi4, data_width: 64, address_width: 16, id_width: 6, len_width: 8, attributes: amba}
  - {name: m3, clock_domain: main, protocol: axi4, data_width: 64, address_width: 16, id_width: 6, len_width: 8, attributes: amba}
address_stripes:
  - name: dram
    base: '0x80000000'
    size: '0x1000'
    stripe_bytes: 64
    members:
      - {target: m0, local_address: '0x0'}
      - {target: m1, local_address: '0x0'}
      - {target: m2, local_address: '0x0'}
      - {target: m3, local_address: '0x0'}
connectivity: all
output: {backend: verilog, language: verilog_2001}
""", encoding="utf-8")

    # 2. Same 64 stripes as 64 hand-written sub-page mappings (16 per target)
    hw_targets = []
    for h in range(4):
        maps = []
        for r in range(16):
            gaddr = 0x80000000 + (r * 4 + h) * 64
            laddr = r * 64
            maps.append(f"      - {{base: '0x{gaddr:x}', size: '0x40', local_address: '0x{laddr:x}'}}")
        hw_targets.append(
            f"  - name: m{h}\n    clock_domain: main\n    protocol: axi4\n    data_width: 64\n"
            f"    address_width: 16\n    id_width: 6\n    len_width: 8\n    attributes: amba\n"
            f"    mappings:\n" + "\n".join(maps)
        )
    yaml_hw = case_y / "handwritten.yaml"
    yaml_hw.write_text(
        "schema_version: 10\nname: cmp_hw\naddress_width: 32\n"
        "clock_domains:\n  - {name: main, clock_port: aclk, reset_port: aresetn, gated: false}\n"
        "reset_ports: [{name: aresetn}]\n"
        "initiators:\n  - {name: cpu0, clock_domain: main, protocol: axi4, data_width: 64, address_width: 32, id_width: 4, len_width: 8, max_outstanding: 2}\n"
        "targets:\n" + "\n".join(hw_targets) + "\n"
        "connectivity: all\noutput: {backend: verilog, language: verilog_2001}\n",
        encoding="utf-8",
    )

    out_r, out_h = case_y / "out_r", case_y / "out_h"
    run_cli(cli, yaml_region, out_r)
    run_cli(cli, yaml_hw, out_h)
    cells_r = yosys_cells(yosys, out_r, "nocloom_cmp_region")
    cells_h = yosys_cells(yosys, out_h, "nocloom_cmp_hw")
    print(f"yosys cells: stripe_region={cells_r}, handwritten_64_mappings={cells_h}")
    if not (cells_r < cells_h):
        raise AssertionError(
            f"expected stripe region cells ({cells_r}) < 64 hand-written mappings ({cells_h})"
        )

    # 3. N = 32 and N = 256 striped regions: verify O(1) match cone and O(log N) target decode tree
    stats = {}
    for n, total_size in ((32, 0x4000), (256, 0x40000)):
        tgts = "\n".join(
            f"  - {{name: m{h:03d}, clock_domain: main, protocol: axi4_lite, data_width: 32, address_width: 16, attributes: amba}}"
            for h in range(n)
        )
        mems = "\n".join(f"      - {{target: m{h:03d}, local_address: '0x0'}}" for h in range(n))
        yml = case_y / f"n{n}.yaml"
        yml.write_text(
            f"schema_version: 10\nname: stripe_n{n}\naddress_width: 32\n"
            "clock_domains:\n  - {name: main, clock_port: aclk, reset_port: aresetn, gated: false}\n"
            "reset_ports: [{name: aresetn}]\n"
            "initiators:\n  - {name: cpu0, clock_domain: main, protocol: axi4_lite, data_width: 32, address_width: 32}\n"
            f"targets:\n{tgts}\n"
            f"address_stripes:\n  - name: dram\n    base: '0x80000000'\n    size: '0x{total_size:x}'\n"
            f"    stripe_bytes: 256\n    members:\n{mems}\n"
            "connectivity: all\noutput: {backend: verilog, language: verilog_2001}\n",
            encoding="utf-8",
        )
        out_n = case_y / f"out_{n}"
        run_cli(cli, yml, out_n, extra=("--netlist",))
        stats[n] = decode_cone_stats(out_n, f"nocloom_stripe_n{n}")
        print(f"decode N={n}: {stats[n]}")

    if stats[256]["write_route_match"]["nodes"] != stats[32]["write_route_match"]["nodes"]:
        raise AssertionError("route_match cone grew with N, expected O(1) range decode")
    for key in ("write_route_target", "read_route_target"):
        d32 = stats[32][key]["op_depth"]
        d256 = stats[256][key]["op_depth"]
        if d256 - d32 > 4 or d256 >= 24:
            raise AssertionError(
                f"{key} depth grew from {d32} (N=32) to {d256} (N=256), expected O(log N) tree"
            )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--case", choices=("axi4", "axi4_48b", "axi4_rows", "axi3_wide", "lite", "partial_pages", "yosys"),
                        required=True)
    parser.add_argument("--cli", required=True)
    parser.add_argument("--work", required=True)
    parser.add_argument("--c-compiler", default="gcc")
    parser.add_argument("--yosys", default=os.environ.get("NOCLOOM_YOSYS", "yosys"))
    sim_engine.add_arguments(parser)
    args = parser.parse_args()
    work = Path(args.work).resolve()
    work.mkdir(parents=True, exist_ok=True)
    case_dir = Path(tempfile.mkdtemp(prefix=f"{args.case}_", dir=work))
    if args.case == "axi4":
        run_case_axi4(args.cli, args.c_compiler, case_dir, args)
    elif args.case == "axi4_48b":
        run_case_axi4_48b(args.cli, args.c_compiler, case_dir, args)
    elif args.case == "axi4_rows":
        run_case_axi4_48b(args.cli, args.c_compiler, case_dir, args, rows=True)
    elif args.case == "axi3_wide":
        run_case_axi3_wide(args.cli, args.c_compiler, case_dir, args)
    elif args.case == "lite":
        run_case_lite(args.cli, args.c_compiler, case_dir, args)
    elif args.case == "partial_pages":
        run_partial_pages(args.cli, case_dir, args)
    elif args.case == "yosys":
        run_case_yosys(args.cli, args.yosys, case_dir)
    assert not case_dir.is_symlink()
    assert case_dir.resolve() != work and case_dir.resolve().is_relative_to(work)
    shutil.rmtree(case_dir)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
