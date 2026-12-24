"""Every request of a source that mixes atomics with reads finishes.

An atomic with read data (AtomicLoad, AtomicSwap, AtomicCompare) needs a read slot of its source.
One AXI5 or ACE5-Lite source reaches two targets that always answer in the end. Three stimuli:

- pair: one atomic and one read, the read offered DELTA cycles after the atomic (a negative DELTA
  puts it before), with the source idle at first;
- full: reads fill every read slot and one more waits at the port, then atomics follow, and only
  then the targets answer;
- random: reads, writes and atomics to both targets under random stalls and answer delays.

The bench fails when nothing moves for 600 cycles while a request is still open, when an answer has
no request, or when a burst has the wrong number of beats, data or result.
"""
import argparse
import json
from pathlib import Path
import subprocess

from cross_hardware_sim import simulate
from sim_engine import generated_rtl

NAME = 'atomic_read_progress'
# name: protocol, requests in flight, pipes, QoS, atomic mode of the targets
SHAPER = {'bytes_per_1024_cycles': 1024, 'burst_bytes': 64}
MARKER = {'under_level': 5, 'over_level': 2, 'threshold_percent': 25}
QOS = {'shaper': {'shaper': SHAPER}, 'marker': {'shaper': SHAPER, 'marker': MARKER}}
NETWORKS = {
    'axi5_target': ('axi5', 1, None, None, 'target'),
    'axi5_network': ('axi5', 1, None, None, 'network'),
    'axi5_marker_target': ('axi5', 1, None, 'marker', 'target'),
    'axi5_marker_network': ('axi5', 1, None, 'marker', 'network'),
    'ace5_target': ('ace5_lite', 1, None, None, 'target'),
    'ace5_network': ('ace5_lite', 1, None, None, 'network'),
    'ace5_marker_target': ('ace5_lite', 1, None, 'marker', 'target'),
    'ace5_marker_network': ('ace5_lite', 1, None, 'marker', 'network'),
    'issue_shaper': ('axi5', 1, {'issue': True}, 'shaper', 'target'),
    'forward_1': ('axi5', 1, {'packets': {'slice': 'forward'}}, None, 'target'),
    'full_1': ('ace5_lite', 1, {'packets': {'slice': 'full'}}, None, 'target'),
    'forward_2': ('axi5', 2, {'packets': {'slice': 'forward'}}, None, 'target'),
    'full_2': ('axi5', 2, {'packets': {'slice': 'full'}}, None, 'target'),
    'backward_2': ('axi5', 2, {'packets': {'slice': 'backward'}}, None, 'network'),
    'full_3': ('ace5_lite', 3, {'packets': {'slice': 'full'}, 'issue': True}, None, 'target'),
    'wide_4': ('axi5', 4, None, None, 'target'),
}
PAIR, FULL, RANDOM = range(3)
CASES = ([(f'pair_{d}', (f'+KIND={PAIR}', f'+DELTA={d}')) for d in (-1, 0, 1, 2, 3)]
         + [('full', (f'+KIND={FULL}',))]
         + [(f'random_{s}', (f'+KIND={RANDOM}', f'+SEED={s}')) for s in (1, 2, 3)])


def config(protocol, slots, pipes, qos, atomic):
    source = {'name': 'cpu', 'clock_domain': 'main', 'protocol': protocol, 'data_width': 32,
              'id_width': 4, 'len_width': 8, 'max_outstanding': slots, 'axi5': {'atomic': True}}
    if pipes:
        source['pipes'] = pipes
    if qos:
        source['qos'] = QOS[qos]
    return {
        'schema_version': 10, 'name': NAME, 'address_width': 32, 'clock_gating': False,
        'reset_ports': [{'name': 'reset_n'}],
        'clock_domains': [{'name': 'main', 'clock_port': 'clk', 'reset_port': 'reset_n'}],
        'initiators': [source],
        'targets': [{'name': name, 'clock_domain': 'main', 'protocol': 'axi5', 'data_width': 32,
                     'len_width': 8, 'attributes': 'amba', 'max_outstanding': 8, 'atomic': atomic,
                     'mappings': [{'base': base, 'size': '0x1000'}]}
                    for name, base in (('mem', '0x1000'), ('aux', '0x2000'))],
        'connectivity': 'all', 'output': {'backend': 'verilog', 'language': 'verilog_2001'}}


