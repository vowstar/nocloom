"""Check the arrival order at AXI4-Lite and pipelined Wishbone targets when the packet table and
the response stage are both full."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile

from sim_engine import Simulation, add_arguments, generated_rtl

PROBE = 150
RELEASE = 300
END = 700
WRITE_MARK = 0xFBADDEAD


def pattern(address):
    return 0x5A000000 | address


# {network: (target kind, max_outstanding)}. A filler writes N times with BREADY low, so the
# target's packet table and its response stage fill. At max_outstanding + 1 = 8 or 16 the
# packets of one direction reach a power of two. The N values cover the B responses that the
# response path can hold past the target.
BOUNDARY = {
    "lite_7": ("lite", 7, False), "lite_15": ("lite", 15, False),
    "wb_7": ("wb", 7, False), "lite_7_sep": ("lite", 7, True),
}
# The neighbours of these values, with the same traffic.
CONTROL = {
    "lite_6": ("lite", 6, False), "lite_8": ("lite", 8, False),
    "wb_8": ("wb", 8, False), "lite_8_sep": ("lite", 8, True),
}
SPREAD = 4


def configuration(label, kind, outstanding, separate=False):
    def axi(name, capacity):
        return dict(name=name, clock_domain="main", protocol="axi4", data_width=32, id_width=2,
                    len_width=8, max_outstanding=capacity)
    target = dict(name="t0", clock_domain="main", data_width=32, max_outstanding=outstanding,
                  mappings=[dict(base="0x0", size="0x1000")])
    if kind == "lite":
        target.update(protocol="axi4_lite", attributes="amba")
    else:
        target.update(protocol="wishbone", cycles="pipelined", address_unit="byte")
    config = dict(
        schema_version=10, name=f"lite_count_{label}", address_width=32,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk", reset_port="reset_n", gated=False)],
        initiators=[axi("s0", 32), axi("s1", 4)], targets=[target],
        transport=dict(data_width=32), connectivity="all",
        output=dict(backend="verilog", language="verilog_2001"))
    if separate:
        config["read_write"] = "separate"
    return config


def wiring(mapping):
    declarations, connections = [], []
    for port in mapping["ports"]:
        kind, _, name = port["endpoint"].partition(":")
        if kind in ("domain", "reset"):
            alias = "clk" if kind == "domain" else "reset_n"
        else:
            alias = f"{name}_{port['signal']}"
            storage, value = ("reg", " = 0") if port["direction"] == "input" else ("wire", "")
            declarations.append(f"{storage} [{port['width'] - 1}:0] {alias}{value};")
        connections.append(f".{port['name']}({alias})")
    return declarations, connections


LITE_TARGET = """
// The target takes every request at once and answers in order. A request of one direction must
// not reach it while a request of the other direction waits for its response.
reg [31:0] raddr [0:63];
integer aw_n = 0, w_n = 0, b_n = 0, ar_n = 0, r_n = 0;
always @(posedge clk) if (!reset_n) begin
  t0_awready <= 0; t0_wready <= 0; t0_arready <= 0; t0_bvalid <= 0; t0_rvalid <= 0;
end else begin
  t0_awready <= 1; t0_wready <= 1; t0_arready <= 1;
  if (t0_awvalid && t0_awready) begin
    if (ar_n != r_n) begin
      failures = failures + 1;
      $display("ASSERT_FAIL:LITE_COUNT.{label}.DIRECTION write at cycle %0d, %0d reads open",
               cycle, ar_n - r_n);
    end
    aw_n = aw_n + 1;
  end
  if (t0_wvalid && t0_wready) w_n = w_n + 1;
  if (t0_arvalid && t0_arready) begin
    if (aw_n != b_n) begin
      failures = failures + 1;
      $display("ASSERT_FAIL:LITE_COUNT.{label}.DIRECTION read at cycle %0d, %0d writes open",
               cycle, aw_n - b_n);
    end
    raddr[ar_n % 64] = t0_araddr; ar_n = ar_n + 1;
  end
  if (t0_bvalid && t0_bready) begin t0_bvalid <= 0; b_n = b_n + 1; end
  else if (!t0_bvalid && b_n < aw_n && b_n < w_n) begin t0_bvalid <= 1; t0_bresp <= 0; end
  if (t0_rvalid && t0_rready) begin t0_rvalid <= 0; r_n = r_n + 1; end
  else if (!t0_rvalid && r_n < ar_n) begin
    t0_rvalid <= 1; t0_rresp <= 0; t0_rdata <= 32'h5a000000 | raddr[r_n % 64][11:0];
  end
