"""Verify single-outstanding write packetizer counting with miss lag."""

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
    clocks = []
    for port in record["ports"]:
        kind, _, name = port["endpoint"].partition(":")
        sig = port["signal"]
        w = port["width"]
        if kind == "domain":
            alias = port["name"]
            if alias not in clocks:
                clocks.append(alias)
        elif kind == "reset":
            alias = "reset_n"
        elif kind == "test":
            alias = "test_en"
            if alias not in used:
                used.add(alias)
                decls.append("reg test_en = 1'b0;")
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
    return decls, conns, seen, clocks


def axi_target_sv(name, seen, clk="clk"):
    id_w = seen[f"{name}_awid"]
    return f"""
reg {name}_aw_stall = 1'b0;
reg {name}_b_hold = 1'b0;
reg [1:0] {name}_next_bresp = 2'd0;
reg [7:0] {name}_b_delay_cfg = 8'd0;
integer {name}_aw_cnt = 0;
integer {name}_b_cnt = 0;

reg [{id_w - 1}:0] {name}_awid_q [0:15];
reg [7:0] {name}_awlen_q [0:15];
integer {name}_aw_head = 0, {name}_aw_tail = 0, {name}_aw_used = 0;

reg [{id_w - 1}:0] {name}_bid_q [0:15];
reg [1:0] {name}_bresp_q [0:15];
reg [7:0] {name}_bwait_q [0:15];
integer {name}_b_head = 0, {name}_b_tail = 0, {name}_b_used = 0;
integer {name}_w_beats = 0;
integer {name}_bi;

always @(posedge {clk}) begin
  if (!reset_n) begin
    {name}_awready <= 1'b0;
    {name}_wready <= 1'b0;
    {name}_bvalid <= 1'b0;
    {name}_bresp <= 2'd0;
    {name}_bid <= {id_w}'d0;
    {name}_arready <= 1'b0;
    {name}_rvalid <= 1'b0;
    {name}_rdata <= 32'd0;
    {name}_rresp <= 2'd0;
    {name}_rlast <= 1'b0;
    {name}_rid <= {id_w}'d0;
    {name}_aw_head <= 0;
    {name}_aw_tail <= 0;
    {name}_aw_used <= 0;
    {name}_b_head <= 0;
    {name}_b_tail <= 0;
    {name}_b_used <= 0;
    {name}_w_beats <= 0;
    {name}_aw_cnt <= 0;
    {name}_b_cnt <= 0;
    for ({name}_bi = 0; {name}_bi < 16; {name}_bi = {name}_bi + 1)
      {name}_bwait_q[{name}_bi] <= 8'd0;
  end else begin
    {name}_arready <= 1'b0;
    {name}_rvalid <= 1'b0;
    if ({name}_awvalid && {name}_awready) begin
      {name}_awid_q[{name}_aw_tail] <= {name}_awid;
      {name}_awlen_q[{name}_aw_tail] <= {name}_awlen;
      {name}_aw_tail <= ({name}_aw_tail + 1) & 15;
      {name}_aw_cnt <= {name}_aw_cnt + 1;
    end
    if ({name}_wvalid && {name}_wready && {name}_wlast) begin
      {name}_bid_q[{name}_b_tail] <= {name}_awid_q[{name}_aw_head];
      {name}_bresp_q[{name}_b_tail] <= {name}_next_bresp;
      {name}_bwait_q[{name}_b_tail] <= {name}_b_delay_cfg;
      {name}_b_tail <= ({name}_b_tail + 1) & 15;
      {name}_aw_head <= ({name}_aw_head + 1) & 15;
      {name}_w_beats <= 0;
    end else if ({name}_wvalid && {name}_wready) begin
      {name}_w_beats <= {name}_w_beats + 1;
    end
    {name}_aw_used <= {name}_aw_used
      + (({name}_awvalid && {name}_awready) ? 1 : 0)
      - (({name}_wvalid && {name}_wready && {name}_wlast) ? 1 : 0);

    for ({name}_bi = 0; {name}_bi < 16; {name}_bi = {name}_bi + 1) begin
      if ({name}_bwait_q[{name}_bi] != 8'd0)
        {name}_bwait_q[{name}_bi] <= {name}_bwait_q[{name}_bi] - 8'd1;
    end

    if ({name}_bvalid && {name}_bready) begin
      {name}_bvalid <= 1'b0;
      {name}_b_head <= ({name}_b_head + 1) & 15;
      {name}_b_cnt <= {name}_b_cnt + 1;
      {name}_b_used <= {name}_b_used - 1
        + (({name}_wvalid && {name}_wready && {name}_wlast) ? 1 : 0);
    end else begin
      {name}_b_used <= {name}_b_used
        + (({name}_wvalid && {name}_wready && {name}_wlast) ? 1 : 0);
      if (!{name}_bvalid && !{name}_b_hold && {name}_b_used > 0
          && {name}_bwait_q[{name}_b_head] == 8'd0) begin
        {name}_bvalid <= 1'b1;
        {name}_bid <= {name}_bid_q[{name}_b_head];
        {name}_bresp <= {name}_bresp_q[{name}_b_head];
      end
    end

    {name}_awready <= !{name}_aw_stall && ({name}_aw_used < 12);
    {name}_wready <= ({name}_aw_used > 0) || ({name}_awvalid && {name}_awready);
  end
end
"""


def build_tb(module_name, decls, conns, models, body, label, *, extra_clocks="", reset_low=4, reset_wait=2):
    decl_text = "\n".join(decls)
    conn_text = ",\n  ".join(conns)
    return f"""`timescale 1ns/1ps
module tb;
reg clk = 1'b0;
always #5 clk = ~clk;
{extra_clocks}
reg reset_n = 1'b0;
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
      $display("ASSERT_FAIL:MISS_LAG.%0s cycle=%0d", tag, cycle);
      $fatal(1);
    end
  end
endtask

always @(posedge clk) begin
  if (reset_n) begin
    cycle <= cycle + 1;
    if (cycle >= 40000) begin
      $display("ASSERT_FAIL:MISS_LAG.PROGRESS cycle=%0d", cycle);
      $fatal(1);
    end
  end
end

{models}

task do_reset;
  begin
    reset_n = 1'b0;
    cpu_awid = 0;
    cpu_awaddr = 32'd0;
    cpu_awlen = 0;
    cpu_awsize = 3'd2;
    cpu_awburst = 2'd1;
    cpu_awlock = 1'b0;
    cpu_awcache = 4'd0;
    cpu_awprot = 3'd0;
    cpu_awvalid = 1'b0;
    cpu_wdata = 32'd0;
    cpu_wstrb = 4'hF;
    cpu_wlast = 1'b0;
    cpu_wvalid = 1'b0;
    cpu_bready = 1'b1;
    cpu_arid = 0;
    cpu_araddr = 32'd0;
    cpu_arlen = 0;
    cpu_arsize = 3'd2;
    cpu_arburst = 2'd1;
    cpu_arlock = 1'b0;
    cpu_arcache = 4'd0;
    cpu_arprot = 3'd0;
    cpu_arvalid = 1'b0;
    cpu_rready = 1'b1;
    repeat ({reset_low}) @(negedge clk);
    reset_n = 1'b1;
    repeat ({reset_wait}) @(negedge clk);
  end
endtask

{body}

initial begin
  run_all;
  $display("NOCLOOM_PASS packetizer_miss_lag {label}");
  $finish;
end
endmodule
"""


