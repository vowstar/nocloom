"""An upgrade packet keeps the route class of its request while the next request replaces it.

Initiator s0 has two route classes and a marker. Class `left` reaches the targets through node b and
class `right` through node c. Initiator s1 shares the path through b. In each round:

1. s0 reads 64 bytes and then 4 bytes with the ID of class `left`. Target t0 withholds the second
   response.
2. s1 sends some reads to target t1, which accepts none, so the path through b fills up. The count
   of reads differs in each round.
3. The byte budget of s0 recovers, so s0 offers an upgrade packet for its second read.
4. s0 sends a read with the ID of class `right` while the upgrade packet waits.
5. Both targets go on, and s1 sends one more read.

Every request must complete. The test fails if no round replaces a waiting upgrade packet.

Two more rounds hold two reads in flight, first from two classes to t0, then from one class to t0
and t1. s0 must send one upgrade packet for each path in use, which is two.

The other shapes change this:

- `packets` and `issue` add that endpoint pipe to s0.
- `unreachable` sends the read of step 4 with a third class, which reaches only target t1.
- `common` sends both classes of s0 through b. Packets then carry no route class, and two classes
  to t0 use one path. `common_packets` also adds the `packets` pipe.
- `wide` gives s1 four classes, so the route class field is wider than s0 needs.
- `single` gives s0 `max_outstanding` 1 and sends step 4 as a write with the third class. The
  upgrade packets of the next round follow that write. The test fails if none does.
"""
import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile

from cross_hardware_sim import simulate
from sim_engine import generated_rtl

ROUNDS = 12
NAME = 'qos_upgrade_class'
SHAPES = ('plain', 'packets', 'issue', 'single', 'unreachable', 'common', 'common_packets', 'wide')
NEXT = dict(single="write0(32'h10300, 2)", unreachable="read0(32'h10300, 0, 2)")


def config(shape='plain'):
    def route(target, path, side, source='s0'):
        entry = dict(initiator=source, target=target, request=['a', side, 'd'],
                     response=['w', 'x', 'z'])
        return dict(entry, source_path=path) if path else entry

    def links(first, middle, last):
        return [{'from': x, 'to': y, 'pipeline': dict(slice='full')}
                for m in middle for x, y in ((first, m), (m, last))]

    common = shape.startswith('common')
    third = shape in ('single', 'unreachable')
    pairs = [(t, p) for t in ('t0', 't1') for p in range(2)] + [('t1', 2)] * third
    s0 = dict(max_outstanding=1 if shape == 'single' else 2)
    if shape == 'issue':
        s0['pipes'] = dict(issue=True)
    elif shape.endswith('packets'):
        s0['pipes'] = dict(packets=dict(slice='full'))
    s1 = dict(id_width=1)
    if shape == 'wide':
        s1 = dict(id_width=2, route_classes=['k0', 'k1', 'k2', 'k3'], default_class='k0',
                  id_ranges=[{'first': k, 'last': k, 'class': f'k{k}'} for k in range(1, 4)])
    sides = 'b' if common else 'bc'
    face = dict(clock_domain='main', protocol='axi4', data_width=32)
    return {
        'schema_version': 10, 'name': NAME, 'address_width': 32,
        'reset_ports': [{'name': 'reset_n'}],
        'clock_domains': [{'name': 'main', 'clock_port': 'clk', 'reset_port': 'reset_n'}],
        'clock_gating': False,
        'initiators': [
            dict(face, **s0, name='s0', id_width=2, len_width=4,
                 route_classes=['left', 'right'] + ['third'] * third, default_class='left',
                 id_ranges=[dict([('first', 1), ('last', 1), ('class', 'right')])] +
                           [dict([('first', 2), ('last', 2), ('class', 'third')])] * third,
                 qos=dict(shaper=dict(bytes_per_1024_cycles=1024, burst_bytes=64),
                          marker=dict(under_level=6, over_level=1, threshold_percent=25))),
            dict(face, **s1, name='s1', len_width=4, max_outstanding=16)],
        'targets': [dict(face, name=f't{i}', len_width=4, max_outstanding=16, attributes='amba',
                         mappings=[dict(base=hex(i << 16), size='0x10000')]) for i in range(2)],
        'connectivity': {'s0': [dict(target=t, source_path=p) for t, p in pairs],
                         's1': ['t0', 't1']},
        'topology': {
            'request': {'nodes': [{'name': n} for n in 'a' + sides + 'd'],
                        'links': links('a', sides, 'd'),
                        'entries': [dict(endpoint=s, node='a') for s in ('s0', 's1')],
                        'exits': [dict(endpoint=t, node='d') for t in ('t0', 't1')]},
            'response': {'nodes': [{'name': n} for n in 'wxz'], 'links': links('w', 'x', 'z'),
                         'entries': [dict(endpoint=t, node='w') for t in ('t0', 't1')],
                         'exits': [dict(endpoint=s, node='z') for s in ('s0', 's1')]},
            'routes': [route(t, p, 'b' if common else 'bcc'[p]) for t, p in pairs] +
                      [route(t, p, 'b', 's1') for t in ('t0', 't1')
                       for p in range(4 if shape == 'wide' else 1)]},
        'output': {'backend': 'verilog', 'language': 'verilog_2001'}}