TB = r'''`timescale 1ns/1ps
// Takes requests and answers them in order, each some cycles after it is complete. Read data and
// results follow from the address, which the network passes without the base of the target.
module responder #(parameter ID = 1, parameter [31:0] BASE = 0) (
  input clk, input reset_n, input hold, input jitter, input plain,
  input [31:0] salt,
  input awvalid, output reg awready, input [ID-1:0] awid, input [7:0] awlen, input two,
  input [31:0] awaddr, input wvalid, output reg wready, input wlast, input [31:0] wdata,
  output reg bvalid, input bready, output reg [ID-1:0] bid, output reg [1:0] bresp,
  input arvalid, output reg arready, input [ID-1:0] arid, input [7:0] arlen, input [31:0] araddr,
  output reg rvalid, input rready, output reg [ID-1:0] rid, output reg rlast,
  output reg [1:0] rresp, output reg [31:0] rdata);
reg [ID-1:0] wids[0:1023], rids[0:1023];
reg [31:0] waddrs[0:1023], raddrs[0:1023];
reg [7:0] lens[0:1023];
// The writes that must be complete before this read data: an atomic reads after its last W beat.
integer after[0:1023];
reg [31:0] data[0:8191];
reg lasts[0:8191];
integer words = 0, checked = 0, first = 0, offset = 0;
integer taken = 0, whole = 0, answered = 0, reads = 0, returned = 0, beat = 0, wait_b = 0,
        wait_r = 0, seed;
initial begin awready = 1; wready = 1; arready = 1; bvalid = 0; rvalid = 0; rlast = 0; bid = 0;
  rid = 0; bresp = 0; rresp = 0; rdata = 0; #1 seed = salt; end
function integer pause(input integer unused);
  pause = jitter ? $unsigned($random(seed) >>> 8) % 6 : 2;
endfunction
task owe(input [ID-1:0] id, input [31:0] addr, input [7:0] len, input integer writes); begin
  rids[reads] = id; raddrs[reads] = BASE + addr[11:0]; lens[reads] = len; after[reads] = writes;
  reads = reads + 1;
end endtask
always @(posedge clk) if (reset_n) begin
  if (awvalid && awready) begin
    wids[taken] = awid; waddrs[taken] = BASE + awaddr[11:0]; taken = taken + 1;
    if (two) owe(awid, awaddr, awlen, taken);
  end
  if (wvalid && wready) begin
    data[words] = wdata; lasts[words] = wlast; words = words + 1;
    if (wlast) whole = whole + 1;
  end
  while (checked < words && first < taken) begin
    if (plain && data[checked] !== waddrs[first] + 4 * offset)
      $fatal(1, "ASSERT_FAIL:ATOMIC_READ wrong W addr=%h data=%h", waddrs[first], data[checked]);
    if (lasts[checked]) begin first = first + 1; offset = 0; end else offset = offset + 1;
    checked = checked + 1;
  end
  if (arvalid && arready) owe(arid, araddr, arlen, 0);
  if (bvalid && bready) begin answered = answered + 1; wait_b = pause(0); end
  else if (wait_b != 0) wait_b = wait_b - 1;
  if (rvalid && rready) begin
    wait_r = pause(0);
    if (rlast) begin returned = returned + 1; beat = 0; end else beat = beat + 1;
  end else if (wait_r != 0) wait_r = wait_r - 1;
end
always @(negedge clk) begin
  bvalid = reset_n && !hold && wait_b == 0 && whole > answered && taken > answered;
  bid = wids[answered % 1024]; bresp = {waddrs[answered % 1024][5], 1'b0};
  rvalid = reset_n && !hold && wait_r == 0 && reads > returned &&
           whole >= after[returned % 1024];
  rid = rids[returned % 1024]; rlast = beat == lens[returned % 1024];
  rresp = {raddrs[returned % 1024][5], 1'b0};
  rdata = {raddrs[returned % 1024][27:0], beat[3:0]};
  if (jitter) begin
    awready = $random(seed) >>> 9; wready = $random(seed) >>> 9; arready = $random(seed) >>> 9;
  end
end
endmodule

module tb;
localparam SLOTS = @SLOTS@;
reg clk = 0, reset_n = 0, hold = 0, jitter = 0;
always #5 clk = ~clk;
integer cyc = 0, seed = 1, kind = 0, delta = 0;
always @(posedge clk) cyc = cyc + 1;
@DECLS@
@NAME@ dut(
@PORTS@);
@RESPONDERS@

// Source queues of {cycle, atop, len, id, addr} and {cycle, last}: a request is offered from its
// cycle on.
reg [81:0] awq[0:1023], arq[0:1023];
reg [64:0] wq[0:8191];
integer awh = 0, awt = 0, arh = 0, art = 0, wh = 0, wt = 0;
reg aw_done = 0, ar_done = 0, w_done = 0;
reg [5:0] unused;
reg [31:0] aw_at, ar_at, w_at;
always @(posedge clk) begin
  aw_done <= nl_i_cpu_awvalid && nl_i_cpu_awready;
  ar_done <= nl_i_cpu_arvalid && nl_i_cpu_arready;
  w_done <= nl_i_cpu_wvalid && nl_i_cpu_wready;
end
always @(negedge clk) begin
  if (aw_done) awh = awh + 1;
  if (ar_done) arh = arh + 1;
  if (w_done) wh = wh + 1;
  {aw_at, nl_i_cpu_awatop, nl_i_cpu_awlen, nl_i_cpu_awid, nl_i_cpu_awaddr} = awq[awh];
  {ar_at, unused, nl_i_cpu_arlen, nl_i_cpu_arid, nl_i_cpu_araddr} = arq[arh];
  {w_at, nl_i_cpu_wlast, nl_i_cpu_wdata} = wq[wh];
  nl_i_cpu_awvalid = reset_n && awh != awt && cyc >= aw_at;
  nl_i_cpu_arvalid = reset_n && arh != art && cyc >= ar_at;
  nl_i_cpu_wvalid = reset_n && wh != wt && cyc >= w_at;
  if (jitter) begin
    nl_i_cpu_bready = $random(seed) >>> 9; nl_i_cpu_rready = $random(seed) >>> 9;
  end
end

// Answers owed to each ID. Reads of one ID come back in order, so their lengths form a queue.
integer owed_b[0:15], owed_r[0:15], head[0:15], open = 0, still = 0, i;
reg [7:0] len_of[0:16383];
reg [31:0] address_of[0:16383], b_address[0:16383];
integer b_head[0:15];
reg [31:0] now, beat_data;
integer beats[0:15];
always @(posedge clk) if (reset_n) begin
  still = still + 1;
  if ((nl_i_cpu_awvalid && nl_i_cpu_awready) || (nl_i_cpu_arvalid && nl_i_cpu_arready) ||
      (nl_i_cpu_wvalid && nl_i_cpu_wready)) still = 0;
  if (nl_i_cpu_bvalid && nl_i_cpu_bready) begin
    now = b_address[nl_i_cpu_bid * 1024 + b_head[nl_i_cpu_bid] % 1024];
    if (nl_i_cpu_bresp !== {now[5], 1'b0})
      $fatal(1, "ASSERT_FAIL:ATOMIC_READ wrong B id=%0d addr=%h", nl_i_cpu_bid, now);
    b_head[nl_i_cpu_bid] = b_head[nl_i_cpu_bid] + 1;
    still = 0; owed_b[nl_i_cpu_bid] = owed_b[nl_i_cpu_bid] - 1; open = open - 1;
    if (owed_b[nl_i_cpu_bid] < 0) $fatal(1, "ASSERT_FAIL:ATOMIC_READ extra B id=%0d", nl_i_cpu_bid);
  end
  if (nl_i_cpu_rvalid && nl_i_cpu_rready) begin
    still = 0;
    if (owed_r[nl_i_cpu_rid] == 0)
      $fatal(1, "ASSERT_FAIL:ATOMIC_READ extra R id=%0d", nl_i_cpu_rid);
    if (nl_i_cpu_rlast !== (beats[nl_i_cpu_rid] ==
                            len_of[nl_i_cpu_rid * 1024 + head[nl_i_cpu_rid] % 1024]))
      $fatal(1, "ASSERT_FAIL:ATOMIC_READ beats id=%0d", nl_i_cpu_rid);
    now = address_of[nl_i_cpu_rid * 1024 + head[nl_i_cpu_rid] % 1024];
    // The data of an error result is not defined.
    if (nl_i_cpu_rresp !== {now[5], 1'b0} ||
        (!now[5] && nl_i_cpu_rdata !== {now[27:0], beats[nl_i_cpu_rid][3:0]}))
      $fatal(1, "ASSERT_FAIL:ATOMIC_READ wrong R id=%0d addr=%h data=%h", nl_i_cpu_rid, now,
             nl_i_cpu_rdata);
    beats[nl_i_cpu_rid] = beats[nl_i_cpu_rid] + 1;
    if (nl_i_cpu_rlast) begin
      beats[nl_i_cpu_rid] = 0; owed_r[nl_i_cpu_rid] = owed_r[nl_i_cpu_rid] - 1;
      head[nl_i_cpu_rid] = head[nl_i_cpu_rid] + 1; open = open - 1;
    end
  end
  if (open != 0 && !hold && still > 600)
    $fatal(1, "ASSERT_FAIL:ATOMIC_READ stalled kind=%0d delta=%0d seed=%0d cycle=%0d open=%0d",
           kind, delta, seed, cyc, open);
end

task owe_r(input [3:0] id, input [7:0] len, input [31:0] addr); begin
  address_of[id * 1024 + (head[id] + owed_r[id]) % 1024] = addr;
  len_of[id * 1024 + (head[id] + owed_r[id]) % 1024] = len;
  owed_r[id] = owed_r[id] + 1; open = open + 1;
end endtask
task write(input integer at, input [5:0] atop, input [7:0] len, input [3:0] id,
           input [31:0] addr); integer k; begin
  awq[awt] = {at, atop, len, id, addr}; awt = awt + 1;
  b_address[id * 1024 + (b_head[id] + owed_b[id]) % 1024] = addr;
  owed_b[id] = owed_b[id] + 1; open = open + 1;
  if (atop[5]) owe_r(id, len, addr);
  for (k = 0; k <= len; k = k + 1) begin
    beat_data = addr + 4 * k;
    wq[wt] = {at, k == len, beat_data}; wt = wt + 1;
  end
end endtask
task read(input integer at, input [7:0] len, input [3:0] id, input [31:0] addr); begin
  arq[art] = {at, 6'd0, len, id, addr}; art = art + 1;
  owe_r(id, len, addr);
end endtask
task finish_all; begin
  while (open != 0) @(posedge clk);
  repeat (12) @(posedge clk); #1;
end endtask

integer round, op, id;
reg [31:0] addr;
initial begin
  for (i = 0; i < 16; i = i + 1) begin
    owed_b[i] = 0; owed_r[i] = 0; head[i] = 0; beats[i] = 0; b_head[i] = 0;
  end
  if (!$value$plusargs("KIND=%d", kind)) $fatal(1, "ASSERT_FAIL:ATOMIC_READ KIND");
  if (!$value$plusargs("DELTA=%d", delta)) delta = 0;
  if ($value$plusargs("SEED=%d", seed)) ;
  nl_i_cpu_bready = 1; nl_i_cpu_rready = 1;
  repeat (10) @(posedge clk); #1 reset_n = 1; repeat (12) @(posedge clk); #1;
  if (kind == 0) for (round = 0; round < 6; round = round + 1) begin
    // One and two beats, and the read to the target of the atomic and to the other one.
    write(cyc + 4, round[2] ? 6'h30 : 6'h20, round[0], 4'd8, 32'h1100);
    read(cyc + 4 + delta, 0, 4'd1, round[1] ? 32'h2200 : 32'h1200);
    finish_all;
  end else if (kind == 1) for (round = 0; round < 4; round = round + 1) begin
    hold = 1;
    for (i = 0; i < SLOTS + 1 + round[1]; i = i + 1) read(cyc + 1, 0, 4'(i % 4), 32'h1200);
    repeat (20 + 4 * SLOTS) @(posedge clk); #1;
    for (i = 0; i < SLOTS && i < 8; i = i + 1)
      write(cyc + 1, 6'h20, 0, 4'(8 + i), round[0] ? 32'h2100 : 32'h1100);
    repeat (20 + 4 * SLOTS) @(posedge clk); #1;
    hold = 0; still = 0;
    finish_all;
  end else begin
    jitter = 1;
    for (round = 0; round < 300; round = round + 1) begin
      while (awt - awh > 3 || art - arh > 3) begin @(posedge clk); #1; end
      op = $unsigned($random(seed) >>> 8) % 8; id = $unsigned($random(seed) >>> 8) % 4;
      addr = ($random(seed) >>> 9 & 1 ? 32'h1000 : 32'h2000) + 32 * (round % 64);
      if (op < 3) begin
        id = 8 + $unsigned($random(seed) >>> 8) % 8;
        while (owed_b[id] != 0 || owed_r[id] != 0) begin @(posedge clk); #1; end
        write(cyc, op == 0 ? 6'h10 : 6'h20, $random(seed) >>> 9 & 1, id, addr);
      end else if (op < 4) write(cyc, 6'h00, $unsigned($random(seed) >>> 8) % 4, 4 + id, addr);
      else read(cyc, $unsigned($random(seed) >>> 8) % 4, id, addr);
      if ($unsigned($random(seed) >>> 8) % 3 == 0)
        repeat ($unsigned($random(seed) >>> 8) % 12) @(posedge clk);
      #1;
    end
    finish_all;
  end
  if (awh != awt || arh != art || wh != wt) $fatal(1, "ASSERT_FAIL:ATOMIC_READ left over");
  $display("CHECK_PASS atomic_read_progress kind=%0d cycles=%0d", kind, cyc);
  $finish;
end
endmodule
'''