def storage_resources(mapping):
    return {entry["resource"] for entry in mapping.get("network", {}).get("storage", [])}


def case_two_target():
    cfg = dict(
        schema_version=10,
        name="miss_lag_two_target",
        address_width=32,
        clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk", reset_port="reset_n")],
        initiators=[
            dict(
                name="cpu",
                clock_domain="main",
                protocol="axi4",
                data_width=32,
                id_width=2,
                len_width=4,
                max_outstanding=1,
                default_target="t0",
                pipes=dict(
                    packets=dict(slice="full"),
                    issue=True,
                ),
            )
        ],
        targets=[
            dict(
                name="t0",
                clock_domain="main",
                protocol="axi4",
                data_width=32,
                len_width=4,
                max_outstanding=4,
                attributes="amba",
                mappings=[dict(base="0x1000", size="0x1000")],
            ),
            dict(
                name="t1",
                clock_domain="main",
                protocol="axi4",
                data_width=32,
                len_width=4,
                max_outstanding=4,
                attributes="amba",
                mappings=[dict(base="0x8", size="0x8")],
            ),
        ],
        connectivity="all",
        output=dict(backend="verilog", language="verilog_2001"),
    )

    def check_map(mapping):
        res = storage_resources(mapping)
        assert "source/cpu/pipe/packets/write" in res, sorted(res)
        assert "source/cpu/pipe/issue" in res, sorted(res)

    def tb(mapping):
        decls, conns, seen, _ = port_wiring(mapping)
        models = "\n".join([axi_target_sv("t0", seen), axi_target_sv("t1", seen)])
        body = """
integer st, bg, cyc, w_sent, b_cnt, b2_cnt, k;
reg aw_done, a2, w2, saw_aw, saw_w, saw_b;
reg [1:0] b0_resp, b0_id, b1_resp, b1_id;

task run_one;
  input integer st_in;
  input integer bg_in;
  begin
    do_reset;
    t0_aw_stall = 1'b0;
    t0_b_hold = 1'b0;
    t0_next_bresp = 2'd0;
    t0_b_delay_cfg = 8'd0;
    t1_aw_stall = 1'b0;
    t1_b_hold = 1'b1;
    t1_next_bresp = 2'd0;
    t1_b_delay_cfg = 8'd0;
    aw_done = 1'b0;
    w_sent = 0;
    b_cnt = 0;
    b0_resp = 2'd0;
    b0_id = 2'd0;
    cyc = 0;

    while ((!aw_done || (w_sent < 3)) && (cyc < 100)) begin
      @(negedge clk);
      if (cyc == 0) begin
        t0_aw_stall = (st_in > 0);
        cpu_awid = 2'd0;
        cpu_awaddr = 32'h0;
        cpu_awlen = 4'd2;
        cpu_awsize = 3'd2;
        cpu_awburst = 2'd1;
        cpu_awvalid = 1'b1;
        cpu_wdata = 32'h3000;
        cpu_wstrb = 4'hF;
        cpu_wlast = 1'b0;
        cpu_wvalid = 1'b1;
      end else if ((w_sent == 2) && !cpu_wvalid && (cyc >= (bg_in + 2))) begin
        cpu_wdata = 32'h3002;
        cpu_wstrb = 4'hF;
        cpu_wlast = 1'b1;
        cpu_wvalid = 1'b1;
      end
      if ((st_in > 0) && (cyc == (st_in + 1)))
        t0_aw_stall = 1'b0;
      @(posedge clk);
      saw_aw = cpu_awvalid && cpu_awready;
      saw_w = cpu_wvalid && cpu_wready;
      saw_b = cpu_bvalid && cpu_bready;
      if (saw_b) begin
        check(t1_b_cnt > 0, "PREMATURE_B_DURING_ISSUE");
        if (b_cnt == 0) begin
          b0_resp = cpu_bresp;
          b0_id = cpu_bid;
        end
        b_cnt = b_cnt + 1;
      end
      cyc = cyc + 1;
      #1;
      if (saw_aw) begin
        aw_done = 1'b1;
        cpu_awvalid = 1'b0;
      end
      if (saw_w) begin
        w_sent = w_sent + 1;
        if (w_sent == 1) begin
          cpu_wdata = 32'h3001;
          cpu_wlast = 1'b0;
          cpu_wvalid = 1'b1;
        end else if (w_sent == 2) begin
          if (bg_in == 0) begin
            cpu_wdata = 32'h3002;
            cpu_wlast = 1'b1;
            cpu_wvalid = 1'b1;
          end else begin
            cpu_wvalid = 1'b0;
          end
        end else begin
          cpu_wvalid = 1'b0;
        end
      end
    end
    check(aw_done && (w_sent == 3), "W1_ISSUE_COMPLETE");
    t0_aw_stall = 1'b0;

    for (k = 0; k < 20; k = k + 1) begin
      @(posedge clk);
      if (cpu_bvalid && cpu_bready) begin
        check(t1_b_cnt > 0, "PREMATURE_B_WHILE_T1_HELD");
        if (b_cnt == 0) begin
          b0_resp = cpu_bresp;
          b0_id = cpu_bid;
        end
        b_cnt = b_cnt + 1;
      end
      #1;
    end
    check(b_cnt == 0, "NO_B_BEFORE_T1_RELEASE");

    @(negedge clk);
    t1_b_hold = 1'b0;
    for (k = 0; k < 50; k = k + 1) begin
      @(posedge clk);
      if (cpu_bvalid && cpu_bready) begin
        if (b_cnt == 0) begin
          b0_resp = cpu_bresp;
          b0_id = cpu_bid;
        end
        b_cnt = b_cnt + 1;
      end
      #1;
    end
    check(b_cnt == 1, "W1_ONE_B");
    check(b0_id == 2'd0, "W1_BID");
    check(b0_resp == 2'd3, "W1_DECERR");
    check(t0_aw_cnt == 0, "W1_NO_T0_ACCESS");
    check(t1_aw_cnt == 1, "W1_ONE_T1_ACCESS");

    // Follow-up write to t1 returning SLVERR must not be masked by any stray B.
    @(negedge clk);
    t1_next_bresp = 2'd2;
    a2 = 1'b0;
    w2 = 1'b0;
    b2_cnt = 0;
    b1_resp = 2'd0;
    b1_id = 2'd0;
    cyc = 0;
    while ((!a2 || !w2 || (b2_cnt < 1)) && (cyc < 60)) begin
      @(negedge clk);
      if (cyc == 0) begin
        cpu_awid = 2'd1;
        cpu_awaddr = 32'h8;
        cpu_awlen = 4'd0;
        cpu_awsize = 3'd2;
        cpu_awburst = 2'd1;
        cpu_awvalid = 1'b1;
        cpu_wdata = 32'h4444;
        cpu_wstrb = 4'hF;
        cpu_wlast = 1'b1;
        cpu_wvalid = 1'b1;
      end
      @(posedge clk);
      saw_aw = cpu_awvalid && cpu_awready;
      saw_w = cpu_wvalid && cpu_wready;
      saw_b = cpu_bvalid && cpu_bready;
      if (saw_b) begin
        b1_resp = cpu_bresp;
        b1_id = cpu_bid;
        b2_cnt = b2_cnt + 1;
      end
      cyc = cyc + 1;
      #1;
      if (saw_aw) begin
        a2 = 1'b1;
        cpu_awvalid = 1'b0;
      end
      if (saw_w) begin
        w2 = 1'b1;
        cpu_wvalid = 1'b0;
      end
    end
    check(b2_cnt == 1, "W2_ONE_B");
    check(b1_id == 2'd1, "W2_BID");
    check(b1_resp == 2'd2, "W2_SLVERR");
  end
endtask

task run_all;
  begin
    for (st = 0; st <= 2; st = st + 1) begin
      for (bg = 0; bg <= 2; bg = bg + 1) begin
        run_one(st, bg);
      end
    end
  end
endtask
"""
        return build_tb(mapping["module"], decls, conns, models, body, "two_target")

    return cfg, check_map, tb


