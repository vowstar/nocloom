"""Unmapped accesses at a default AXI target with a dispatch pipe complete in order.

A shared-path AXI4 target with pipes.dispatch enabled serves as the automatic
default target of a multi-outstanding AXI4 initiator and as the named default
target of a single-outstanding AXI4 initiator. Mapped and unmapped reads and
writes are issued back to back, including an unmapped access behind a delayed
mapped access of the same AXI ID. Every unmapped access must answer with DECERR
without reaching the target bus, never overtake an older response of the same
ID, and leave the target ready for subsequent mapped traffic. A second network
has an arrival register in front of the dispatch pipe and a target that takes
one packet at a time.
"""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile

import sim_engine

DRIVEN = {
    "t0_awready", "t0_wready", "t0_bvalid", "t0_bresp", "t0_bid",
    "t0_arready", "t0_rvalid", "t0_rdata", "t0_rresp", "t0_rlast", "t0_rid",
    "t1_awready", "t1_wready", "t1_bvalid", "t1_bresp", "t1_bid",
    "t1_arready", "t1_rvalid", "t1_rdata", "t1_rresp", "t1_rlast", "t1_rid",
}

BODY = r"""
integer cycle = 0;
integer t0_aw_count = 0, t0_w_count = 0, t0_ar_count = 0;
integer t1_aw_count = 0, t1_ar_count = 0;
reg [31:0] t0_word = 32'h1234_5678;
reg t0_aw_busy = 0, t0_w_busy = 0, t0_b_out = 0;
reg [4:0] t0_w_delay = 0;
reg t0_r_busy = 0, t0_r_out = 0;
reg [4:0] t0_r_delay = 0;
reg [7:0] t0_r_left = 0;

reg t1_aw_busy = 0, t1_w_busy = 0, t1_r_busy = 0;

always #5 clk = ~clk;

always_comb begin
  t0_awready = !t0_aw_busy && !t0_b_out;
  t0_wready = t0_w_busy && !t0_b_out;
  t0_bvalid = t0_b_out;
  t0_bresp = 2'b00;
  t0_arready = !t0_r_busy && !t0_r_out;
  t0_rvalid = t0_r_out;
  t0_rdata = t0_word;
  t0_rresp = 2'b00;
  t0_rlast = (t0_r_left == 0);

  t1_awready = !t1_aw_busy;
  t1_wready = t1_w_busy;
  t1_bresp = 2'b00;
  t1_arready = !t1_r_busy;
  t1_rdata = 32'hcafe_0001;
  t1_rresp = 2'b00;
  t1_rlast = 1'b1;
end

always @(posedge clk) begin
  if (!reset_n) begin
    t0_aw_busy <= 0;
    t0_w_busy <= 0;
    t0_b_out <= 0;
    t0_w_delay <= 0;
    t0_bid <= 0;
    t0_r_busy <= 0;
    t0_r_out <= 0;
    t0_r_delay <= 0;
    t0_r_left <= 0;
    t0_rid <= 0;
    t1_aw_busy <= 0;
    t1_w_busy <= 0;
    t1_bvalid <= 0;
    t1_bid <= 0;
    t1_r_busy <= 0;
    t1_rvalid <= 0;
    t1_rid <= 0;
  end else begin
    cycle <= cycle + 1;
    if (t0_awvalid && t0_awready) begin
      if (t0_awaddr >= 32'h0000_1000)
        $fatal(1, "CHECK_FAIL T0_UNMAPPED_AW addr=%h", t0_awaddr);
      t0_aw_count <= t0_aw_count + 1;
      t0_aw_busy <= 1;
      t0_w_busy <= 1;
      t0_bid <= t0_awid;
    end
    if (t0_wvalid && t0_wready) begin
      t0_w_count <= t0_w_count + 1;
      t0_word <= t0_wdata;
      if (t0_wlast) begin
        t0_w_busy <= 0;
        t0_w_delay <= 5'd16;
      end
    end
    if (t0_aw_busy && !t0_w_busy && !t0_b_out) begin
      if (t0_w_delay == 0) begin
        t0_aw_busy <= 0;
        t0_b_out <= 1;
      end else begin
        t0_w_delay <= t0_w_delay - 5'd1;
      end
    end
    if (t0_bvalid && t0_bready) t0_b_out <= 0;

    if (t0_arvalid && t0_arready) begin
      if (t0_araddr >= 32'h0000_1000)
        $fatal(1, "CHECK_FAIL T0_UNMAPPED_AR addr=%h", t0_araddr);
      t0_ar_count <= t0_ar_count + 1;
      t0_r_busy <= 1;
      t0_r_delay <= 5'd16;
      t0_r_left <= t0_arlen;
      t0_rid <= t0_arid;
    end
    if (t0_r_busy) begin
      if (t0_r_delay == 0) begin
        t0_r_busy <= 0;
        t0_r_out <= 1;
      end else begin
        t0_r_delay <= t0_r_delay - 5'd1;
      end
    end else if (t0_rvalid && t0_rready) begin
      if (t0_rlast) t0_r_out <= 0;
      else t0_r_left <= t0_r_left - 8'd1;
    end

    if (t1_awvalid && t1_awready) begin
      t1_aw_count <= t1_aw_count + 1;
      t1_aw_busy <= 1;
      t1_w_busy <= 1;
      t1_bid <= t1_awid;
    end
    if (t1_wvalid && t1_wready && t1_wlast) begin
      t1_w_busy <= 0;
      t1_bvalid <= 1;
    end
    if (t1_bvalid && t1_bready) begin
      t1_bvalid <= 0;
      t1_aw_busy <= 0;
    end
    if (t1_arvalid && t1_arready) begin
      t1_ar_count <= t1_ar_count + 1;
      t1_r_busy <= 1;
      t1_rvalid <= 1;
      t1_rid <= t1_arid;
    end
    if (t1_rvalid && t1_rready) begin
      t1_rvalid <= 0;
      t1_r_busy <= 0;
    end
  end
end

integer s0_b_seen = 0, s0_r_tx_seen = 0;
reg [1:0] s0_b_hist [0:3];
reg [1:0] s0_r_hist [0:3];
integer s0_r_beats [0:3];

always @(posedge clk) if (reset_n) begin
  if (s0_bvalid && s0_bready) begin
    s0_b_hist[s0_b_seen] <= s0_bresp;
    s0_b_seen <= s0_b_seen + 1;
  end
  if (s0_rvalid && s0_rready) begin
    s0_r_beats[s0_r_tx_seen] <= s0_r_beats[s0_r_tx_seen] + 1;
    if (s0_rlast) begin
      s0_r_hist[s0_r_tx_seen] <= s0_rresp;
      s0_r_tx_seen <= s0_r_tx_seen + 1;
    end
  end
end

task s0_send_write(input [1:0] id, input [31:0] addr, input [7:0] len, input [31:0] seed);
  integer b;
  begin
    @(negedge clk);
    s0_awid = id; s0_awaddr = addr; s0_awlen = len; s0_awsize = 2; s0_awburst = 1;
    s0_awvalid = 1;
    @(posedge clk); while (!s0_awready) @(posedge clk);
    @(negedge clk); s0_awvalid = 0;
    for (b = 0; b <= len; b = b + 1) begin
      s0_wdata = seed + b; s0_wstrb = 4'hf; s0_wlast = (b == len);
      s0_wvalid = 1;
      @(posedge clk); while (!s0_wready) @(posedge clk);
      @(negedge clk); s0_wvalid = 0; s0_wlast = 0;
    end
  end
endtask

task s0_send_read(input [1:0] id, input [31:0] addr, input [7:0] len);
  begin
    @(negedge clk);
    s0_arid = id; s0_araddr = addr; s0_arlen = len; s0_arsize = 2; s0_arburst = 1;
    s0_arvalid = 1;
    @(posedge clk); while (!s0_arready) @(posedge clk);
    @(negedge clk); s0_arvalid = 0;
  end
endtask

task s1_write(input [31:0] addr, input [31:0] data, input [1:0] exp_resp);
  begin
    @(negedge clk);
    s1_awid = 0; s1_awaddr = addr; s1_awlen = 0; s1_awsize = 2; s1_awburst = 1;
    s1_awvalid = 1;
    @(posedge clk); while (!s1_awready) @(posedge clk);
    @(negedge clk); s1_awvalid = 0;
    s1_wdata = data; s1_wstrb = 4'hf; s1_wlast = 1; s1_wvalid = 1;
    @(posedge clk); while (!s1_wready) @(posedge clk);
    @(negedge clk); s1_wvalid = 0; s1_wlast = 0;
    @(posedge clk); while (!s1_bvalid) @(posedge clk);
    if (s1_bresp !== exp_resp)
      $fatal(1, "CHECK_FAIL S1_BRESP got=%0d exp=%0d", s1_bresp, exp_resp);
  end
endtask

task s1_read(input [31:0] addr, input [1:0] exp_resp, input [31:0] exp_data, input check_data);
  begin
    @(negedge clk);
    s1_arid = 0; s1_araddr = addr; s1_arlen = 0; s1_arsize = 2; s1_arburst = 1;
    s1_arvalid = 1;
    @(posedge clk); while (!s1_arready) @(posedge clk);
    @(negedge clk); s1_arvalid = 0;
    @(posedge clk); while (!s1_rvalid) @(posedge clk);
    if (s1_rresp !== exp_resp || !s1_rlast || (check_data && s1_rdata !== exp_data))
      $fatal(1, "CHECK_FAIL S1_RRESP got=%0d/%h exp=%0d/%h", s1_rresp, s1_rdata, exp_resp, exp_data);
  end
endtask

integer idx;
initial begin
  for (idx = 0; idx < 4; idx = idx + 1) begin
    s0_b_hist[idx] = 0;
    s0_r_hist[idx] = 0;
    s0_r_beats[idx] = 0;
  end
  repeat (8) @(negedge clk);
  reset_n = 1;
  s0_bready = 1; s0_rready = 1;
  s1_bready = 1; s1_rready = 1;
  repeat (4) @(negedge clk);

  // 1. Slow mapped write on ID 1 followed immediately by a 2-beat unmapped write on ID 1.
  s0_send_write(2'd1, 32'h0000_0010, 8'd0, 32'ha5a5_0010);
  s0_send_write(2'd1, 32'h0000_5000, 8'd1, 32'hdead_0000);
  wait (s0_b_seen == 2);
  if (s0_b_hist[0] !== 2'b00 || s0_b_hist[1] !== 2'b11)
    $fatal(1, "CHECK_FAIL S0_WRITE_ORDER b0=%0d b1=%0d", s0_b_hist[0], s0_b_hist[1]);

  // 2. Slow mapped read on ID 2 followed immediately by a 2-beat unmapped read on ID 2.
  s0_send_read(2'd2, 32'h0000_0010, 8'd0);
  s0_send_read(2'd2, 32'h0000_6000, 8'd1);
  wait (s0_r_tx_seen == 2);
  if (s0_r_hist[0] !== 2'b00 || s0_r_beats[0] != 1 ||
      s0_r_hist[1] !== 2'b11 || s0_r_beats[1] != 2)
    $fatal(1, "CHECK_FAIL S0_READ_ORDER r0=%0d(%0d) r1=%0d(%0d)",
           s0_r_hist[0], s0_r_beats[0], s0_r_hist[1], s0_r_beats[1]);

  // 3. Single-outstanding initiator with named default_target t0 issues unmapped write and read.
  s1_write(32'h0000_7000, 32'hbeef_1111, 2'b11);
  s1_read(32'h0000_7004, 2'b11, 32'h0, 0);

  // 4. Subsequent mapped accesses through t0 from both initiators still complete cleanly.
  s0_send_read(2'd0, 32'h0000_0010, 8'd0);
  wait (s0_r_tx_seen == 3);
  if (s0_r_hist[2] !== 2'b00)
    $fatal(1, "CHECK_FAIL S0_POST_MISS_READ resp=%0d", s0_r_hist[2]);
  s1_read(32'h0000_0010, 2'b00, 32'ha5a5_0010, 1);

  repeat (4) @(negedge clk);
  if (t0_aw_count != 1 || t0_w_count != 1 || t0_ar_count != 3 ||
      t1_aw_count != 0 || t1_ar_count != 0)
    $fatal(1, "CHECK_FAIL TARGET_COUNTS t0=%0d/%0d/%0d t1=%0d/%0d",
           t0_aw_count, t0_w_count, t0_ar_count, t1_aw_count, t1_ar_count);
  $display("CHECK_PASS target_dispatch_miss cycles=%0d", cycle);
  $finish;
end

initial begin
  repeat (600) @(negedge clk);
  $fatal(1, "CHECK_FAIL CYCLE_LIMIT cycle=%0d b=%0d r=%0d", cycle, s0_b_seen, s0_r_tx_seen);
end
"""