def bench(mapping, slots):
    decls, ports, width_of = [], [], {}
    fixed = {'awsize': "3'd2", 'arsize': "3'd2", 'awburst': "2'd1", 'arburst': "2'd1",
             'awcache': "4'd2", 'arcache': "4'd2", 'wstrb': "4'hf"}
    driven = {'awready', 'wready', 'bvalid', 'bid', 'bresp', 'arready', 'rvalid', 'rid', 'rlast',
              'rresp', 'rdata'}
    for port in mapping['ports']:
        name, width = port['name'], port['width']
        width_of[name] = width
        ports.append(f' .{name}({name})')
        if name in ('clk', 'reset_n'):
            continue
        vector = f'[{width - 1}:0] '
        signal = name.rsplit('_', 1)[1]
        if port['direction'] != 'input' or (name.startswith('nl_t_') and signal in driven):
            decls.append(f'wire {vector}{name};')
        elif name.startswith('nl_i_cpu_') and signal in fixed:
            decls.append(f'wire {vector}{name} = {fixed[signal]};')
        else:
            decls.append(f'reg {vector}{name} = 0;')
    responders = []
    for k, target in enumerate(('mem', 'aux')):
        face = f'nl_t_{target}_'
        atop = f'{face}awatop[5]' if face + 'awatop' in width_of else "1'b0"
        # A network that computes the atomics writes its own results.
        plain = int(face + 'awatop' in width_of)
        signals = ('awvalid awready awid awlen awaddr wvalid wready wlast wdata bvalid bready '
                   'bid bresp arvalid arready arid arlen araddr rvalid rready rid rlast rresp '
                   'rdata').split()
        pins = ', '.join(f'.{s}({face}{s})' for s in signals)
        responders.append(f"responder #(.ID({width_of[face + 'awid']}), "
                          f".BASE(32'h{k + 1}000)) {target}(.clk(clk), "
                          f".reset_n(reset_n), .hold(hold), .jitter(jitter), "
                          f".salt(seed + {k + 7}), .two({atop}), .plain(1'd{plain}), {pins});")
    text = TB
    for key, value in (('SLOTS', slots), ('NAME', 'nocloom_' + NAME),
                       ('DECLS', '\n'.join(decls)), ('PORTS', ',\n'.join(ports)),
                       ('RESPONDERS', '\n'.join(responders))):
        text = text.replace(f'@{key}@', str(value))
    return text