def case_same_target_edges():
    """Same target for miss and mapped beats: exercises +2 (no dec), +2-1 (with dec), and 2 miss heads."""
    cfg = dict(
        schema_version=10,
        name="miss_lag_same_target",
        address_width=32,
        clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk", reset_port="reset_n")],
        initiators=[
            dict(
                name="cpu",
                clock_domain="main",
                protocol="axi4",
                data_width=32,
                id_width=2,
                len_width=4,
                max_outstanding=1,
                default_target="t0",
                pipes=dict(
                    packets=dict(slice="full"),
                    issue=True,
                ),
            )
        ],
        targets=[
            dict(
                name="t0",
                clock_domain="main",
                protocol="axi4",
                data_width=32,
                len_width=4,
                max_outstanding=4,
                attributes="amba",
                mappings=[
                    dict(base="0x0", size="0x8"),
                    dict(base="0x10", size="0x8"),
                ],
            ),
        ],
        connectivity="all",
        output=dict(backend="verilog", language="verilog_2001"),
    )

    def check_map(mapping):
        res = storage_resources(mapping)
        assert "source/cpu/pipe/packets/write" in res, sorted(res)
        assert "source/cpu/pipe/issue" in res, sorted(res)

    def tb(mapping):
        decls, conns, seen, _ = port_wiring(mapping)
        models = axi_target_sv("t0", seen)
        body = """
integer bg, dly, cyc, w_sent, b_cnt, b2_cnt, k, target_b_expect, pause_beat;
reg aw_done, a2, w2, saw_aw, saw_w, saw_b;
reg [1:0] b0_resp, b0_id, b1_resp, b1_id;

task check_followup_slverr;
  begin
    @(negedge clk);
    t0_aw_stall = 1'b0;
    t0_b_hold = 1'b0;
    t0_b_delay_cfg = 8'd0;
    t0_next_bresp = 2'd2;
    a2 = 1'b0;
    w2 = 1'b0;
    b2_cnt = 0;
    b1_resp = 2'd0;
    b1_id = 2'd0;
    cyc = 0;
    while ((!a2 || !w2 || (b2_cnt < 1)) && (cyc < 60)) begin
      @(negedge clk);
      if (cyc == 0) begin
        cpu_awid = 2'd2;
        cpu_awaddr = 32'h10;
        cpu_awlen = 4'd0;
        cpu_awsize = 3'd2;
        cpu_awburst = 2'd1;
        cpu_awvalid = 1'b1;
        cpu_wdata = 32'h7777;
        cpu_wstrb = 4'hF;
        cpu_wlast = 1'b1;
        cpu_wvalid = 1'b1;
      end
      @(posedge clk);
      saw_aw = cpu_awvalid && cpu_awready;
      saw_w = cpu_wvalid && cpu_wready;
      saw_b = cpu_bvalid && cpu_bready;
      if (saw_b) begin
        b1_resp = cpu_bresp;
        b1_id = cpu_bid;
        b2_cnt = b2_cnt + 1;
      end
      cyc = cyc + 1;
      #1;
      if (saw_aw) begin
        a2 = 1'b1;
        cpu_awvalid = 1'b0;
      end
      if (saw_w) begin
        w2 = 1'b1;
        cpu_wvalid = 1'b0;
      end
    end
    check(b2_cnt == 1, "FOLLOWUP_ONE_B");
    check(b1_id == 2'd2, "FOLLOWUP_BID");
    check(b1_resp == 2'd2, "FOLLOWUP_SLVERR");
  end
endtask

// Subtest A: 3-beat write at 0x8 (miss 0x8, 0xC + mapped 0x10) -> +2 without dec.
task run_two_inc_no_dec;
  input integer bg_in;
  begin
    do_reset;
    t0_aw_stall = 1'b0;
    t0_b_hold = 1'b1;
    t0_next_bresp = 2'd0;
    t0_b_delay_cfg = 8'd0;
    aw_done = 1'b0;
    w_sent = 0;
    b_cnt = 0;
    b0_resp = 2'd0;
    b0_id = 2'd0;
    cyc = 0;

    while ((!aw_done || (w_sent < 3)) && (cyc < 100)) begin
      @(negedge clk);
      if (cyc == 0) begin
        cpu_awid = 2'd0;
        cpu_awaddr = 32'h8;
        cpu_awlen = 4'd2;
        cpu_awsize = 3'd2;
        cpu_awburst = 2'd1;
        cpu_awvalid = 1'b1;
        cpu_wdata = 32'h5000;
        cpu_wstrb = 4'hF;
        cpu_wlast = 1'b0;
        cpu_wvalid = 1'b1;
      end else if ((w_sent == 2) && !cpu_wvalid && (cyc >= (bg_in + 2))) begin
        cpu_wdata = 32'h5002;
        cpu_wstrb = 4'hF;
        cpu_wlast = 1'b1;
        cpu_wvalid = 1'b1;
      end
      @(posedge clk);
      saw_aw = cpu_awvalid && cpu_awready;
      saw_w = cpu_wvalid && cpu_wready;
      saw_b = cpu_bvalid && cpu_bready;
      if (saw_b) begin
        check(t0_b_cnt > 0, "SAME_PREMATURE_B_NO_DEC");
        if (b_cnt == 0) begin
          b0_resp = cpu_bresp;
          b0_id = cpu_bid;
        end
        b_cnt = b_cnt + 1;
      end
      cyc = cyc + 1;
      #1;
      if (saw_aw) begin
        aw_done = 1'b1;
        cpu_awvalid = 1'b0;
      end
      if (saw_w) begin
        w_sent = w_sent + 1;
        if (w_sent == 1) begin
          cpu_wdata = 32'h5001;
          cpu_wlast = 1'b0;
          cpu_wvalid = 1'b1;
        end else if (w_sent == 2) begin
          if (bg_in == 0) begin
            cpu_wdata = 32'h5002;
            cpu_wlast = 1'b1;
            cpu_wvalid = 1'b1;
          end else begin
            cpu_wvalid = 1'b0;
          end
        end else begin
          cpu_wvalid = 1'b0;
        end
      end
    end
    for (k = 0; k < 20; k = k + 1) begin
      @(posedge clk);
      if (cpu_bvalid && cpu_bready)
        check(t0_b_cnt > 0, "SAME_PREMATURE_B_HELD");
      #1;
    end
    @(negedge clk);
    t0_b_hold = 1'b0;
    for (k = 0; k < 50; k = k + 1) begin
      @(posedge clk);
      if (cpu_bvalid && cpu_bready) begin
        if (b_cnt == 0) begin
          b0_resp = cpu_bresp;
          b0_id = cpu_bid;
        end
        b_cnt = b_cnt + 1;
      end
      #1;
    end
    check(b_cnt == 1, "SAME_NO_DEC_ONE_B");
    check(b0_resp == 2'd3, "SAME_NO_DEC_DECERR");
    check(t0_aw_cnt == 1, "SAME_NO_DEC_AW");
    check_followup_slverr;
  end
endtask

// Subtest B: 4-beat write at 0x4 (mapped 0x4 + miss 0x8, 0xC + mapped 0x10)
// -> Packet 0's B returns while Packet 1's miss_entered and Packet 2's staged collide (+2 - 1).
task run_two_inc_with_dec;
  input integer dly_in;
  input integer bg_in;
  begin
    do_reset;
    t0_aw_stall = 1'b0;
    t0_b_hold = 1'b0;
    t0_next_bresp = 2'd0;
    t0_b_delay_cfg = dly_in[7:0];
    aw_done = 1'b0;
    w_sent = 0;
    b_cnt = 0;
    b0_resp = 2'd0;
    b0_id = 2'd0;
    cyc = 0;
    pause_beat = 0;

    while ((!aw_done || (w_sent < 4)) && (cyc < 120)) begin
      @(negedge clk);
      if (cyc == 0) begin
        cpu_awid = 2'd1;
        cpu_awaddr = 32'h4;
        cpu_awlen = 4'd3;
        cpu_awsize = 3'd2;
        cpu_awburst = 2'd1;
        cpu_awvalid = 1'b1;
        cpu_wdata = 32'h6000;
        cpu_wstrb = 4'hF;
        cpu_wlast = 1'b0;
        cpu_wvalid = 1'b1;
      end else if ((w_sent == 3) && !cpu_wvalid && (cyc >= (pause_beat + bg_in))) begin
        cpu_wdata = 32'h6003;
        cpu_wstrb = 4'hF;
        cpu_wlast = 1'b1;
        cpu_wvalid = 1'b1;
      end
      // Hold the second target B (for 0x10) once the first target B (for 0x4) has been sent.
      if (t0_b_cnt >= 1)
        t0_b_hold = 1'b1;
      @(posedge clk);
      saw_aw = cpu_awvalid && cpu_awready;
      saw_w = cpu_wvalid && cpu_wready;
      saw_b = cpu_bvalid && cpu_bready;
      if (saw_b) begin
        check(t0_b_cnt >= 2, "PREMATURE_B_WITH_DEC");
        if (b_cnt == 0) begin
          b0_resp = cpu_bresp;
          b0_id = cpu_bid;
        end
        b_cnt = b_cnt + 1;
      end
      cyc = cyc + 1;
      #1;
      if (saw_aw) begin
        aw_done = 1'b1;
        cpu_awvalid = 1'b0;
      end
      if (saw_w) begin
        w_sent = w_sent + 1;
        if (w_sent == 1) begin
          cpu_wdata = 32'h6001;
          cpu_wlast = 1'b0;
          cpu_wvalid = 1'b1;
        end else if (w_sent == 2) begin
          cpu_wdata = 32'h6002;
          cpu_wlast = 1'b0;
          cpu_wvalid = 1'b1;
        end else if (w_sent == 3) begin
          pause_beat = cyc;
          if (bg_in == 0) begin
            cpu_wdata = 32'h6003;
            cpu_wlast = 1'b1;
            cpu_wvalid = 1'b1;
          end else begin
            cpu_wvalid = 1'b0;
          end
        end else begin
          cpu_wvalid = 1'b0;
        end
      end
    end
    for (k = 0; k < 25; k = k + 1) begin
      @(negedge clk);
      if (t0_b_cnt >= 1)
        t0_b_hold = 1'b1;
      @(posedge clk);
      if (cpu_bvalid && cpu_bready)
        check(t0_b_cnt >= 2, "PREMATURE_B_WITH_DEC_HELD");
      #1;
    end
    check(b_cnt == 0, "WITH_DEC_NO_B_BEFORE_RELEASE");
    @(negedge clk);
    t0_b_hold = 1'b0;
    t0_b_delay_cfg = 8'd0;
    for (k = 0; k < 60; k = k + 1) begin
      @(posedge clk);
      if (cpu_bvalid && cpu_bready) begin
        if (b_cnt == 0) begin
          b0_resp = cpu_bresp;
          b0_id = cpu_bid;
        end
        b_cnt = b_cnt + 1;
      end
      #1;
    end
    check(b_cnt == 1, "WITH_DEC_ONE_B");
    check(b0_id == 2'd1, "WITH_DEC_BID");
    check(b0_resp == 2'd3, "WITH_DEC_DECERR");
    check(t0_aw_cnt == 2, "WITH_DEC_TWO_AW");
    check_followup_slverr;
  end
endtask

// Subtest C: 6-beat write at 0x8 -> miss (0x8, 0xC) + mapped (0x10, 0x14) + miss (0x18, 0x1C)
// Exercises two multi-beat miss heads in flight across the pipes.
task run_two_miss_heads;
  input integer stall_in;
  begin
    do_reset;
    t0_aw_stall = (stall_in > 0);
    t0_b_hold = 1'b1;
    t0_next_bresp = 2'd0;
    t0_b_delay_cfg = 8'd0;
    aw_done = 1'b0;
    w_sent = 0;
    b_cnt = 0;
    b0_resp = 2'd0;
    b0_id = 2'd0;
    cyc = 0;

    while ((!aw_done || (w_sent < 6)) && (cyc < 120)) begin
      @(negedge clk);
      if (cyc == 0) begin
        cpu_awid = 2'd3;
        cpu_awaddr = 32'h8;
        cpu_awlen = 4'd5;
        cpu_awsize = 3'd2;
        cpu_awburst = 2'd1;
        cpu_awvalid = 1'b1;
        cpu_wdata = 32'h8000;
        cpu_wstrb = 4'hF;
        cpu_wlast = 1'b0;
        cpu_wvalid = 1'b1;
      end
      if ((stall_in > 0) && (cyc >= stall_in))
        t0_aw_stall = 1'b0;
      @(posedge clk);
      saw_aw = cpu_awvalid && cpu_awready;
      saw_w = cpu_wvalid && cpu_wready;
      saw_b = cpu_bvalid && cpu_bready;
      if (saw_b) begin
        check(t0_b_cnt >= 1, "PREMATURE_B_TWO_MISS");
        if (b_cnt == 0) begin
          b0_resp = cpu_bresp;
          b0_id = cpu_bid;
        end
        b_cnt = b_cnt + 1;
      end
      cyc = cyc + 1;
      #1;
      if (saw_aw) begin
        aw_done = 1'b1;
        cpu_awvalid = 1'b0;
      end
      if (saw_w) begin
        w_sent = w_sent + 1;
        if (w_sent < 6) begin
          cpu_wdata = 32'h8000 + w_sent;
          cpu_wlast = (w_sent == 5);
          cpu_wvalid = 1'b1;
        end else begin
          cpu_wvalid = 1'b0;
        end
      end
    end
    t0_aw_stall = 1'b0;
    for (k = 0; k < 20; k = k + 1) begin
      @(posedge clk);
      if (cpu_bvalid && cpu_bready)
        check(t0_b_cnt >= 1, "PREMATURE_B_TWO_MISS_HELD");
      #1;
    end
    @(negedge clk);
    t0_b_hold = 1'b0;
    for (k = 0; k < 60; k = k + 1) begin
      @(posedge clk);
      if (cpu_bvalid && cpu_bready) begin
        if (b_cnt == 0) begin
          b0_resp = cpu_bresp;
          b0_id = cpu_bid;
        end
        b_cnt = b_cnt + 1;
      end
      #1;
    end
    check(b_cnt == 1, "TWO_MISS_ONE_B");
    check(b0_id == 2'd3, "TWO_MISS_BID");
    check(b0_resp == 2'd3, "TWO_MISS_DECERR");
    check(t0_aw_cnt == 1, "TWO_MISS_ONE_AW");
    check_followup_slverr;
  end
endtask

task run_all;
  begin
    for (bg = 0; bg <= 2; bg = bg + 1)
      run_two_inc_no_dec(bg);
    for (dly = 0; dly <= 4; dly = dly + 1) begin
      for (bg = 0; bg <= 2; bg = bg + 1) begin
        run_two_inc_with_dec(dly, bg);
      end
    end
    for (dly = 0; dly <= 4; dly = dly + 1)
      run_two_miss_heads(dly);
  end
endtask
"""
        return build_tb(mapping["module"], decls, conns, models, body, "same_target")

    return cfg, check_map, tb