# Network: packets in flight at the default target, its pipes.
NETWORKS = dict(dispatch=(2, dict(dispatch=True)),
                arrival=(1, dict(arrival=dict(slice="full"), dispatch=True)))


def configuration(network):
    outstanding, pipes = NETWORKS[network]
    s0 = dict(name="s0", clock_domain="main", protocol="axi4", data_width=32, id_width=2,
              len_width=8, max_outstanding=4)
    s1 = dict(name="s1", clock_domain="main", protocol="axi4", data_width=32, id_width=2,
              len_width=8, max_outstanding=1, default_target="t0")
    t0 = dict(name="t0", clock_domain="main", protocol="axi4", data_width=32, id_width=4,
              len_width=8, max_outstanding=outstanding, attributes="amba",
              pipes=pipes, mappings=[dict(base="0x0", size="0x1000")])
    t1 = dict(name="t1", clock_domain="main", protocol="axi4", data_width=32, id_width=4,
              len_width=8, max_outstanding=2, attributes="amba",
              mappings=[dict(base="0x1000", size="0x1000")])
    return dict(schema_version=10, name="target_dispatch_miss", clock_gating=False,
                read_write="shared", address_width=32, reset_ports=[dict(name="reset_n")],
                clock_domains=[dict(name="main", clock_port="clk", reset_port="reset_n")],
                initiators=[s0, s1], targets=[t0, t1], connectivity="all",
                output=dict(backend="verilog", language="verilog_2001"))


