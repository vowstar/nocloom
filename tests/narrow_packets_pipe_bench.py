"""Verify the write responses of split narrow bursts with a packets pipe and a slow target."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile

from sim_engine import Simulation, add_arguments, generated_rtl

LATENCY = 200


def limit(outstanding):
    """The first count that a counter for max_outstanding packets cannot hold."""
    return max(8, 1 << outstanding.bit_length())


# {slice: max_outstanding values}. With a boundary value, the packets of one burst that wait for
# an answer can reach a power of two: max_outstanding of them, and the slots of the pipe.
BOUNDARY = {"full": (6, 7, 14, 15, 30), "forward": (7, 15), "backward": (7,)}
# The neighbours of these values, and the same traffic without the pipe.
CONTROL = {"full": (5, 8, 13), "forward": (6, 8), "backward": (6,), "none": (7, 15)}


def configuration(label, slice_, outstanding):
    initiator = dict(name="s0", clock_domain="main", protocol="axi4", data_width=64, id_width=3,
                     len_width=8, max_outstanding=outstanding, narrow_bursts="merge_modifiable",
                     pipes=dict(packets=dict(slice=slice_)))
    if slice_ == "none":
        del initiator["pipes"]
    return dict(
        schema_version=10, name=f"packets_pipe_{label}", address_width=32,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk", reset_port="reset_n", gated=False)],
        initiators=[initiator],
        targets=[dict(name="t0", clock_domain="main", protocol="axi4", data_width=64, len_width=8,
                      max_outstanding=2 * limit(outstanding), attributes="amba",
                      mappings=[dict(base="0x0", size="0x10000")])],
        transport=dict(data_width=64), connectivity="all",
        output=dict(backend="verilog", language="verilog_2001"))


def wiring(mapping):
    declarations, connections, widths = [], [], {}
    for port in mapping["ports"]:
        kind, _, name = port["endpoint"].partition(":")
        if kind in ("domain", "reset"):
            alias = "clk" if kind == "domain" else "reset_n"
        else:
            alias = f"{name}_{port['signal']}"
            widths[alias] = port["width"]
            storage, value = ("reg", " = 0") if port["direction"] == "input" else ("wire", "")
            declarations.append(f"{storage} [{port['width'] - 1}:0] {alias}{value};")
        connections.append(f".{port['name']}({alias})")
    return declarations, connections, widths


def testbench(label, mapping, beats):
    declarations, connections, widths = wiring(mapping)
    return f"""module bench_{label}(output reg finished, output reg passed);
reg clk = 0, reset_n = 0;
always #5 clk = ~clk;
integer cycle = 0, failures = 0;
always @(posedge clk) cycle <= cycle + 1;
{chr(10).join(declarations)}
{mapping['module']} dut ({', '.join(connections)});

// The target takes each packet at once and answers it {LATENCY} cycles later, in order.
reg [7:0] memory [0:65535];
reg [31:0] address [0:1023];
reg [{widths['t0_awid'] - 1}:0] id [0:1023];
integer due [0:1023];
integer taken = 0, written = 0, answered = 0, lane;
always @(posedge clk) if (!reset_n) begin
  taken = 0; written = 0; answered = 0;
  t0_awready <= 0; t0_wready <= 0; t0_bvalid <= 0;