def case_meter_no_pipe():
    """Bandwidth shaper without packets/issue pipes: same-cycle miss departure and entry."""
    cfg = dict(
        schema_version=10,
        name="miss_lag_meter_no_pipe",
        address_width=32,
        clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk", reset_port="reset_n")],
        initiators=[
            dict(
                name="cpu",
                clock_domain="main",
                protocol="axi4",
                data_width=32,
                id_width=2,
                len_width=8,
                max_outstanding=1,
                default_target="t0",
                qos=dict(
                    shaper=dict(
                        bytes_per_1024_cycles=65535,
                        burst_bytes=65535,
                    )
                ),
            )
        ],
        targets=[
            dict(
                name="t0",
                clock_domain="main",
                protocol="axi4",
                data_width=32,
                len_width=8,
                max_outstanding=4,
                attributes="amba",
                mappings=[dict(base="0x0", size="0x1000")],
            ),
            dict(
                name="t1",
                clock_domain="main",
                protocol="axi4",
                data_width=32,
                len_width=8,
                max_outstanding=4,
                attributes="amba",
                mappings=[dict(base="0x2000", size="0x1000")],
            ),
        ],
        connectivity="all",
        output=dict(backend="verilog", language="verilog_2001"),
    )

    def check_map(mapping):
        res = storage_resources(mapping)
        assert "source/cpu/shaper" in res, sorted(res)
        assert "source/cpu/pipe/packets/write" not in res, sorted(res)
        assert "source/cpu/pipe/issue" not in res, sorted(res)

    def tb(mapping):
        decls, conns, seen, _ = port_wiring(mapping)
        models = "\n".join([axi_target_sv("t0", seen), axi_target_sv("t1", seen)])
        body = """
integer bg, cyc, w_sent, b_cnt, k;
reg aw_done, saw_aw, saw_w, saw_b;
reg [1:0] b_resp, b_id;

task issue_write;
  input [1:0] id_in;
  input [31:0] addr_in;
  input integer beats_in;
  input integer bg_in;
  input [1:0] expect_resp;
  input [8*32-1:0] label_in;
  begin
    aw_done = 1'b0;
    w_sent = 0;
    b_cnt = 0;
    b_resp = 2'd0;
    b_id = 2'd0;
    cyc = 0;

    while ((!aw_done || (w_sent < beats_in)) && (cyc < 160)) begin
      @(negedge clk);
      if (cyc == 0) begin
        cpu_awid = id_in;
        cpu_awaddr = addr_in;
        cpu_awlen = beats_in - 1;
        cpu_awsize = 3'd2;
        cpu_awburst = 2'd1;
        cpu_awvalid = 1'b1;
        cpu_wdata = 32'hA000;
        cpu_wstrb = 4'hF;
        cpu_wlast = (beats_in == 1);
        cpu_wvalid = 1'b1;
      end else if ((w_sent > 0) && (w_sent < beats_in) && !cpu_wvalid && (cyc >= (w_sent + bg_in + 1))) begin
        cpu_wdata = 32'hA000 + w_sent;
        cpu_wstrb = 4'hF;
        cpu_wlast = (w_sent == (beats_in - 1));
        cpu_wvalid = 1'b1;
      end
      @(posedge clk);
      saw_aw = cpu_awvalid && cpu_awready;
      saw_w = cpu_wvalid && cpu_wready;
      saw_b = cpu_bvalid && cpu_bready;
      if (saw_b) begin
        if (b_cnt == 0) begin
          b_resp = cpu_bresp;
          b_id = cpu_bid;
        end
        b_cnt = b_cnt + 1;
      end
      cyc = cyc + 1;
      #1;
      if (saw_aw) begin
        aw_done = 1'b1;
        cpu_awvalid = 1'b0;
      end
      if (saw_w) begin
        w_sent = w_sent + 1;
        if (w_sent < beats_in) begin
          if (bg_in == 0) begin
            cpu_wdata = 32'hA000 + w_sent;
            cpu_wlast = (w_sent == (beats_in - 1));
            cpu_wvalid = 1'b1;
          end else begin
            cpu_wvalid = 1'b0;
          end
        end else begin
          cpu_wvalid = 1'b0;
        end
      end
    end
    check(aw_done && (w_sent == beats_in), label_in);

    for (k = 0; (k < 200) && (b_cnt == 0); k = k + 1) begin
      @(posedge clk);
      if (cpu_bvalid && cpu_bready) begin
        b_resp = cpu_bresp;
        b_id = cpu_bid;
        b_cnt = b_cnt + 1;
      end
      #1;
    end
    for (k = 0; k < 20; k = k + 1) begin
      @(posedge clk);
      if (cpu_bvalid && cpu_bready)
        b_cnt = b_cnt + 1;
      #1;
    end
    check(b_cnt == 1, label_in);
    check(b_id == id_in, label_in);
    check(b_resp == expect_resp, label_in);
  end
endtask

task run_all;
  begin
    for (bg = 0; bg <= 2; bg = bg + 1) begin
      do_reset;
      t0_aw_stall = 1'b0;
      t0_b_hold = 1'b0;
      t0_next_bresp = 2'd0;
      t0_b_delay_cfg = 8'd0;
      t1_aw_stall = 1'b0;
      t1_b_hold = 1'b0;
      t1_next_bresp = 2'd2;
      t1_b_delay_cfg = 8'd0;

      // Multi-beat unmapped write leaves splitter and enters network in the same cycle.
      issue_write(2'd0, 32'h1000, 3, bg, 2'd3, "METER_MISS_1");
      check(t0_aw_cnt == 0, "METER_MISS_1_NO_T0");
      check(t1_aw_cnt == 0, "METER_MISS_1_NO_T1");

      // Second multi-beat unmapped write verifies counter returns cleanly to zero.
      issue_write(2'd1, 32'h1020, 4, bg, 2'd3, "METER_MISS_2");
      check(t0_aw_cnt == 0, "METER_MISS_2_NO_T0");
      check(t1_aw_cnt == 0, "METER_MISS_2_NO_T1");

      // Follow-up mapped writes confirm normal responses continue without stall or masking.
      issue_write(2'd2, 32'h2000, 2, bg, 2'd2, "METER_MAP_T1");
      check(t1_aw_cnt == 1, "METER_MAP_T1_AW");

      issue_write(2'd3, 32'h0, 1, bg, 2'd0, "METER_MAP_T0");
      check(t0_aw_cnt == 1, "METER_MAP_T0_AW");
    end
  end
endtask
"""
        return build_tb(mapping["module"], decls, conns, models, body, "meter_no_pipe")

    return cfg, check_map, tb


