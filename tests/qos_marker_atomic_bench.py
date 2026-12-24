"""A bandwidth marker counts an atomic with read data once, at the later of its B and last R.

One AXI5 or ACE5-Lite source with a marker reaches one AXI5 target that performs atomics itself. The bench is
the target, so it chooses which half of an AtomicLoad's answer comes back first. The meter never
drains (rate 0) and AxQOS at the target carries each request's level, so the levels show how many
bytes the marker has counted: under_level up to THRESHOLD bytes, over_level above it.

Every network runs three orders: B before the last R, the last R before B, and both accepted by the
source in one cycle. Each order checks

- timing: a request offered between the two halves keeps under_level, one after both has over_level;
- amount: the atomic counts its bytes exactly once (a request at THRESHOLD bytes is under, the next
  one over);
- a write between the halves: it and the atomic each count their own bytes;
- capacity: afterwards the source still brings all its writes to the target before the first B.

The networks are chosen for the paths that count answers:

- limit: two requests and a packets pipe with room for a request limit, a counter that takes one
  answer per request. A second answer for one atomic would wrap it and stop the source for good;
- issue: the same counter for one request and an issue pipe;
- slots: four requests, one marker context per write slot and read slot;
- single: one request, where the write and the read share the only context. The atomic holds the
  only slot until its last R, so even an atomic that the source answers itself waits for it;
- ace5: the first network with an ACE5-Lite source.
"""
import argparse
import json
from pathlib import Path
import subprocess

from cross_hardware_sim import simulate
from sim_engine import generated_rtl

UNDER, OVER = 5, 2
BURST, PERCENT = 64, 25
THRESHOLD = BURST * PERCENT // 100
ORDERS = ('b_first', 'r_first', 'same_cycle')
# name: protocol, requests in flight, pipes, request limit in the map
FULL = {'packets': {'slice': 'full'}}
NETWORKS = {'limit': ('axi5', 2, FULL, 3), 'issue': ('axi5', 1, {'issue': True}, 1),
            'slots': ('axi5', 4, None, 0), 'single': ('axi5', 1, None, 0),
            'ace5': ('ace5_lite', 2, FULL, 3)}


def config(protocol, slots, pipes):
    source = {'name': 'cpu', 'clock_domain': 'main', 'protocol': protocol, 'data_width': 32,
              'id_width': 4, 'len_width': 8, 'max_outstanding': slots, 'axi5': {'atomic': True},
              'qos': {'shaper': {'bytes_per_1024_cycles': 0, 'burst_bytes': BURST},
                      'marker': {'under_level': UNDER, 'over_level': OVER,
                                 'threshold_percent': PERCENT}}}
    if pipes:
        source['pipes'] = pipes
    return {
        'schema_version': 10, 'name': 'qos_marker_atomic', 'address_width': 32,
        'clock_gating': False, 'reset_ports': [{'name': 'reset_n'}],
        'clock_domains': [{'name': 'main', 'clock_port': 'clk', 'reset_port': 'reset_n'}],
        'initiators': [source],
        'targets': [{'name': 'mem', 'clock_domain': 'main', 'protocol': 'axi5', 'data_width': 32,
                     'len_width': 8, 'attributes': 'amba', 'max_outstanding': 4, 'atomic': 'target',
                     'axqos_levels': list(range(8)),
                     'mappings': [{'base': '0x1000', 'size': '0x1000'}]}],
        'connectivity': 'all', 'output': {'backend': 'verilog', 'language': 'verilog_2001'}}