def run(cli, root, name):
    work = root / name
    work.mkdir(parents=True, exist_ok=True)
    settings = NETWORKS[name]
    (work / 'config.yaml').write_text(json.dumps(config(*settings), indent=1) + '\n')
    gen = work / 'gen'
    subprocess.run([cli, 'generate', str(work / 'config.yaml'), '--out-dir', str(gen)],
                   check=True, timeout=300, stdout=subprocess.DEVNULL)
    mapping = json.loads((gen / f'nocloom_{NAME}.map.json').read_text())
    text, failures = bench(mapping, settings[1]), []
    for title, plusargs in CASES:
        case = work / title
        case.mkdir(exist_ok=True)
        (case / 'network.v').write_text(generated_rtl(gen / f'nocloom_{NAME}.v'))
        (case / 'tb.sv').write_text(text)
        code = simulate(case, work / 'compiled', plusargs)
        log = (case / 'simulation.log').read_text()
        passed = code == 0 and f'CHECK_PASS {NAME}' in log
        print(name, title, 'PASS' if passed else log[-600:], flush=True)
        if not passed:
            failures.append((name, title))
    return failures


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--cli', required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--network', choices=NETWORKS, nargs='+', default=list(NETWORKS))
    args = parser.parse_args()
    failures = [bad for name in args.network for bad in run(args.cli, args.work, name)]
    assert not failures, failures


if __name__ == '__main__':
    main()