def case_backward_cdc():
    """packets: backward with switch in another clock domain: idle pass-through miss head."""
    cfg = dict(
        schema_version=10,
        name="miss_lag_backward_cdc",
        address_width=32,
        clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[
            dict(name="main", clock_port="clk", reset_port="reset_n"),
            dict(name="aux", clock_port="clk2", reset_port="reset_n"),
        ],
        initiators=[
            dict(
                name="cpu",
                clock_domain="main",
                protocol="axi4",
                data_width=32,
                id_width=2,
                len_width=4,
                max_outstanding=1,
                default_target="t0",
                pipes=dict(
                    packets=dict(slice="backward"),
                ),
            )
        ],
        targets=[
            dict(
                name="t0",
                clock_domain="main",
                protocol="axi4",
                data_width=32,
                len_width=4,
                max_outstanding=4,
                attributes="amba",
                mappings=[
                    dict(base="0x80", size="0x40"),
                    dict(base="0x200", size="0x100"),
                ],
            ),
            dict(
                name="t1",
                clock_domain="aux",
                protocol="axi4",
                data_width=32,
                len_width=4,
                max_outstanding=4,
                attributes="amba",
                mappings=[
                    dict(base="0x0", size="0x40"),
                    dict(base="0x100", size="0x80"),
                    dict(base="0x400", size="0x40"),
                ],
            ),
        ],
        connectivity="all",
        topology=dict(
            request=dict(
                nodes=[dict(name="hub", clock_domain="aux")],
                links=[],
                entries=[dict(endpoint="cpu", node="hub")],
                exits=[
                    dict(endpoint="t0", node="hub"),
                    dict(endpoint="t1", node="hub"),
                ],
            ),
            response=dict(
                nodes=[dict(name="hub", clock_domain="aux")],
                links=[],
                entries=[
                    dict(endpoint="t0", node="hub"),
                    dict(endpoint="t1", node="hub"),
                ],
                exits=[dict(endpoint="cpu", node="hub")],
            ),
        ),
        output=dict(backend="verilog", language="verilog_2001"),
    )

    def check_map(mapping):
        res = storage_resources(mapping)
        assert "source/cpu/pipe/packets/write" in res, sorted(res)
        assert "source/cpu/pipe/issue" not in res, sorted(res)
        clocks = {port["name"] for port in mapping["ports"] if port["endpoint"].startswith("domain:")}
        assert clocks == {"clk", "clk2"}, sorted(clocks)

    def tb(mapping):
        decls, conns, seen, _ = port_wiring(mapping)
        models = "\n".join([axi_target_sv("t0", seen, clk="clk"), axi_target_sv("t1", seen, clk="clk2")])
        extra_clocks = "reg clk2 = 1'b0;\nalways #3.7 clk2 = ~clk2;"
        body = """
integer bg, cyc, w_sent, b_cnt, k;
reg aw_done, saw_aw, saw_w, saw_b;
reg [1:0] b_resp, b_id;

task run_one;
  input integer bg_in;
  begin
    do_reset;
    t0_aw_stall = 1'b0;
    t0_b_hold = 1'b0;
    t0_next_bresp = 2'd0;
    t0_b_delay_cfg = 8'd0;
    t1_aw_stall = 1'b0;
    t1_b_hold = 1'b0;
    t1_next_bresp = 2'd2;
    t1_b_delay_cfg = 8'd0;

    // 1. Pure multi-beat unmapped write through idle backward slice across CDC hub.
    aw_done = 1'b0;
    w_sent = 0;
    b_cnt = 0;
    b_resp = 2'd0;
    b_id = 2'd0;
    cyc = 0;
    while ((!aw_done || (w_sent < 3)) && (cyc < 200)) begin
      @(negedge clk);
      if (cyc == 0) begin
        cpu_awid = 2'd0;
        cpu_awaddr = 32'h40;
        cpu_awlen = 4'd2;
        cpu_awsize = 3'd2;
        cpu_awburst = 2'd1;
        cpu_awvalid = 1'b1;
        cpu_wdata = 32'hB000;
        cpu_wstrb = 4'hF;
        cpu_wlast = 1'b0;
        cpu_wvalid = 1'b1;
      end else if ((w_sent > 0) && (w_sent < 3) && !cpu_wvalid && (cyc >= (w_sent + bg_in + 1))) begin
        cpu_wdata = 32'hB000 + w_sent;
        cpu_wstrb = 4'hF;
        cpu_wlast = (w_sent == 2);
        cpu_wvalid = 1'b1;
      end
      @(posedge clk);
      saw_aw = cpu_awvalid && cpu_awready;
      saw_w = cpu_wvalid && cpu_wready;
      saw_b = cpu_bvalid && cpu_bready;
      if (saw_b) begin
        if (b_cnt == 0) begin
          b_resp = cpu_bresp;
          b_id = cpu_bid;
        end
        b_cnt = b_cnt + 1;
      end
      cyc = cyc + 1;
      #1;
      if (saw_aw) begin
        aw_done = 1'b1;
        cpu_awvalid = 1'b0;
      end
      if (saw_w) begin
        w_sent = w_sent + 1;
        if (w_sent < 3) begin
          if (bg_in == 0) begin
            cpu_wdata = 32'hB000 + w_sent;
            cpu_wlast = (w_sent == 2);
            cpu_wvalid = 1'b1;
          end else begin
            cpu_wvalid = 1'b0;
          end
        end else begin
          cpu_wvalid = 1'b0;
        end
      end
    end
    check(aw_done && (w_sent == 3), "BACKWARD_CDC_MISS_ISSUE");
    for (k = 0; (k < 250) && (b_cnt == 0); k = k + 1) begin
      @(posedge clk);
      if (cpu_bvalid && cpu_bready) begin
        b_resp = cpu_bresp;
        b_id = cpu_bid;
        b_cnt = b_cnt + 1;
      end
      #1;
    end
    for (k = 0; k < 20; k = k + 1) begin
      @(posedge clk);
      if (cpu_bvalid && cpu_bready)
        b_cnt = b_cnt + 1;
      #1;
    end
    check(b_cnt == 1, "BACKWARD_CDC_MISS_ONE_B");
    check(b_id == 2'd0, "BACKWARD_CDC_MISS_BID");
    check(b_resp == 2'd3, "BACKWARD_CDC_MISS_DECERR");
    check(t0_aw_cnt == 0, "BACKWARD_CDC_MISS_NO_T0");
    check(t1_aw_cnt == 0, "BACKWARD_CDC_MISS_NO_T1");

    // 2. Cross-boundary burst: 2 miss beats (0x78, 0x7C) then 2 mapped beats to t0 (0x80, 0x84).
    @(negedge clk);
    t0_b_hold = 1'b1;
    aw_done = 1'b0;
    w_sent = 0;
    b_cnt = 0;
    b_resp = 2'd0;
    b_id = 2'd0;
    cyc = 0;
    while ((!aw_done || (w_sent < 4)) && (cyc < 200)) begin
      @(negedge clk);
      if (cyc == 0) begin
        cpu_awid = 2'd1;
        cpu_awaddr = 32'h78;
        cpu_awlen = 4'd3;
        cpu_awsize = 3'd2;
        cpu_awburst = 2'd1;
        cpu_awvalid = 1'b1;
        cpu_wdata = 32'hC000;
        cpu_wstrb = 4'hF;
        cpu_wlast = 1'b0;
        cpu_wvalid = 1'b1;
      end else if ((w_sent > 0) && (w_sent < 4) && !cpu_wvalid && (cyc >= (w_sent + bg_in + 1))) begin
        cpu_wdata = 32'hC000 + w_sent;
        cpu_wstrb = 4'hF;
        cpu_wlast = (w_sent == 3);
        cpu_wvalid = 1'b1;
      end
      @(posedge clk);
      saw_aw = cpu_awvalid && cpu_awready;
      saw_w = cpu_wvalid && cpu_wready;
      saw_b = cpu_bvalid && cpu_bready;
      if (saw_b) begin
        check(t0_b_cnt > 0, "BACKWARD_CDC_PREMATURE_B");
        if (b_cnt == 0) begin
          b_resp = cpu_bresp;
          b_id = cpu_bid;
        end
        b_cnt = b_cnt + 1;
      end
      cyc = cyc + 1;
      #1;
      if (saw_aw) begin
        aw_done = 1'b1;
        cpu_awvalid = 1'b0;
      end
      if (saw_w) begin
        w_sent = w_sent + 1;
        if (w_sent < 4) begin
          if (bg_in == 0) begin
            cpu_wdata = 32'hC000 + w_sent;
            cpu_wlast = (w_sent == 3);
            cpu_wvalid = 1'b1;
          end else begin
            cpu_wvalid = 1'b0;
          end
        end else begin
          cpu_wvalid = 1'b0;
        end
      end
    end
    check(aw_done && (w_sent == 4), "BACKWARD_CDC_CROSS_ISSUE");
    for (k = 0; k < 40; k = k + 1) begin
      @(posedge clk);
      if (cpu_bvalid && cpu_bready)
        check(t0_b_cnt > 0, "BACKWARD_CDC_PREMATURE_B_HELD");
      #1;
    end
    check(b_cnt == 0, "BACKWARD_CDC_NO_B_BEFORE_RELEASE");
    @(negedge clk);
    t0_b_hold = 1'b0;
    for (k = 0; (k < 250) && (b_cnt == 0); k = k + 1) begin
      @(posedge clk);
      if (cpu_bvalid && cpu_bready) begin
        b_resp = cpu_bresp;
        b_id = cpu_bid;
        b_cnt = b_cnt + 1;
      end
      #1;
    end
    for (k = 0; k < 20; k = k + 1) begin
      @(posedge clk);
      if (cpu_bvalid && cpu_bready)
        b_cnt = b_cnt + 1;
      #1;
    end
    check(b_cnt == 1, "BACKWARD_CDC_CROSS_ONE_B");
    check(b_id == 2'd1, "BACKWARD_CDC_CROSS_BID");
    check(b_resp == 2'd3, "BACKWARD_CDC_CROSS_DECERR");
    check(t0_aw_cnt == 1, "BACKWARD_CDC_CROSS_T0_AW");

    // 3. Follow-up mapped write across CDC to t1 in aux domain returning SLVERR.
    @(negedge clk);
    aw_done = 1'b0;
    w_sent = 0;
    b_cnt = 0;
    b_resp = 2'd0;
    b_id = 2'd0;
    cyc = 0;
    while ((!aw_done || (w_sent < 2)) && (cyc < 200)) begin
      @(negedge clk);
      if (cyc == 0) begin
        cpu_awid = 2'd2;
        cpu_awaddr = 32'h0;
        cpu_awlen = 4'd1;
        cpu_awsize = 3'd2;
        cpu_awburst = 2'd1;
        cpu_awvalid = 1'b1;
        cpu_wdata = 32'hD000;
        cpu_wstrb = 4'hF;
        cpu_wlast = 1'b0;
        cpu_wvalid = 1'b1;
      end
      @(posedge clk);
      saw_aw = cpu_awvalid && cpu_awready;
      saw_w = cpu_wvalid && cpu_wready;
      saw_b = cpu_bvalid && cpu_bready;
      if (saw_b) begin
        if (b_cnt == 0) begin
          b_resp = cpu_bresp;
          b_id = cpu_bid;
        end
        b_cnt = b_cnt + 1;
      end
      cyc = cyc + 1;
      #1;
      if (saw_aw) begin
        aw_done = 1'b1;
        cpu_awvalid = 1'b0;
      end
      if (saw_w) begin
        w_sent = w_sent + 1;
        if (w_sent < 2) begin
          cpu_wdata = 32'hD001;
          cpu_wlast = 1'b1;
          cpu_wvalid = 1'b1;
        end else begin
          cpu_wvalid = 1'b0;
        end
      end
    end
    check(aw_done && (w_sent == 2), "BACKWARD_CDC_T1_ISSUE");
    for (k = 0; (k < 250) && (b_cnt == 0); k = k + 1) begin
      @(posedge clk);
      if (cpu_bvalid && cpu_bready) begin
        b_resp = cpu_bresp;
        b_id = cpu_bid;
        b_cnt = b_cnt + 1;
      end
      #1;
    end
    for (k = 0; k < 20; k = k + 1) begin
      @(posedge clk);
      if (cpu_bvalid && cpu_bready)
        b_cnt = b_cnt + 1;
      #1;
    end
    check(b_cnt == 1, "BACKWARD_CDC_T1_ONE_B");
    check(b_id == 2'd2, "BACKWARD_CDC_T1_BID");
    check(b_resp == 2'd2, "BACKWARD_CDC_T1_SLVERR");
    check(t1_aw_cnt == 1, "BACKWARD_CDC_T1_AW");
  end
endtask

task run_all;
  begin
    for (bg = 0; bg <= 2; bg = bg + 1)
      run_one(bg);
  end
endtask
"""
        return build_tb(
            mapping["module"],
            decls,
            conns,
            models,
            body,
            "backward_cdc",
            extra_clocks=extra_clocks,
            reset_low=8,
            reset_wait=20,
        )

    return cfg, check_map, tb


