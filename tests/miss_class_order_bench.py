"""A decode miss and a mapped access of one AxID answer in the order in which they were issued.

Initiator s0 has two route classes with a request path each. The miss route has the class `left`,
which is the first class and has the shorter path. AxID 1 has the class `right`. In each round s0
issues two bursts of AxID 1 with a gap of 0 to 7 cycles, one to an unmapped address and one to target
t0, which is also the target of the miss route. AXI requires the first burst to answer first.

- `miss_first`: the links of `left` have register slices. The unmapped burst goes first.
- `hit_first`: the links of `right` have register slices. The mapped burst goes first.
- `unreachable`: AxID 2 has a third class `far` that shares the path of `right` and reaches only
  target t1. Its mapped bursts go there and its unmapped bursts take the class `left` to t0. AxID 1
  runs as in `hit_first`. Both orders are tried for both AxIDs. A mapped request of `far` must also
  take longer to t1 than one of `left`, because only its own path has register slices.

Each shape checks reads and writes.
"""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile

from cross_hardware_sim import simulate
from sim_engine import generated_rtl

NAME = 'miss_class_order'
SHAPES = ('miss_first', 'hit_first', 'unreachable')


def config(shape):
    left, right = ['a', 'b', 'd'], ['a', 'c', 'e', 'd']
    slow = left if shape == 'miss_first' else right
    apart = shape == 'unreachable'
    pairs = [('t0', 0), ('t0', 1)] + ([('t1', 0), ('t1', 2)] if apart else [])
    classes = ['left', 'right'] + (['far'] if apart else [])
    names = ['t0', 't1'] if apart else ['t0']
    face = dict(clock_domain='main', protocol='axi4', data_width=32, len_width=4)

    def route(target, path):
        entry = dict(initiator='s0', target=target, request=right if path else left,
                     response=['z'])
        return dict(entry, source_path=path) if path else entry

    links = [dict({'from': x, 'to': y}, **({'pipeline': dict(slice='full')} if path is slow else {}))
             for path in (left, right) for x, y in zip(path, path[1:])]
    return {
        'schema_version': 10, 'name': NAME, 'address_width': 32,
        'reset_ports': [{'name': 'reset_n'}],
        'clock_domains': [{'name': 'main', 'clock_port': 'clk', 'reset_port': 'reset_n'}],
        'clock_gating': False,
        'initiators': [dict(face, name='s0', id_width=2, max_outstanding=4, route_classes=classes,
                            default_class='left',
                            id_ranges=[{'first': k, 'last': k, 'class': name}
                                       for k, name in enumerate(classes) if k])],
        'targets': [dict(face, name=name, max_outstanding=4, attributes='amba',
                         mappings=[dict(base=hex(k << 16), size='0x10000')])
                    for k, name in enumerate(names)],
        'connectivity': {'s0': [dict(target=t, source_path=p) for t, p in pairs]},
        'topology': {
            'request': {'nodes': [{'name': n} for n in 'abcde'],
                        'links': links,
                        'entries': [dict(endpoint='s0', node='a')],
                        'exits': [dict(endpoint=t, node='d') for t in names]},
            'response': {'nodes': [{'name': 'z'}], 'links': [],
                         'entries': [dict(endpoint=t, node='z') for t in names],
                         'exits': [dict(endpoint='s0', node='z')]},
            'routes': [route(t, p) for t, p in pairs]},
        'output': {'backend': 'verilog', 'language': 'verilog_2001'}}