end else begin
  t0_awready <= 1; t0_wready <= taken > written;
  if (t0_awvalid && t0_awready) begin
    address[taken] = t0_awaddr; id[taken] = t0_awid; taken = taken + 1;
    if (t0_awlen != 0) begin
      failures = failures + 1;
      $display("ASSERT_FAIL:PACKETS_PIPE.{label}.PACKET_LENGTH cycle=%0d", cycle);
    end
  end
  if (t0_wvalid && t0_wready) begin
    for (lane = 0; lane < 8; lane = lane + 1)
      if (t0_wstrb[lane]) memory[(address[written] & 32'hfff8) + lane] = t0_wdata[lane * 8 +: 8];
    due[written] = cycle + {LATENCY}; written = written + 1;
    t0_wready <= taken > written;
  end
  if (t0_bvalid && t0_bready) begin t0_bvalid <= 0; answered = answered + 1; end
  else if (!t0_bvalid && answered < written && cycle >= due[answered]) begin
    t0_bvalid <= 1; t0_bresp <= 0; t0_bid <= id[answered];
  end
end

// The writes of one traffic case, all with the same AWID, and their responses.
reg [31:0] start [0:2];
integer beats [0:2], size [0:2], sent = 0, responses = 0, traffic = 0, waited = 0;
reg [1:0] expected;
integer k;
function [7:0] pattern(input integer at); pattern = at * 7 + 8'h35 + traffic; endfunction
always @(posedge clk) if (reset_n && s0_bvalid && s0_bready) begin
  if (responses >= sent) begin
    failures = failures + 1;
    $display("ASSERT_FAIL:PACKETS_PIPE.{label}.EXTRA_RESPONSE traffic=%0d cycle=%0d",
             traffic, cycle);
  end else begin
    expected = start[responses] < 32'h10000 ? 2'd0 : 2'd3;
    if (s0_bresp !== expected || s0_bid !== 3'd1) begin
      failures = failures + 1;
      $display("ASSERT_FAIL:PACKETS_PIPE.{label}.RESPONSE_ORDER traffic=%0d write=%0d bresp=%0d",
               traffic, responses, s0_bresp);
    end
    if (expected == 0)
      for (k = 0; k < (beats[responses] << size[responses]); k = k + 1)
        if (memory[start[responses] + k] !== pattern(start[responses] + k)) begin
          failures = failures + 1;
          $display("ASSERT_FAIL:PACKETS_PIPE.{label}.EARLY_RESPONSE traffic=%0d write=%0d byte=%0d",
                   traffic, responses, k);
          k = 1 << 20;
        end
  end
  responses = responses + 1;
end

task send(input [31:0] at, input integer count, input integer log);
  integer beat, b, a;
  begin
    start[sent] = at; beats[sent] = count; size[sent] = log; sent = sent + 1;
    @(negedge clk);
    s0_awvalid = 1; s0_awid = 1; s0_awaddr = at; s0_awlen = count - 1; s0_awsize = log;
    s0_awburst = 1; s0_awcache = 0;
    @(posedge clk); while (!s0_awready && waited < 20000) @(posedge clk);
    @(negedge clk); s0_awvalid = 0;
    for (beat = 0; beat < count; beat = beat + 1) begin
      s0_wvalid = 1; s0_wlast = beat == count - 1; s0_wstrb = 0; s0_wdata = 0;
      for (b = 0; b < (1 << log); b = b + 1) begin
        a = at + (beat << log) + b;
        s0_wstrb[a % 8] = 1; s0_wdata[(a % 8) * 8 +: 8] = pattern(a);
      end
      @(posedge clk); while (!s0_wready && waited < 20000) @(posedge clk);
      @(negedge clk);
    end
    s0_wvalid = 0;
  end
endtask
task run(input integer number, input integer count, input integer writes);
  begin
    traffic = number; reset_n = 0; sent = 0; responses = 0; waited = 0;
    for (k = 0; k < 65536; k = k + 1) memory[k] = 0;
    repeat (8) @(negedge clk);
    reset_n = 1; s0_bready = 1; s0_rready = 1;
    repeat (8) @(negedge clk);
    fork
      begin : stimulus
        send(32'h1000, count, 0);
        if (writes > 1) begin send(32'h20000, 1, 3); send(32'h2000, 1, 3); end
        while (responses < writes && waited < 20000) @(negedge clk);
      end
      while (waited < 20000 && !(sent == writes && responses >= writes && !s0_wvalid)) begin
        @(negedge clk); waited = waited + 1;
      end
    join
    if (responses < writes) begin
      failures = failures + 1;
      $display("ASSERT_FAIL:PACKETS_PIPE.{label}.NO_RESPONSE traffic=%0d responses=%0d",
               number, responses);
    end
    repeat ({3 * LATENCY}) @(negedge clk);
  end
endtask
initial begin
  finished = 0; passed = 0;
  run(1, {beats}, 1);
  run(2, {beats + 1}, 1);
  run(3, {beats + 1}, 3);
  passed = failures == 0; finished = 1;
end
endmodule
"""


def top(labels):
    count = len(labels)
    benches = "\n".join(f"bench_{label} b{k}(finished[{k}], passed[{k}]);"
                        for k, label in enumerate(labels))
    return f"""module tb;
wire [{count - 1}:0] finished, passed;
{benches}
initial begin
  wait (&finished);
  if (&passed) $display("CHECK_PASS");
  $finish;
end
initial begin #5000000; $display("ASSERT_FAIL:PACKETS_PIPE.TIMEOUT"); $finish; end
endmodule
"""


def generate(args, work, label, slice_, outstanding):
    config = work / f"{label}.yaml"
    config.write_text(json.dumps(configuration(label, slice_, outstanding)) + "\n")
    done = subprocess.run([args.cli, "generate", str(config), "--out-dir", str(work / label)],
                          capture_output=True, text=True, timeout=60)
    assert done.returncode == 0, done.stdout + done.stderr
    mapping = json.loads(next((work / label).glob("*.map.json")).read_text())
    rtl = work / label / (mapping["module"] + ".v")
    return rtl, testbench(label, mapping, limit(outstanding))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--group", choices=("boundary", "control"), required=True)
    add_arguments(parser)
    args = parser.parse_args()
    args.work = args.work.resolve()
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix=f"{args.group}-", dir=args.work))
    networks = {f"{slice_}_{outstanding}": (slice_, outstanding)
                for slice_, values in (BOUNDARY if args.group == "boundary" else CONTROL).items()
                for outstanding in values}
    parts = [generate(args, work, label, *network) for label, network in networks.items()]
    # One copy of the cell models for all networks.
    rtl = [generated_rtl(parts[0][0])] + [path.read_text() for path, _ in parts[1:]]
    (work / "network.v").write_text("\n".join(rtl))
    (work / "tb.sv").write_text("`timescale 1ns/1ps\n" + "\n".join(bench for _, bench in parts)
                                + top(list(networks)))
    result = Simulation(work, "network.v", engine=args.sim, config=args.sim_config,
                        compile_timeout=120, run_timeout=60).run()
    failed = [label for label in networks if f"PACKETS_PIPE.{label}." in result.stdout]
    assert result.returncode == 0, f"Failed: {failed}\n{result.stdout[-9000:]}"


if __name__ == "__main__":
    main()
