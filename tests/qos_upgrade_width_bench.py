"""An upgrade packet through a width conversion while the next request takes its place.

One AXI4 initiator with a marker reaches one target over a 32-bit network, so the
request path cuts each wide word into halves. Every round sends three reads one after another:

1. a long read that puts the byte budget above the threshold,
2. a read of one wide beat, or in the second half of the rounds a read of the last 4 bytes
   of a wide word, which takes the lower level,
3. a read of 4 bytes, which waits at the port until the second read returns.

The target answers the second read later in each round. The budget recovers meanwhile, the level
rises, and the source offers an upgrade packet for the read in flight. In some rounds the third
read reaches the source output in the cycle after the upgrade packet. Every read must complete.
The test fails if no round has that order, or if no upgrade packet has an address in the high half.

Before the rounds, one ordinary write burst checks that each word still sends both halves.
"""
import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile

from cross_hardware_sim import simulate
from sim_engine import generated_rtl

ROUNDS = 48
NAME = 'qos_upgrade_width'


def config(width):
    return {
        'schema_version': 10, 'name': NAME, 'address_width': 32,
        'reset_ports': [{'name': 'reset_n'}],
        'clock_domains': [{'name': 'main', 'clock_port': 'clk', 'reset_port': 'reset_n'}],
        'clock_gating': False,
        'transport': {'data_width': 32},
        'initiators': [dict(name='s0', clock_domain='main', protocol='axi4', data_width=width,
                            id_width=1, len_width=4, max_outstanding=1,
                            qos=dict(shaper=dict(bytes_per_1024_cycles=1024, burst_bytes=64),
                                     marker=dict(under_level=6, over_level=1,
                                                 threshold_percent=25)))],
        'targets': [dict(name='t0', clock_domain='main', protocol='axi4', data_width=width,
                         len_width=4, max_outstanding=1, attributes='amba',
                         mappings=[dict(base='0x0', size='0x10000')])],
        'connectivity': 'all',
        'output': {'backend': 'verilog', 'language': 'verilog_2001'}}


TB = '''`timescale 1ns/1ps
module tb;
reg clk = 0, reset_n = 0;
always #5 clk = ~clk;
integer cyc = 0, round = 0, upgrades = 0, replaced = 0, high = 0;
always @(posedge clk) cyc <= cyc + 1;
@DECLS@
nocloom_@NAME@ dut(
@PORTS@);
wire offered = @UPGRADE@;
wire [31:0] shown = @ADDRESS@;
reg offered_last = 0;
reg [31:0] shown_last = 0;
always @(posedge clk) begin
  offered_last <= offered;
  shown_last <= shown;
  if (offered && !offered_last) begin
    upgrades = upgrades + 1;
    if (round >= @ROUNDS@) high = high + 1;
  end
  if (offered_last && shown !== shown_last) replaced = replaced + 1;
end
// The target answers the second read of a round @FLOOR@ + round cycles after its address.
integer beats = 0, delay = 0;
reg taken = 0;
always @(negedge clk) begin
  nl_t_t0_arready = reset_n && beats == 0;
  if (nl_t_t0_rvalid && taken) begin
    beats = beats - 1;
    nl_t_t0_rvalid = 0;
  end
  if (beats != 0 && !nl_t_t0_rvalid) begin
    if (delay != 0) delay = delay - 1;
    else begin nl_t_t0_rvalid = 1; nl_t_t0_rlast = beats == 1; end
  end
end
always @(posedge clk) begin
  taken <= nl_t_t0_rvalid && nl_t_t0_rready;
  if (nl_t_t0_arvalid && nl_t_t0_arready) begin
    beats = nl_t_t0_arlen + 1;
    delay = nl_t_t0_araddr[11:8] == 1 ? @FLOOR@ + round % @ROUNDS@ : 0;
  end
end
// One write burst whose data are the addresses. The target stores it in `stored`.
reg aw_moved = 0, w_moved = 0, b_moved = 0, w_ended = 0, writing = 0;
reg [31:0] stored [0:15], at = 0, step = 0;
integer written = 0, sent = 0, lane = 0;
always @(posedge clk) begin
  aw_moved <= nl_i_s0_awvalid && nl_i_s0_awready;
  w_moved <= nl_i_s0_wvalid && nl_i_s0_wready;
  b_moved <= nl_t_t0_bvalid && nl_t_t0_bready;
  w_ended <= nl_t_t0_wvalid && nl_t_t0_wready && nl_t_t0_wlast;
  if (nl_i_s0_bvalid && nl_i_s0_bready) written = written + 1;
  if (nl_t_t0_awvalid && nl_t_t0_awready) begin
    writing = 1; at = nl_t_t0_awaddr; step = 1 << nl_t_t0_awsize; nl_t_t0_bid = nl_t_t0_awid;
  end
  if (nl_t_t0_wvalid && nl_t_t0_wready) begin
    for (lane = 0; lane < @LANES@; lane = lane + 1)
      if (nl_t_t0_wstrb[4 * lane])
        stored[(at / 4 / @LANES@ * @LANES@ + lane) % 16] = nl_t_t0_wdata[32 * lane +: 32];
    at = (at & ~(step - 1)) + step;
  end
end
always @(negedge clk) begin
  if (w_ended) begin nl_t_t0_bvalid = 1; writing = 0; end
  else if (b_moved) nl_t_t0_bvalid = 0;
  nl_t_t0_awready = reset_n && !writing;
  nl_t_t0_wready = writing;
end
integer word = 0;
task write_burst;
  integer waited;
  begin
    nl_i_s0_awaddr = 32'h400; nl_i_s0_awlen = @LONG@; nl_i_s0_awsize = @SIZE@;
    nl_i_s0_awburst = 1; nl_i_s0_awvalid = 1; nl_i_s0_wvalid = 1; nl_i_s0_wstrb = ~0;
    for (waited = 0; waited < 1000 && !written; waited = waited + 1) begin
      for (word = 0; word < @LANES@; word = word + 1)
        nl_i_s0_wdata[32 * word +: 32] = 32'h400 + 4 * (sent * @LANES@ + word);
      nl_i_s0_wlast = sent == @LONG@;
      @(negedge clk);
      if (aw_moved) nl_i_s0_awvalid = 0;
      if (w_moved) begin
        if (sent == @LONG@) nl_i_s0_wvalid = 0;
        sent = sent + 1;
      end
    end
    if (!written) $fatal(1, "ASSERT_FAIL:QOS_UPGRADE_WRITE the write did not complete");
    for (word = 0; word < 16; word = word + 1)
      if (stored[word] !== 32'h400 + 4 * word)
        $fatal(1, "ASSERT_FAIL:QOS_UPGRADE_WRITE address %h holds %h", 32'h400 + 4 * word,
               stored[word]);
  end
endtask
integer done = 0;
always @(posedge clk) if (nl_i_s0_rvalid && nl_i_s0_rready && nl_i_s0_rlast) done = done + 1;
task read(input [31:0] address, input [3:0] length, input [2:0] size);
  integer waited;
  begin
    @(negedge clk);
    nl_i_s0_araddr = address; nl_i_s0_arlen = length; nl_i_s0_arsize = size;
    nl_i_s0_arvalid = 1; waited = 0; #1;
    while (!nl_i_s0_arready) begin
      @(negedge clk); #1;
      waited = waited + 1;
      if (waited > 1000)
        $fatal(1, "ASSERT_FAIL:QOS_UPGRADE_WIDTH round %0d: read %h is not accepted", round,
               address);
    end
    @(posedge clk); #1 nl_i_s0_arvalid = 0;
  end
endtask
task finish_reads(input integer count);
  integer waited;
  begin
    waited = 0;
    while (done != count) begin
      @(negedge clk);
      waited = waited + 1;
      if (waited > 1000)
        $fatal(1, "ASSERT_FAIL:QOS_UPGRADE_WIDTH round %0d: %0d of %0d reads completed", round,
               done, count);
    end
  end
endtask
initial begin
  nl_i_s0_rready = 1; nl_i_s0_bready = 1; nl_i_s0_arburst = 1;
  repeat (10) @(negedge clk);
  reset_n = 1;
  repeat (8) @(negedge clk);
  write_burst;
  repeat (150) @(negedge clk);
  for (round = 0; round < 2 * @ROUNDS@; round = round + 1) begin
    read(32'h000, @LONG@, @SIZE@);
    finish_reads(3 * round + 1);
    if (round < @ROUNDS@) read(32'h100, 0, @SIZE@);
    else read(32'h100 + @TOP@, 0, 2);
    read(32'h200, 0, 2);
    finish_reads(3 * round + 3);
    repeat (150) @(negedge clk);
  end
  $display("COVER upgrades=%0d replaced=%0d high=%0d", upgrades, replaced, high);
  $display("CHECK_PASS qos_upgrade_width");
  $finish;
end
endmodule
'''