end
wire [31:0] target_writes = aw_n;
"""

WB_TARGET = """
// The target takes every request at once and acknowledges it in order one cycle later. A request
// of one direction must not reach it while a request of the other direction waits for ACK. A
// write ACK carries a marker on DAT_I that no read may return.
reg queued_write [0:63];
reg [31:0] queued_address [0:63];
integer pushed = 0, popped = 0, writes_open = 0, reads_open = 0, accepted = 0;
always @(posedge clk) if (!reset_n) begin
  t0_ack <= 0; t0_err <= 0; t0_stall <= 0;
end else begin
  if (t0_ack) begin
    if (queued_write[(popped - 1) % 64]) writes_open = writes_open - 1;
    else reads_open = reads_open - 1;
  end
  t0_ack <= 0;
  if (pushed != popped) begin
    t0_ack <= 1;
    t0_dat_r <= queued_write[popped % 64] ? 32'h{mark:08x}
                                         : 32'h5a000000 | queued_address[popped % 64][11:0];
    popped = popped + 1;
  end
  if (t0_cyc && t0_stb && !t0_stall) begin
    if (t0_we ? reads_open : writes_open) begin
      failures = failures + 1;
      $display("ASSERT_FAIL:LITE_COUNT.{label}.DIRECTION we=%0d at cycle %0d", t0_we, cycle);
    end
    queued_write[pushed % 64] = t0_we; queued_address[pushed % 64] = t0_adr;
    pushed = pushed + 1;
    if (t0_we) begin writes_open = writes_open + 1; accepted = accepted + 1; end
    else reads_open = reads_open + 1;
  end
end
wire [31:0] target_writes = accepted;
"""


def testbench(label, mapping, kind, outstanding, count):
    declarations, connections = wiring(mapping)
    target = (LITE_TARGET if kind == "lite" else WB_TARGET).replace("{label}", label).replace(
        "{mark:08x}", f"{WRITE_MARK:08x}")
    return f"""module bench_{label}(output reg finished, output reg passed, output reg covered);