TB = '''`timescale 1ns/1ps
module tb;
reg clk = 0, reset_n = 0;
always #5 clk = ~clk;
@DECLS@
nocloom_@NAME@ dut(
@PORTS@);
@TARGETS@
integer rounds = 0, reads = 0, writes = 0, gap, order, id;
reg [31:0] hit;
reg [1:0] first, second;
reg aw_moved = 0, w_moved = 0, ar_moved = 0;
always @(posedge clk) begin
  aw_moved <= nl_i_s0_awvalid && nl_i_s0_awready;
  w_moved <= nl_i_s0_wvalid && nl_i_s0_wready;
  ar_moved <= nl_i_s0_arvalid && nl_i_s0_arready;
  if (reset_n && nl_i_s0_rvalid && nl_i_s0_rready) begin
    if (nl_i_s0_rresp !== (reads == 0 ? first : second))
      $fatal(1, "ASSERT_FAIL:MISS_CLASS_ORDER read gap %0d order %0d answer %0d is %b", gap, order,
             reads, nl_i_s0_rresp);
    reads = reads + 1;
  end
  if (reset_n && nl_i_s0_bvalid && nl_i_s0_bready) begin
    if (nl_i_s0_bresp !== (writes == 0 ? first : second))
      $fatal(1, "ASSERT_FAIL:MISS_CLASS_ORDER write gap %0d order %0d answer %0d is %b", gap,
             order, writes, nl_i_s0_bresp);
    writes = writes + 1;
  end
end
always @(negedge clk) begin
  if (aw_moved) nl_i_s0_awvalid = 0;
  if (w_moved) nl_i_s0_wvalid = 0;
  if (ar_moved) nl_i_s0_arvalid = 0;
end
task issue(input write, input [31:0] address);
  integer cycles;
  begin
    if (write) begin
      nl_i_s0_awaddr = address; nl_i_s0_awvalid = 1; nl_i_s0_wvalid = 1;
    end else begin
      nl_i_s0_araddr = address; nl_i_s0_arvalid = 1;
    end
    @(negedge clk); #1;
    cycles = 0;
    while (nl_i_s0_awvalid || nl_i_s0_wvalid || nl_i_s0_arvalid) begin
      @(negedge clk); #1;
      cycles = cycles + 1;
      if (cycles > 200) $fatal(1, "ASSERT_FAIL:MISS_CLASS_ORDER a request is not accepted");
    end
  end
endtask
task pair(input write);
  integer cycles;
  begin
    reads = 0; writes = 0;
    first = order ? 2'b00 : 2'b11;
    second = order ? 2'b11 : 2'b00;
    issue(write, order ? hit : 32'hf0000);
    repeat (gap) begin @(negedge clk); #1; end
    issue(write, order ? 32'hf0000 : hit);
    cycles = 0;
    while (reads + writes != 2) begin
      @(negedge clk); #1;
      cycles = cycles + 1;
      if (cycles > 200) $fatal(1, "ASSERT_FAIL:MISS_CLASS_ORDER an answer is missing");
    end
    repeat (4) begin @(negedge clk); #1; end
    rounds = rounds + 1;
  end
endtask
@ARRIVAL@initial begin
  nl_i_s0_rready = 1; nl_i_s0_bready = 1; nl_i_s0_arburst = 1; nl_i_s0_arsize = 2;
  nl_i_s0_awburst = 1; nl_i_s0_awsize = 2; nl_i_s0_wstrb = 15; nl_i_s0_wlast = 1;
  repeat (10) @(negedge clk);
  reset_n = 1;
  repeat (8) begin @(negedge clk); #1; end
  for (id = 1; id <= @IDS@; id = id + 1)
    for (order = @FIRST@; order <= @LAST@; order = order + 1)
      for (gap = 0; gap < 8; gap = gap + 1) begin
        nl_i_s0_arid = id; nl_i_s0_awid = id;
        hit = id == 2 ? 32'h10100 : 32'h100;
        pair(0);
        pair(1);
      end
@TRAVEL@  $display("CHECK_PASS miss_class_order rounds=%0d", rounds);
  $finish;
end
endmodule
'''
# The cycles from a mapped request to its arrival at t1, for the classes left and far.
ARRIVAL = '''integer now = 0, arrived = 0, direction, fast, slow;
always @(posedge clk) begin
  now <= now + 1;
  if (nl_t_t1_arvalid && nl_t_t1_arready || nl_t_t1_awvalid && nl_t_t1_awready) arrived = now;
end
task travel(input [1:0] axid, output integer cycles);
  integer start;
  begin
    reads = 0; writes = 0; first = 0;
    nl_i_s0_arid = axid; nl_i_s0_awid = axid;
    start = now;
    issue(direction, 32'h10100);
    repeat (40) begin @(negedge clk); #1; end
    if (reads + writes != 1 || arrived <= start)
      $fatal(1, "ASSERT_FAIL:MISS_CLASS_ORDER a mapped request is lost");
    cycles = arrived - start;
  end
endtask
'''
TRAVEL = '''  for (direction = 0; direction < 2; direction = direction + 1) begin
    travel(0, fast);
    travel(2, slow);
    if (slow < fast + 2)
      $fatal(1, "ASSERT_FAIL:MISS_CLASS_ORDER far takes %0d cycles, left %0d", slow, fast);
  end
'''
# A target answers a read of one beat, and a write, in the cycle after the request.
TARGET = '''reg [ID@K@ - 1:0] rid@K@ [0:15], bid@K@ [0:15];
integer rput@K@ = 0, rget@K@ = 0, aput@K@ = 0, wput@K@ = 0, bget@K@ = 0;
always @(posedge clk) begin
  if (nl_t_t@K@_arvalid && nl_t_t@K@_arready) begin
    rid@K@[rput@K@ % 16] = nl_t_t@K@_arid; rput@K@ = rput@K@ + 1;
  end
  if (nl_t_t@K@_awvalid && nl_t_t@K@_awready) begin
    bid@K@[aput@K@ % 16] = nl_t_t@K@_awid; aput@K@ = aput@K@ + 1;
  end
  if (nl_t_t@K@_wvalid && nl_t_t@K@_wready && nl_t_t@K@_wlast) wput@K@ = wput@K@ + 1;
  if (nl_t_t@K@_rvalid && nl_t_t@K@_rready) rget@K@ = rget@K@ + 1;
  if (nl_t_t@K@_bvalid && nl_t_t@K@_bready) bget@K@ = bget@K@ + 1;
end
always @(negedge clk) begin
  nl_t_t@K@_arready = reset_n; nl_t_t@K@_awready = reset_n; nl_t_t@K@_wready = reset_n;
  nl_t_t@K@_rvalid = rget@K@ != rput@K@;
  nl_t_t@K@_rid = rid@K@[rget@K@ % 16]; nl_t_t@K@_rlast = 1;
  nl_t_t@K@_bvalid = bget@K@ != aput@K@ && bget@K@ != wput@K@;
  nl_t_t@K@_bid = bid@K@[bget@K@ % 16];
end
'''