def bench(mapping, width):
    decls, ports = [], []
    for port in mapping['ports']:
        name, bits = port['name'], port['width']
        ports.append(f' .{name}({name})')
        if name in ('clk', 'reset_n'):
            continue
        vector = f'[{bits - 1}:0] ' if bits > 1 else ''
        decls.append(f"{'reg' if port['direction'] == 'input' else 'wire'} {vector}{name}"
                     f"{' = 0' if port['direction'] == 'input' else ''};")
    source = mapping['network']['formal']['sources']['s0']
    net = lambda key: 'dut.nl_internal_v' + source[key].removeprefix('value/')
    size = (width // 8).bit_length() - 1
    text = TB
    for key, value in dict(NAME=NAME, DECLS='\n'.join(decls), PORTS=',\n'.join(ports),
                           UPGRADE=net('request_upgrade'), ADDRESS=net('read_desc_addr'),
                           ROUNDS=ROUNDS, FLOOR=1, LANES=width // 32, TOP=width // 8 - 4, SIZE=size,
                           LONG=512 // width - 1).items():
        text = text.replace(f'@{key}@', str(value))
    return text


def run(cli, work, width):
    (work / 'config.yaml').write_text(json.dumps(config(width), indent=1) + '\n')
    gen = work / 'gen'
    subprocess.run([cli, 'generate', str(work / 'config.yaml'), '--out-dir', str(gen)],
                   check=True, capture_output=True, timeout=300)
    mapping = json.loads((gen / f'nocloom_{NAME}.map.json').read_text())
    (work / 'network.v').write_text(generated_rtl(gen / f'nocloom_{NAME}.v'))
    (work / 'tb.sv').write_text(bench(mapping, width))
    code = simulate(work, work / 'compiled')
    log = (work / 'simulation.log').read_text()
    assert code == 0 and 'CHECK_PASS qos_upgrade_width' in log, log[-3000:]
    cover = re.search(r'COVER upgrades=(\d+) replaced=(\d+) high=(\d+)', log)
    # If a change of latency leaves no such round, change FLOOR or ROUNDS.
    assert int(cover[2]) and int(cover[3]), ('no replaced or no high-half upgrade packet', cover[0])
    print(width, cover[0])


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--cli', required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--width', type=int, choices=(64, 128), required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    run(args.cli, Path(tempfile.mkdtemp(prefix='qos-upgrade-width-', dir=args.work)), args.width)


if __name__ == '__main__':
    main()