TB = '''`timescale 1ns/1ps
module tb;
reg clk = 0, reset_n = 0;
always #5 clk = ~clk;
integer round = 0, sent = 0, replaced = 0, beside_write = 0;
@DECLS@
nocloom_@NAME@ dut(
@PORTS@);
wire waits = @VALID@ && @UPGRADE@ && !@READY@;
wire [32:0] shown = {@WRITE@, @ADDRESS@};
reg waited = 0;
reg [32:0] shown_last = 0;
always @(posedge clk) begin
  waited <= waits;
  shown_last <= shown;
  if (waited && waits && shown !== shown_last) replaced = replaced + 1;
  if (@VALID@ && @UPGRADE@ && @READY@) sent = sent + 1;
  if (@VALID@ && @UPGRADE@ && @WRITE@) beside_write = beside_write + 1;
end
reg hold = 0, mute = 0;
@TARGETS@
integer done0 = 0, done1 = 0;
always @(posedge clk) begin
  if (nl_i_s0_rvalid && nl_i_s0_rready && nl_i_s0_rlast) done0 = done0 + 1;
  if (nl_i_s0_bvalid && nl_i_s0_bready) done0 = done0 + 1;
  if (nl_i_s1_rvalid && nl_i_s1_rready && nl_i_s1_rlast) done1 = done1 + 1;
end
integer sent1 = 0, wanted1 = 0;
reg moved1 = 0;
always @(posedge clk) moved1 <= nl_i_s1_arvalid && nl_i_s1_arready;
always @(negedge clk) if (reset_n) begin
  if (moved1) sent1 = sent1 + 1;
  nl_i_s1_arvalid = sent1 < wanted1;
end
task read0(input [31:0] address, input [3:0] length, input [1:0] id);
  integer waited0;
  begin
    @(negedge clk);
    nl_i_s0_araddr = address; nl_i_s0_arlen = length; nl_i_s0_arid = id;
    nl_i_s0_arvalid = 1; waited0 = 0; #1;
    while (!nl_i_s0_arready) begin
      @(negedge clk); #1;
      waited0 = waited0 + 1;
      if (waited0 > 1000)
        $fatal(1, "ASSERT_FAIL:QOS_UPGRADE_CLASS round %0d: s0 read %h is not accepted", round,
               address);
    end
    @(posedge clk); #1 nl_i_s0_arvalid = 0;
  end
endtask
reg aw_moved = 0, w_moved = 0;
always @(posedge clk) begin
  aw_moved <= nl_i_s0_awvalid && nl_i_s0_awready;
  w_moved <= nl_i_s0_wvalid && nl_i_s0_wready;
end
always @(negedge clk) begin
  if (aw_moved) nl_i_s0_awvalid = 0;
  if (w_moved) nl_i_s0_wvalid = 0;
end
// Offers one write of a word and does not wait for it.
task write0(input [31:0] address, input [1:0] id);
  begin
    @(negedge clk); #1;
    nl_i_s0_awaddr = address; nl_i_s0_awid = id; nl_i_s0_awvalid = 1; nl_i_s0_wvalid = 1;
  end
endtask
task finish_requests;
  integer cycles;
  begin
    cycles = 0;
    while (done0 != 3 * round + 3 || done1 != wanted1) begin
      @(negedge clk);
      cycles = cycles + 1;
      if (cycles > 1000)
        $fatal(1, "ASSERT_FAIL:QOS_UPGRADE_CLASS round %0d: %0d of %0d for s0, %0d of %0d for s1",
               round, done0, 3 * round + 3, done1, wanted1);
    end
  end
endtask
initial begin
  nl_i_s0_rready = 1; nl_i_s0_bready = 1; nl_i_s0_arburst = 1; nl_i_s0_arsize = 2;
  nl_i_s0_awburst = 1; nl_i_s0_awsize = 2; nl_i_s0_wstrb = 15; nl_i_s0_wlast = 1;
  nl_i_s1_rready = 1; nl_i_s1_bready = 1; nl_i_s1_arburst = 1; nl_i_s1_arsize = 2;
  nl_i_s1_araddr = 32'h10000;
  repeat (10) @(negedge clk);
  reset_n = 1;
  repeat (8) @(negedge clk);
  for (round = 0; round < @ROUNDS@; round = round + 1) begin
    read0(32'h100, 15, 0);
    while (done0 != 3 * round + 1) @(negedge clk);
    hold = 1;
    read0(32'h200, 0, 0);
    repeat (12) @(negedge clk);
    wanted1 = wanted1 + round;
    repeat (150) @(negedge clk);
    fork
      @NEXT@;
      begin
        repeat (30) @(negedge clk);
        hold = 0;
      end
    join
    wanted1 = wanted1 + 1;
    finish_requests;
    repeat (150) @(negedge clk);
  end
  // With `mute` the targets accept reads and do not answer them.
  for (round = @ROUNDS@; round < @LAST@; round = round + 1) begin
    read0(32'h100, 15, 0);
    while (done0 != 3 * round + 1) @(negedge clk);
    mute = 1; sent = 0;
    read0(32'h200, 0, 0);
    if (round == @ROUNDS@) read0(32'h300, 0, 1);
    else read0(32'h10300, 0, 3);
    repeat (150) @(negedge clk);
    if (sent != (round == @ROUNDS@ ? @PATHS@ : 2))
      $fatal(1, "ASSERT_FAIL:QOS_UPGRADE_PATHS round %0d: %0d upgrade packets", round, sent);
    mute = 0;
    finish_requests;
    repeat (150) @(negedge clk);
  end
  $display("COVER replaced=%0d beside_write=%0d", replaced, beside_write);
  $display("CHECK_PASS qos_upgrade_class");
  $finish;
end
endmodule
'''
# Target k answers its reads in order and a write at once. While hold is set, t0 keeps its
# read answers and t1 its read addresses.
TARGET = '''reg [7:0] len@K@ [0:63];
reg [ID@K@ - 1:0] id@K@ [0:63];
reg b_moved@K@ = 0, w_ended@K@ = 0;
reg [15:0] b_id@K@ = 0;
integer head@K@ = 0, tail@K@ = 0, beat@K@ = 0;
reg taken@K@ = 0;
always @(posedge clk) begin
  taken@K@ <= nl_t_t@K@_rvalid && nl_t_t@K@_rready;
  b_moved@K@ <= nl_t_t@K@_bvalid && nl_t_t@K@_bready;
  w_ended@K@ <= nl_t_t@K@_wvalid && nl_t_t@K@_wready && nl_t_t@K@_wlast;
  if (nl_t_t@K@_awvalid && nl_t_t@K@_awready) b_id@K@ <= nl_t_t@K@_awid;
  if (nl_t_t@K@_arvalid && nl_t_t@K@_arready) begin
    len@K@[tail@K@ % 64] = nl_t_t@K@_arlen;
    id@K@[tail@K@ % 64] = nl_t_t@K@_arid;
    tail@K@ = tail@K@ + 1;
  end
end
always @(negedge clk) begin
  nl_t_t@K@_awready = reset_n;
  nl_t_t@K@_wready = reset_n;
  if (b_moved@K@) nl_t_t@K@_bvalid = 0;
  if (w_ended@K@) begin nl_t_t@K@_bvalid = 1; nl_t_t@K@_bid = b_id@K@; end
  nl_t_t@K@_arready = reset_n && !(@K@ == 1 && hold);
  if (taken@K@) begin
    if (nl_t_t@K@_rlast) begin head@K@ = head@K@ + 1; beat@K@ = 0; end
    else beat@K@ = beat@K@ + 1;
    nl_t_t@K@_rvalid = 0;
  end
  if (!nl_t_t@K@_rvalid && head@K@ != tail@K@ && !(@K@ == 0 && hold) && !mute) begin
    nl_t_t@K@_rvalid = 1;
    nl_t_t@K@_rid = id@K@[head@K@ % 64];
    nl_t_t@K@_rlast = beat@K@ == len@K@[head@K@ % 64];
  end
end
'''