TB = r'''`timescale 1ns/1ps
module tb;
localparam SLOTS = @SLOTS@, UNDER = @UNDER@, OVER = @OVER@;
localparam B_FIRST = 0, R_FIRST = 1, SAME_CYCLE = 2;
reg clk = 0, reset_n = 0;
always #5 clk = ~clk;
integer cyc = 0, order = 0;
always @(posedge clk) cyc <= cyc + 1;
@DECLS@
nocloom_qos_marker_atomic dut(
@PORTS@);

// Source requests: queues of {atop, len, id, addr} and {last, data}, one driver per channel.
reg [49:0] awq[0:63], arq[0:63];
reg [32:0] wq[0:63];
integer awh = 0, awt = 0, arh = 0, art = 0, wh = 0, wt = 0;
reg [31:0] write_address = 32'h1100;
reg aw_done = 0, ar_done = 0, w_done = 0;
always @(posedge clk) begin
  aw_done <= nl_i_cpu_awvalid && nl_i_cpu_awready;
  ar_done <= nl_i_cpu_arvalid && nl_i_cpu_arready;
  w_done <= nl_i_cpu_wvalid && nl_i_cpu_wready;
end
always @(negedge clk) begin
  if (aw_done) awh = awh + 1;
  if (ar_done) arh = arh + 1;
  if (w_done) wh = wh + 1;
  nl_i_cpu_awvalid = reset_n && awh != awt;
  {nl_i_cpu_awatop, nl_i_cpu_awlen, nl_i_cpu_awid, nl_i_cpu_awaddr} = awq[awh % 64];
  nl_i_cpu_arvalid = reset_n && arh != art;
  {nl_i_cpu_arlen, nl_i_cpu_arid, nl_i_cpu_araddr} = arq[arh % 64][43:0];
  nl_i_cpu_wvalid = reset_n && wh != wt;
  {nl_i_cpu_wlast, nl_i_cpu_wdata} = wq[wh % 64];
end

// Requests as the target takes them, and answers as the source takes them.
integer taw = 0, tar = 0, twl = 0, sb = 0, sr = 0, b_cycle = 0, r_cycle = 0;
reg [2:0] aw_level[0:63], ar_level[0:63];
reg [@TID@:0] aw_id[0:63], ar_id[0:63];
reg [31:0] expect_r = 0;
always @(posedge clk) if (reset_n) begin
  if (nl_t_mem_awvalid && nl_t_mem_awready) begin
    aw_level[taw] <= nl_t_mem_awqos; aw_id[taw] <= nl_t_mem_awid; taw <= taw + 1;
  end
  if (nl_t_mem_arvalid && nl_t_mem_arready) begin
    ar_level[tar] <= nl_t_mem_arqos; ar_id[tar] <= nl_t_mem_arid; tar <= tar + 1;
  end
  if (nl_t_mem_wvalid && nl_t_mem_wready && nl_t_mem_wlast) twl <= twl + 1;
  if (nl_i_cpu_bvalid && nl_i_cpu_bready) begin
    // ID 9 goes to no mapping: a decode error.
    if (nl_i_cpu_bresp !== (nl_i_cpu_bid == 9 ? 3 : 0))
      $fatal(1, "ASSERT_FAIL:MARKER_ATOMIC_BRESP %0d", nl_i_cpu_bresp);
    sb <= sb + 1; b_cycle <= cyc;
  end
  if (nl_i_cpu_rvalid && nl_i_cpu_rready && nl_i_cpu_rid == 9) begin
    if (nl_i_cpu_rresp !== 3 || !nl_i_cpu_rlast)
      $fatal(1, "ASSERT_FAIL:MARKER_ATOMIC_R local resp=%0d", nl_i_cpu_rresp);
    sr <= sr + 1;
  end else if (nl_i_cpu_rvalid && nl_i_cpu_rready) begin
    if (nl_i_cpu_rresp !== 0 || nl_i_cpu_rdata !== expect_r)
      $fatal(1, "ASSERT_FAIL:MARKER_ATOMIC_R resp=%0d data=%h expected=%h", nl_i_cpu_rresp,
             nl_i_cpu_rdata, expect_r);
    expect_r <= expect_r + 1;
    if (nl_i_cpu_rlast) begin sr <= sr + 1; r_cycle <= cyc; end
  end
end

task settle; repeat (12) @(negedge clk); endtask
task check(input ok, input [8*24-1:0] what);
  if (!ok) $fatal(1, "ASSERT_FAIL:MARKER_ATOMIC %0s order=%0d cycle=%0d", what, order, cyc);
endtask
// Bounded waits: what does not arrive in 200 cycles has been lost or blocked.
task until_aw(input integer n, input [8*24-1:0] what); integer k; begin
  for (k = 0; k < 200 && (taw < n || twl < n); k = k + 1) @(negedge clk);
  check(taw == n && twl == n, what);
end endtask
task until_ar(input integer n, input [8*24-1:0] what); integer k; begin
  for (k = 0; k < 200 && tar < n; k = k + 1) @(negedge clk);
  check(tar == n, what);
end endtask
task until_answers(input integer b, input integer r, input [8*24-1:0] what); integer k; begin
  for (k = 0; k < 200 && (sb < b || sr < r); k = k + 1) @(negedge clk);
  check(sb == b && sr == r, what);
end endtask

task write(input [5:0] atop, input integer beats, input [3:0] id); integer k; begin
  awq[awt % 64] = {atop, 8'(beats - 1), id, write_address}; awt = awt + 1;
  for (k = 0; k < beats; k = k + 1) begin
    wq[wt % 64] = {k == beats - 1, 32'(k)}; wt = wt + 1;
  end
end endtask
task read(input integer beats, input [3:0] id); begin
  arq[art % 64] = {8'(beats - 1), id, 32'h1200}; art = art + 1;
end endtask

// Target answers. Read data counts up over the whole run.
reg [31:0] next_r = 0;
task answer_b(input integer k); begin
  @(negedge clk); nl_t_mem_bvalid = 1; nl_t_mem_bid = aw_id[k];
  @(posedge clk); while (!nl_t_mem_bready) @(posedge clk);
  #1 nl_t_mem_bvalid = 0;
end endtask
task answer_r(input [@TID@:0] id, input last); begin
  @(negedge clk);
  nl_t_mem_rvalid = 1; nl_t_mem_rid = id; nl_t_mem_rlast = last; nl_t_mem_rdata = next_r;
  @(posedge clk); while (!nl_t_mem_rready) @(posedge clk);
  #1 nl_t_mem_rvalid = 0; next_r = next_r + 1;
end endtask

// An 8-byte AtomicLoad up to the first half of its answer, then the second half.
task atomic_first(input integer level); begin
  write(6'h20, 2, 4'd1);
  until_aw(taw + 1, "atomic request");
  check(aw_level[taw - 1] == level, "atomic level");
  answer_r(aw_id[taw - 1], 0);
  if (order == B_FIRST) begin
    answer_b(taw - 1); until_answers(sb + 1, sr, "atomic B");
  end else if (order == R_FIRST) begin
    answer_r(aw_id[taw - 1], 1); until_answers(sb, sr + 1, "atomic R");
  end
  settle;
end endtask
integer atomic_index;
task atomic_second; integer b, r; begin
  b = sb; r = sr;
  if (order == B_FIRST) begin
    answer_r(aw_id[atomic_index], 1); until_answers(b, r + 1, "atomic R");
  end else if (order == R_FIRST) begin
    answer_b(atomic_index); until_answers(b + 1, r, "atomic B");
  end else begin
    nl_i_cpu_bready = 0; nl_i_cpu_rready = 0;
    fork answer_b(atomic_index); answer_r(aw_id[atomic_index], 1); join
    wait (nl_i_cpu_bvalid && nl_i_cpu_rvalid); @(negedge clk);
    nl_i_cpu_bready = 1; nl_i_cpu_rready = 1;
    until_answers(b + 1, r + 1, "atomic B and R");
    check(b_cycle == r_cycle, "B and R in one cycle");
  end
  settle;
end endtask
// One read of so many beats, offered with this level and answered.
task read_at(input integer beats, input integer level, input [8*24-1:0] what); integer k; begin
  read(beats, 4'd2);
  until_ar(tar + 1, "read request");
  check(ar_level[tar - 1] == level, what);
  for (k = 0; k < beats; k = k + 1) answer_r(ar_id[tar - 1], k == beats - 1);
  until_answers(sb, sr + 1, "read answer");
  settle;
end endtask

integer i, base, base_r, answered;
initial begin
  if (!$value$plusargs("ORDER=%d", order)) $fatal(1, "ASSERT_FAIL:MARKER_ATOMIC ORDER");
  nl_i_cpu_bready = 1; nl_i_cpu_rready = 1;
  nl_t_mem_awready = 1; nl_t_mem_wready = 1; nl_t_mem_arready = 1;
  repeat (10) @(negedge clk); reset_n = 1; settle;
  // Amount. The atomic's 8 bytes and 8 read bytes meet the threshold; 4 more pass it.
  atomic_first(UNDER); atomic_index = taw - 1; atomic_second;
  read_at(2, UNDER, "level after 8 bytes");
  read_at(1, UNDER, "level at the threshold");
  read_at(1, OVER, "level above the threshold");
  // Timing. 12 bytes before the atomic, so its 8 bytes alone pass the threshold.
  @(negedge clk); reset_n = 0; repeat (10) @(negedge clk); reset_n = 1; settle;
  read_at(3, UNDER, "level after reset");
  atomic_first(UNDER); atomic_index = taw - 1;
  if (order != SAME_CYCLE) begin
    base = tar;
    read(1, 4'd2); settle;
    if (SLOTS > 1) until_ar(base + 1, "read between halves");
    else check(tar == base, "one request in flight");
    if (SLOTS == 1 && order == B_FIRST) begin
      // The source answers an atomic to no mapping itself, without a request in the network. It
      // still waits, since the first atomic holds the only slot.
      answered = sb; base_r = sr;
      write_address = 32'h3000; write(6'h20, 1, 4'd9); write_address = 32'h1100;
      repeat (20) @(negedge clk);
      check(sb == answered && sr == base_r, "slot held to last R");
    end
    atomic_second;
    until_ar(base + 1, "read after the atomic");
    check(ar_level[base] == UNDER, "level between halves");
    answer_r(ar_id[base], 1);
    until_answers(sb, sr + 1, "read answer");
    if (SLOTS == 1 && order == B_FIRST)
      check(sb == answered + 1 && sr == base_r + 3, "atomic after atomic");
    settle;
  end else atomic_second;
  read_at(1, OVER, "level after both halves");
  // Amount beside a smaller write offered between the halves: 8 and 4 bytes, each its own.
  if (order != SAME_CYCLE) begin
    @(negedge clk); reset_n = 0; repeat (10) @(negedge clk); reset_n = 1; settle;
    atomic_first(UNDER); atomic_index = taw - 1; base = taw;
    write(6'h00, 1, 4'd3); settle;
    atomic_second;
    until_aw(base + 1, "write beside the atomic");
    answered = sb;
    answer_b(base); until_answers(answered + 1, sr, "write answer"); settle;
    read_at(1, UNDER, "level after 12 bytes");
    read_at(1, UNDER, "level after 16 bytes");
    read_at(1, OVER, "level after 20 bytes");
  end
  // Capacity. Every write reaches the target before the first B.
  base = taw;
  for (i = 0; i < SLOTS; i = i + 1) write(6'h00, 1, 4'(4 + i));
  until_aw(base + SLOTS, "all writes in flight");
  answered = sb;
  for (i = 0; i < SLOTS; i = i + 1) answer_b(base + i);
  until_answers(answered + SLOTS, sr, "write answers");
  settle;
  check(taw == base + SLOTS && awh == awt && arh == art && wh == wt, "every request once");
  $display("CHECK_PASS qos_marker_atomic order=%0d", order);
  $finish;
end
endmodule
'''