def run_case(cli, work_root, label, cfg, check_map, tb_fn, engine=None, sim_config=None):
    work_root.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix=f"{label}-", dir=work_root))
    cfg_path = work / "config.yaml"
    cfg_path.write_text(json.dumps(cfg, indent=2) + "\n")
    gen = subprocess.run(
        [cli, "generate", str(cfg_path), "--out-dir", str(work / "rtl")],
        capture_output=True,
        text=True,
        timeout=120,
    )
    assert gen.returncode == 0, gen.stderr + gen.stdout
    mapping = json.loads(next((work / "rtl").glob("*.map.json")).read_text())
    check_map(mapping)
    (work / "network.v").write_text(
        generated_rtl(work / "rtl" / (mapping["module"] + ".v"))
    )
    (work / "tb.sv").write_text(tb_fn(mapping))
    res = Simulation(
        work,
        "network.v",
        engine=engine,
        config=sim_config,
        compile_timeout=240,
        run_timeout=120,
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
        ("two_target", case_two_target),
        ("same_target", case_same_target_edges),
        ("meter_no_pipe", case_meter_no_pipe),
        ("backward_cdc", case_backward_cdc),
    ]
    selected = set(args.case) if args.case else None
    ran = 0
    for label, builder in cases:
        if selected and label not in selected:
            continue
        cfg, check_map, tb_fn = builder()
        run_case(
            args.cli,
            work,
            label,
            cfg,
            check_map,
            tb_fn,
            engine=args.sim,
            sim_config=args.sim_config,
        )
        ran += 1
    assert ran > 0, f"No case matched {selected}"


if __name__ == "__main__":
    main()