def bench(mapping, shape='plain'):
    decls, ports, widths = [], [], {}
    for port in mapping['ports']:
        name, bits = port['name'], port['width']
        widths[name] = bits
        ports.append(f' .{name}({name})')
        if name in ('clk', 'reset_n'):
            continue
        vector = f'[{bits - 1}:0] ' if bits > 1 else ''
        decls.append(f"{'reg' if port['direction'] == 'input' else 'wire'} {vector}{name}"
                     f"{' = 0' if port['direction'] == 'input' else ''};")
    source = mapping['network']['formal']['sources']['s0']
    net = lambda key: 'dut.nl_internal_v' + source[key].removeprefix('value/')
    targets = ''.join(TARGET.replace('[ID@K@ - 1:0]', f"[{widths[f'nl_t_t{k}_arid'] - 1}:0]")
                      .replace('@K@', str(k)) for k in range(2))
    text = TB
    for key, value in dict(NAME=NAME, DECLS='\n'.join(decls), PORTS=',\n'.join(ports),
                           TARGETS=targets, VALID=net('request_valid'),
                           READY=net('request_ready'), UPGRADE=net('request_upgrade'),
                           ADDRESS=net('read_desc_addr'), ROUNDS=ROUNDS,
                           LAST=ROUNDS if shape == 'single' else ROUNDS + 2,
                           PATHS=1 if shape.startswith('common') else 2,
                           WRITE=net('request_write'),
                           NEXT=NEXT.get(shape, "read0(32'h300, 0, 1)")).items():
        text = text.replace(f'@{key}@', str(value))
    return text


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--cli', required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--shape', choices=SHAPES, required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='qos-upgrade-class-', dir=args.work))
    (work / 'config.yaml').write_text(json.dumps(config(args.shape), indent=1) + '\n')
    gen = work / 'gen'
    subprocess.run([args.cli, 'generate', str(work / 'config.yaml'), '--out-dir', str(gen)],
                   check=True, capture_output=True, timeout=300)
    mapping = json.loads((gen / f'nocloom_{NAME}.map.json').read_text())
    (work / 'network.v').write_text(generated_rtl(gen / f'nocloom_{NAME}.v'))
    (work / 'tb.sv').write_text(bench(mapping, args.shape))
    code = simulate(work, work / 'compiled')
    log = (work / 'simulation.log').read_text()
    assert code == 0 and 'CHECK_PASS qos_upgrade_class' in log, log[-3000:]
    cover = re.search(r'COVER replaced=(\d+) beside_write=(\d+)', log)
    # If a change of latency leaves no such round, change ROUNDS or the waits of the bench.
    assert int(cover[2 if args.shape == 'single' else 1]), ('no upgrade packet to check', cover[0])
    print(args.shape, cover[0])


if __name__ == '__main__':
    main()