reg clk = 0, reset_n = 0;
always #5 clk = ~clk;
integer cycle = 0, failures = 0;
always @(posedge clk) cycle <= cycle + 1;
{chr(10).join(declarations)}
{mapping['module']} dut ({', '.join(connections)});
{target}
// s0 writes {count} times and takes no B until cycle {RELEASE}. s1 reads at cycle {PROBE}.
integer bs = 0, rs = 0, i;
always @(posedge clk) if (reset_n) begin
  if (s0_bvalid && s0_bready) begin
    if (s0_bresp !== 0) begin
      failures = failures + 1;
      $display("ASSERT_FAIL:LITE_COUNT.{label}.WRITE_RESPONSE bresp=%0d", s0_bresp);
    end
    bs = bs + 1;
  end
  if (s1_rvalid && s1_rready) begin
    if (s1_rdata !== 32'h5a000400 || s1_rresp !== 0) begin
      failures = failures + 1;
      $display("ASSERT_FAIL:LITE_COUNT.{label}.READ_DATA data=%h rresp=%0d", s1_rdata, s1_rresp);
    end
    rs = rs + 1;
  end
end
initial begin
  finished = 0; passed = 0; covered = 0;
  s0_bready = 0; s1_rready = 1;
  repeat (8) @(negedge clk);
  reset_n = 1;
  repeat (4) @(negedge clk);
  fork
    for (i = 0; i < {count}; i = i + 1) begin
      s0_awvalid = 1; s0_awaddr = 32'h100 + 4 * i; s0_awlen = 0; s0_awsize = 2; s0_awburst = 1;
      s0_wvalid = 1; s0_wdata = 32'h6b000000 + i; s0_wstrb = 4'hf; s0_wlast = 1;
      @(posedge clk);
      while (s0_awvalid || s0_wvalid) begin
        if (s0_awready) s0_awvalid <= 0;
        if (s0_wready) s0_wvalid <= 0;
        @(posedge clk);
      end
      @(negedge clk);
    end
    begin
      while (cycle < {PROBE}) @(negedge clk);
      s1_arvalid = 1; s1_araddr = 32'h400; s1_arlen = 0; s1_arsize = 2; s1_arburst = 1;
      @(posedge clk); while (!s1_arready) @(posedge clk);
      covered = target_writes >= {outstanding + 1};
      @(negedge clk); s1_arvalid = 0;
    end
    begin
      while (cycle < {RELEASE}) @(negedge clk);
      s0_bready = 1;
    end
  join
  while (cycle < {END}) @(negedge clk);
  if (bs != {count} || rs != 1) begin
    failures = failures + 1;
    $display("ASSERT_FAIL:LITE_COUNT.{label}.NO_RESPONSE writes=%0d reads=%0d", bs, rs);
  end
  passed = failures == 0; finished = 1;
end
endmodule
"""


def top(labels):
    count = len(labels)
    benches = "\n".join(f"bench_{label} b{k}(finished[{k}], passed[{k}], covered[{k}]);"
                        for k, label in enumerate(labels))
    reports = "\n".join(f'  if (covered[{k}]) $display("LITE_COUNT_COVER {label}");'
                        for k, label in enumerate(labels))
    return f"""module tb;
wire [{count - 1}:0] finished, passed, covered;
{benches}
initial begin
  wait (&finished);
{reports}
  if (&passed) $display("CHECK_PASS");
  $finish;
end
initial begin #1000000; $display("ASSERT_FAIL:LITE_COUNT.TIMEOUT"); $finish; end
endmodule
"""


def generate(args, work, label, kind, outstanding, separate, count):
    config = work / f"{label}.yaml"
    config.write_text(json.dumps(configuration(label, kind, outstanding, separate)) + "\n")
    done = subprocess.run([args.cli, "generate", str(config), "--out-dir", str(work / label)],
                          capture_output=True, text=True, timeout=60)
    assert done.returncode == 0, done.stdout + done.stderr
    mapping = json.loads(next((work / label).glob("*.map.json")).read_text())
    rtl = work / label / (mapping["module"] + ".v")
    return rtl, testbench(label, mapping, kind, outstanding, count)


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
    networks = {f"{name}_n{count}": (name, kind, outstanding, separate, count)
                for name, (kind, outstanding, separate) in (BOUNDARY if args.group == "boundary"
                                                            else CONTROL).items()
                for count in range(outstanding + 1, outstanding + 1 + SPREAD)}
    parts = [generate(args, work, label, *network[1:]) for label, network in networks.items()]
    # One copy of the cell models for all networks.
    rtl = [generated_rtl(parts[0][0])] + [path.read_text() for path, _ in parts[1:]]
    (work / "network.v").write_text("\n".join(rtl))
    (work / "tb.sv").write_text("`timescale 1ns/1ps\n" + "\n".join(bench for _, bench in parts)
                                + top(list(networks)))
    result = Simulation(work, "network.v", engine=args.sim, config=args.sim_config,
                        compile_timeout=180, run_timeout=120).run()
    failed = sorted({label for label in networks if f"LITE_COUNT.{label}." in result.stdout})
    assert result.returncode == 0, f"Failed: {failed}\n{result.stdout[-9000:]}"
    # Every network must fill its target: the probe read meets max_outstanding + 1 writes at
    # least once across the N values.
    for name in {network[0] for network in networks.values()}:
        assert any(f"LITE_COUNT_COVER {label}" in result.stdout
                   for label, network in networks.items() if network[0] == name), \
            f"ASSERT_FAIL:LITE_COUNT.{name}.COVER\n{result.stdout[-9000:]}"


if __name__ == "__main__":
    main()