def bench(mapping, shape):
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
    apart = shape == 'unreachable'
    targets = ''.join(TARGET.replace('ID@K@', str(widths[f'nl_t_t{k}_arid']))
                      .replace('@K@', str(k)) for k in range(2 if apart else 1))
    text = TB
    for key, value in dict(NAME=NAME, DECLS='\n'.join(decls), PORTS=',\n'.join(ports),
                           TARGETS=targets, IDS=2 if apart else 1,
                           ARRIVAL=ARRIVAL if apart else '', TRAVEL=TRAVEL if apart else '',
                           FIRST=int(shape == 'hit_first'),
                           LAST=int(shape != 'miss_first')).items():
        text = text.replace(f'@{key}@', str(value))
    return text


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--cli', required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--shape', choices=SHAPES, required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='miss-class-order-', dir=args.work))
    (work / 'config.yaml').write_text(json.dumps(config(args.shape), indent=1) + '\n')
    gen = work / 'gen'
    subprocess.run([args.cli, 'generate', str(work / 'config.yaml'), '--out-dir', str(gen)],
                   check=True, capture_output=True, timeout=300)
    mapping = json.loads((gen / f'nocloom_{NAME}.map.json').read_text())
    (work / 'network.v').write_text(generated_rtl(gen / f'nocloom_{NAME}.v'))
    (work / 'tb.sv').write_text(bench(mapping, args.shape))
    code = simulate(work, work / 'compiled')
    log = (work / 'simulation.log').read_text()
    rounds = 64 if args.shape == 'unreachable' else 16
    assert code == 0 and f'CHECK_PASS miss_class_order rounds={rounds}\n' in log, log[-3000:]


if __name__ == '__main__':
    main()