def bench(mapping, slots):
    decls, ports, tid = [], [], 0
    fixed = {'awsize': "3'd2", 'arsize': "3'd2", 'awburst': "2'd1", 'arburst': "2'd1",
             'awcache': "4'd2", 'arcache': "4'd2", 'wstrb': "4'hf"}
    for port in mapping['ports']:
        name, width = port['name'], port['width']
        ports.append(f' .{name}({name})')
        if name == 'nl_t_mem_awid':
            tid = width - 1
        if name in ('clk', 'reset_n'):
            continue
        vector = f'[{width - 1}:0] '
        signal = name.rsplit('_', 1)[1]
        if port['direction'] != 'input':
            decls.append(f'wire {vector}{name};')
        elif name.startswith('nl_i_cpu_') and signal in fixed:
            decls.append(f'wire {vector}{name} = {fixed[signal]};')
        else:
            decls.append(f'reg {vector}{name} = 0;')
    text = TB
    for key, value in (('SLOTS', slots), ('UNDER', UNDER), ('OVER', OVER), ('TID', tid),
                       ('DECLS', '\n'.join(decls)), ('PORTS', ',\n'.join(ports))):
        text = text.replace(f'@{key}@', str(value))
    return text


def run(cli, root, name):
    protocol, slots, pipes, limit = NETWORKS[name]
    work = root / name
    work.mkdir(parents=True, exist_ok=True)
    (work / 'config.yaml').write_text(json.dumps(config(protocol, slots, pipes), indent=1) + '\n')
    gen = work / 'gen'
    subprocess.run([cli, 'generate', str(work / 'config.yaml'), '--out-dir', str(gen)],
                   check=True, timeout=300)
    mapping = json.loads((gen / 'nocloom_qos_marker_atomic.map.json').read_text())
    failures = []
    for order, title in enumerate(ORDERS):
        case = work / title
        case.mkdir(exist_ok=True)
        (case / 'network.v').write_text(generated_rtl(gen / 'nocloom_qos_marker_atomic.v'))
        (case / 'tb.sv').write_text(bench(mapping, slots))
        code = simulate(case, work / 'compiled', (f'+ORDER={order}',))
        log = (case / 'simulation.log').read_text()
        passed = code == 0 and f'CHECK_PASS qos_marker_atomic order={order}' in log
        print(name, title, 'PASS' if passed else log[-600:], flush=True)
        if not passed:
            failures.append((name, title))
    if limit and not failures:
        found = mapping['definition']['marker_slots']['cpu']['request_limit']
        assert found == limit, ('the network no longer has a request limit', found)
    return failures


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--cli', required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--network', choices=NETWORKS, required=True)
    args = parser.parse_args()
    failures = run(args.cli, args.work, args.network)
    assert not failures, failures


if __name__ == '__main__':
    main()