def bench(mapping):
    declarations, connections = [], []
    for port in mapping["ports"]:
        name, width = port["name"], port["width"]
        alias = (name.replace("nl_i_s0_", "s0_").replace("nl_i_s1_", "s1_")
                 .replace("nl_t_t0_", "t0_").replace("nl_t_t1_", "t1_"))
        connections.append(f".{name}({alias})")
        incoming = port["direction"] == "input"
        declarations.append(f"{'reg' if incoming else 'wire'} [{width - 1}:0] {alias}"
                            + ("=0;" if incoming and alias not in DRIVEN else ";"))
    return ("`timescale 1ns/1ps\nmodule tb;\n" + "\n".join(declarations)
            + f"\nnocloom_target_dispatch_miss dut({','.join(connections)});\n"
            + BODY + "\nendmodule\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    sim_engine.add_arguments(parser)
    parser.add_argument("--network", choices=NETWORKS, default="dispatch")
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="dispatch-miss-", dir=args.work)).resolve()
    config = work / "input.yaml"
    config.write_text(json.dumps(configuration(args.network)))
    generated = work / "generated"
    subprocess.run([str(args.cli.resolve()), "generate", str(config), "--out-dir", str(generated)],
                   check=True, timeout=60)
    mapping = json.loads((generated / "nocloom_target_dispatch_miss.map.json").read_text())
    (work / "network.v").write_text(
        sim_engine.generated_rtl(generated / "nocloom_target_dispatch_miss.v"))
    (work / "tb.sv").write_text(bench(mapping))
    simulation = sim_engine.Simulation(work, "network.v", engine=args.sim, config=args.sim_config,
                                       compile_timeout=60, run_timeout=60, success=("CHECK_PASS",))
    result = simulation.run()
    print(result.stdout, end="", flush=True)
    return 1 if result.returncode else 0


if __name__ == "__main__":
    raise SystemExit(main())
