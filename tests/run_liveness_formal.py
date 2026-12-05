#!/usr/bin/env python3
"""Bounded liveness of small networks with SymbiYosys: every accepted request answers within a bound.

Each case generates a network through the CLI, closes it with the source and target models below and
checks that while anything is outstanding some handshake happens within N cycles, under the fairness
assumptions F1..F4. Sources issue a bounded number of requests of known length, so handshakes are
finite and this bounds every request's answer. A source hung while another still runs shows once the
other drains. A BMC to depth D says nothing past D, and data is not checked: those stay with the
transaction benches.

Assumptions, each with three checks because a wrong assumption still lets a proof pass (F1..F4):
  remove     without it the network must answer with a counterexample: the assumption is needed;
  cover      the state it could wrongly remove is reachable with it: it is not too strong;
  overstrong under a stronger form that same cover must fail: the covers can see a strong one.

F1 sources raise RREADY and BREADY within P cycles. F2 W within P cycles of its AW. F3 targets raise
ARREADY, AWREADY, WREADY within P cycles while they have room. F4 a target with open reads offers a
word within Q cycles, and each open read that may go is chosen within Q picks (order otherwise free).
The strong form of F4 serves one request at a time.

Known hang RTL: a fault removes the segment end from every response grant, which brings back two
outputs waiting for each other, in the crossed single-ID shapes too.

Weak by depth, as their names say: L4 (clock gates, 12 cycles) and L8 (three targets, 18 cycles) stop
before most traffic can finish. At the default depth 24, L3 stops before some runs can finish.
L4 does not cover merged-read clock wake loss: that class of hang relies on the bench negative
control in tests/verif/cases/merged_tail_gating.py.
"""
import argparse
import json
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from endpoint_ports import endpoint_ports  # noqa: E402
from async_fifo_formal import cover_locations  # noqa: E402

P, Q, PICKS = 1, 1, 2  # F1..F3 within P cycles, F4 within Q cycles and PICKS picks
# The requests one source issues: a BMC is an under-approximation in any case, and a hang needs few.
READS, WRITES = 2, 1


def shape(name, sources, targets, topology=None, gating=False, wrap=0, reads=READS, length=0, slow=P,
          history=False, read_write=None, write_beats=1):
    cfg = {'schema_version': 10, 'name': 'live', 'address_width': 32,
           'arbitration': {'policy': 'round_robin'},
           'reset_ports': [{'name': 'reset_n'}], 'test_ports': [{'name': 'test'}],
           'clock_domains': [{'name': 'main', 'clock_port': 'clk_main', 'reset_port': 'reset_n',
                              'test_port': 'test'}],
           'initiators': [dict({'name': f's{i}', 'clock_domain': 'main', 'protocol': 'axi4',
                                'data_width': s['w'], 'max_outstanding': s['o']},
                               **({'access': s['access']} if 'access' in s else {}))
                          for i, s in enumerate(sources)],
           'targets': [{'name': f't{i}', 'clock_domain': 'main',
                        'protocol': t.get('protocol', 'axi4'), 'data_width': t['w'],
                        'attributes': 'amba', 'max_outstanding': t['k'],
                        'mappings': [{'base': hex(0x1000 * i), 'size': '0x1000'}]}
                       for i, t in enumerate(targets)],
           'connectivity': 'all', 'output': {'backend': 'verilog', 'language': 'verilog_2001'}}
    if read_write:
        cfg['read_write'] = read_write
    if topology:
        cfg['topology'] = topology
    if not gating:
        cfg['clock_gating'] = False
    cfg = endpoint_ports(cfg, id_width=1, len_width=4)
    for c, s in zip(cfg['initiators'], sources):
        c['id_width'] = s.get('id', 1)
        c['len_width'] = s.get('len', 4)
        if 'qos' in s:
            c['qos'] = s['qos']
    for c, t in zip(cfg['targets'], targets):
        if t.get('ordered'):
            c['read_interleaving_disabled'] = True
            c['len_width'] = 8
    return dict(name=name, config=cfg, sources=sources, targets=targets, gating=gating, wrap=wrap,
                reads=reads, length=length, slow=slow, history=history, write_beats=write_beats)


def S(w=32, o=2, **k):
    return dict(w=w, o=o, **k)


def T(w=32, k=2, **more):
    return dict(w=w, k=k, **more)


MULTI_HOP = {
    'request': {'nodes': [{'name': 'q'}], 'links': [],
                'entries': [{'endpoint': 's0', 'node': 'q'}, {'endpoint': 's1', 'node': 'q'}],
                'exits': [{'endpoint': 't0', 'node': 'q'}, {'endpoint': 't1', 'node': 'q'}]},
    'response': {'nodes': [{'name': x} for x in ('a', 'c', 'd0', 'd1')],
                 'links': [{'from': f, 'to': t} for f in ('a', 'c') for t in ('d0', 'd1')],
                 'entries': [{'endpoint': 't0', 'node': 'a'}, {'endpoint': 't1', 'node': 'c'}],
                 'exits': [{'endpoint': 's0', 'node': 'd0'}, {'endpoint': 's1', 'node': 'd1'}]}}
SHAPES = {s['name']: s for s in [
    shape('L1_plain', [S(), S()], [T(), T()]),
    shape('L2_read_write', [S(w=64), S(w=64)], [T(), T()]),
    shape('L2s_read_write', [S(w=64), S(w=64)], [T(), T()], read_write='separate'),
    shape('L3_one_burst', [S(w=64), S(w=64)], [T(k=1), T(k=1)]),
    shape('L4_gated_merge', [S(access='read_only', len=8)], [T(w=256), T()], gating=True, reads=3, length=16, slow=4),
    shape('L5_long_wrap', [S(w=64, o=1, access='read_only', len=8)], [T(k=1)], wrap=16),
    shape('L6_single_id', [S(w=64, id=0), S(w=64, id=0)], [T(), T()], history=True),
    shape('L6_multi_hop', [S(w=64, id=0), S(w=64, id=0)], [T(), T()], topology=MULTI_HOP),
    shape('L7_single_answer', [S(w=64, id=0, access='read_only'), S(w=64, id=0, access='read_only')],
          [T(), T()]),
    shape('L7s_single_answer', [S(w=64, id=0, access='read_only'), S(w=64, id=0, access='read_only')],
          [T(), T()], read_write='separate'),
    # Separate paths into a target that takes one direction at a time: its write packet of two
    # beats holds the target's join while a read head waits for the source's unit turn.
    shape('L10_joined_write', [S()], [T(protocol='axi4_lite')], read_write='separate',
          write_beats=2),
    shape('L11_ordered_reads', [S(len=8), S(len=8)], [T(ordered=True), T(ordered=True)], length=4),
    # Four beats make two words of a 64-bit target: one word per read has nothing to alternate with.
    shape('L9_merged_reads', [S(), S()], [T(w=64), T(w=64)], length=4),
    shape('L8_upgrade', [S(o=2, qos=dict(shaper=dict(bytes_per_1024_cycles=4096, burst_bytes=16),
          marker=dict(under_level=3, over_level=0, threshold_percent=0)))],
          [T()], reads=3, length=8),
    shape('L8_merged_contexts', [S(w=64), S(w=64)], [T(k=1), T(w=64), T(w=64)]),
]}


def source_env(i, ports, bases, spans, wrap, reads, length, slow, write_beats=1):
    n = f'nl_i_s{i}_'
    idw = ports.get(n + 'arid', 0)
    read_only = n + 'awvalid' not in ports
    t_sel = max(1, len(bases) - 1)
    target_bits = 1 if len(bases) <= 2 else 2
    base_mux = lambda sel: ' : '.join(f"({sel} == {k}) ? 32'h{b:x}" for k, b in enumerate(bases)) + " : 32'h0"
    id_ar = f"assign {n}arid = ar_id{i};\n" if idw else ''
    id_aw = f"assign {n}awid = aw_id{i};\n" if idw and not read_only else ''
    id_decl = f"reg [{max(idw, 1) - 1}:0] ar_id{i} = 0, aw_id{i} = 0; (* anyseq *) wire [{max(idw, 1) - 1}:0] new_id{i};\n"
    # The open writes of source 0, for the control of exclusion X3.
    open_decl = '' if i or read_only else f"""`ifdef X3_BROKEN
reg [1:0] w_open0 = 0;
always @(posedge clk_main) if (!reset_n) w_open0 <= 0;
  else w_open0 <= w_open0 + ({n}awvalid && {n}awready) - ({n}bvalid && {n}bready);
`endif
"""
    text = f"""
// Source {i}: AR and AW hold while valid; writes of one beat; bounded ready and W under F1, F2.
(* anyseq *) wire new_ar{i}, new_aw{i}, want_w{i}, want_r{i}, want_b{i};
(* anyseq *) wire [{target_bits - 1}:0] ar_t{i}_new, aw_t{i}_new;
(* anyseq *) wire ar_len{i}_new;
{id_decl}reg ar_v{i} = 0, aw_v{i} = 0;
reg [{target_bits - 1}:0] ar_t{i} = 0, aw_t{i} = 0;
reg ar_len{i} = 0;
reg [2:0] w_owed{i} = 0;
reg w_v{i} = 0;
reg [2:0] r_wait{i} = 0, b_wait{i} = 0, w_wait{i} = 0;
always @* assume (ar_t{i}_new < {len(bases)} && aw_t{i}_new < {len(bases)});
reg [2:0] ar_sent{i} = 0, aw_sent{i} = 0;
wire ar_go{i} = reset_n && !ar_v{i} && new_ar{i} && ar_sent{i} < {reads};
wire aw_go{i} = reset_n && !aw_v{i} && new_aw{i} && aw_sent{i} < {WRITES};
always @(posedge clk_main) begin
  if (!reset_n) begin ar_sent{i} <= 0; aw_sent{i} <= 0; end
  else begin
    if (ar_go{i}) ar_sent{i} <= ar_sent{i} + 1;
    if (aw_go{i}) aw_sent{i} <= aw_sent{i} + 1;
  end
end
assign {n}arvalid = ar_v{i};
assign {n}araddr = {base_mux(f'ar_t{i}')};
assign {n}arlen = {f"8'd{(wrap or length) - 1}" if wrap or length else "{7'd0, ar_len" + str(i) + "}"};
assign {n}arsize = {spans};
assign {n}arburst = {"2'b10" if wrap else "2'b01"};
assign {n}arlock = 1'b0;
assign {n}arcache = 4'd3;
assign {n}arprot = 3'd0;
{id_ar}{open_decl}`ifdef NO_F1
assign {n}rready = want_r{i};
assign {n}bready = want_b{i};
`elsif F1_STRONG
assign {n}rready = 1'b1;
assign {n}bready = 1'b1;
`elsif X3_BROKEN
// Source 0 takes no read word while one of its writes is open. It takes B as always, so it
// stops only where the network keeps that B behind the read.
assign {n}rready = {"w_open0 == 0 && " if i == 0 and not read_only else ""}(want_r{i} || r_wait{i} == {slow});
assign {n}bready = want_b{i} || b_wait{i} == {P};
`else
assign {n}rready = want_r{i} || r_wait{i} == {slow};
assign {n}bready = want_b{i} || b_wait{i} == {P};
`endif
wire r_block{i} = {n}rvalid && !{n}rready;
always @(posedge clk_main) begin
  if (!reset_n) begin
    ar_v{i} <= 0; r_wait{i} <= 0; b_wait{i} <= 0;
  end else begin
    if (ar_go{i}) begin ar_v{i} <= 1; ar_t{i} <= ar_t{i}_new; ar_len{i} <= ar_len{i}_new; ar_id{i} <= new_id{i}; end
    else if ({n}arready) ar_v{i} <= 0;
    r_wait{i} <= {n}rready ? 0 : r_wait{i} + 1;
    b_wait{i} <= {n}bready ? 0 : b_wait{i} + 1;
  end
end
"""
    if read_only:
        return f"wire unused_bready{i};\n" + text.replace(f'{n}bready', f'unused_bready{i}')
    last = "1'b1"
    if write_beats > 1:
        last = f"(w_beat{i} == {write_beats - 1})"
        text += f"""
reg [2:0] w_beat{i} = 0;
always @(posedge clk_main) if (!reset_n) w_beat{i} <= 0;
  else if ({n}wvalid && {n}wready) w_beat{i} <= {n}wlast ? 0 : w_beat{i} + 1;
"""
    text += f"""
assign {n}awvalid = aw_v{i};
assign {n}awaddr = {base_mux(f'aw_t{i}')};
assign {n}awlen = 8'd{write_beats - 1};
assign {n}awsize = {spans};
assign {n}awburst = 2'b01;
assign {n}awlock = 1'b0;
assign {n}awcache = 4'd3;
assign {n}awprot = 3'd0;
{id_aw}assign {n}wvalid = w_v{i};
assign {n}wdata = 0;
assign {n}wstrb = ~0;
assign {n}wlast = {last};
always @(posedge clk_main) if (!reset_n) begin
  aw_v{i} <= 0; w_owed{i} <= 0; w_v{i} <= 0; w_wait{i} <= 0;
end else begin
  if (aw_go{i}) begin aw_v{i} <= 1; aw_t{i} <= aw_t{i}_new; aw_id{i} <= new_id{i}; end
  else if ({n}awready) aw_v{i} <= 0;
  w_owed{i} <= w_owed{i} + {'' if write_beats == 1 else f"{write_beats} * "}({n}awvalid && {n}awready) - ({n}wvalid && {n}wready);
  if (w_v{i} && {n}wready) w_v{i} <= 0;
  else if (!w_v{i} && w_owed{i} != 0 && (want_w{i} ||
`ifdef NO_F2
    1'b0
`else
    w_wait{i} == {P}
`endif
  )) w_v{i} <= 1;
`ifdef F2_STRONG
  if ({n}awvalid && {n}awready) w_v{i} <= 1;
`endif
  w_wait{i} <= (w_owed{i} != 0 && !w_v{i}) ? w_wait{i} + 1 : 0;
end
"""
    return text


def target_env(j, ports, k, ordered=False):
    n = f'nl_t_t{j}_'
    idw = ports[n + 'arid'] if n + 'arid' in ports else 0
    data = ports[n + 'rdata']
    # An AXI4-Lite target has no ID, length or last signal: one beat, one stream.
    port = lambda name, absent: n + name if n + name in ports else absent
    arid, arlen, awid, wlast = (port('arid', "1'b0"), port('arlen', "1'b0"), port('awid', "1'b0"),
                                port('wlast', "1'b1"))
    has = lambda name: n + name in ports
    # A load comes from ARLEN and a decrement cannot underflow. Its upper
    # zero bits stay zero, including when both updates select the same row.
    length_bits = min(8, ports.get(n + 'arlen', 1))
    entries = max(k, 1)
    rows = range(entries)
    lock_decl = f'reg locked{j} = 0;\n' if ordered else ''
    text = f"""
// Target {j}: at most {entries} open reads; words of any open read that is the oldest of its ID.
(* anyseq *) wire want_ar{j}, want_aw{j}, want_w_t{j}, want_rv{j}, want_bv{j};
(* anyseq *) wire [{max(1, entries - 1).bit_length() - 1}:0] pick{j};
reg [{entries - 1}:0] open{j} = 0;
reg [{max(idw, 1) - 1}:0] rid{j} [0:{entries - 1}];
reg [{length_bits - 1}:0] left{j} [0:{entries - 1}];
reg [{(entries).bit_length()}:0] born{j} [0:{entries - 1}];
reg [2:0] passed{j} [0:{entries - 1}];
reg [{(entries).bit_length()}:0] clock{j} = 0;
reg rv{j} = 0, bv{j} = 0;
reg [{max(1, entries - 1).bit_length() - 1}:0] cur{j} = 0;
reg [2:0] rv_wait{j} = 0, bv_wait{j} = 0, ar_wait{j} = 0, aw_wait{j} = 0, wt_wait{j} = 0;
reg [{max(idw, 1) - 1}:0] bid{j} [0:2];
reg [2:0] b_n{j} = 0, aw_n{j} = 0;
reg [{max(idw, 1) - 1}:0] awq{j} [0:2];
reg [{max(idw, 1) - 1}:0] bid_head{j} = 0;
integer ix{j};
initial for (ix{j} = 0; ix{j} < {entries}; ix{j} = ix{j} + 1) begin left{j}[ix{j}] = 0; rid{j}[ix{j}] = 0; born{j}[ix{j}] = 0; passed{j}[ix{j}] = 0; end
wire room{j} = ~&open{j};
reg [{max(1, entries - 1).bit_length() - 1}:0] free{j};
always @* begin free{j} = 0; for (ix{j} = {entries - 1}; ix{j} >= 0; ix{j} = ix{j} - 1) if (!open{j}[ix{j}]) free{j} = ix{j}; end
wire r_done{j} = rv{j} && {n}rready;
{lock_decl}// A row may answer when no older open row has its ID (AXI keeps one ID in order).
reg [{entries - 1}:0] may{j};
always @* begin
  may{j} = open{j};
  for (ix{j} = 0; ix{j} < {entries}; ix{j} = ix{j} + 1)
    if (open{j}[ix{j}]) begin
"""
    for row in rows:
        text += f"""      if (open{j}[{row}] && {row} != ix{j} && rid{j}[{row}] == rid{j}[ix{j}] &&
          born{j}[{row}] < born{j}[ix{j}]) may{j}[ix{j}] = 1'b0;
"""
    forced = f"(rv_wait{j} == {Q})"
    ordered_rows = f"""  if ((locked{j} || r_done{j}) && !(r_done{j} && {n}rlast))
    may{j} = {entries}'d1 << cur{j};
""" if ordered else ''
    text += f"""    end
{ordered_rows}end
always @* assume (pick{j} < {entries});
// F4: a row passed over {PICKS} times goes next. The strong form takes one request at a time.
wire pick_ok{j} = may{j}[pick{j}];
"""
    text += f"""`ifdef F4_STRONG
assign {n}arready = open{j} == 0 && b_n{j} == 0 && aw_n{j} == 0 && !bv{j} && (want_ar{j} || ar_wait{j} == {P});
assign {n}awready = open{j} == 0 && b_n{j} == 0 && aw_n{j} == 0 && !bv{j} && (want_aw{j} || aw_wait{j} == {P});
assign {n}wready = (aw_n{j} != 0) && (want_w_t{j} || wt_wait{j} == {P});
`elsif F3_STRONG
assign {n}arready = room{j};
assign {n}awready = aw_n{j} < 3;
assign {n}wready = aw_n{j} != 0;
`elsif NO_F3
assign {n}arready = room{j} && want_ar{j};
assign {n}awready = (aw_n{j} < 3) && want_aw{j};
assign {n}wready = (aw_n{j} != 0) && want_w_t{j};
`else
assign {n}arready = room{j} && (want_ar{j} || ar_wait{j} == {P});
assign {n}awready = (aw_n{j} < 3) && (want_aw{j} || aw_wait{j} == {P});
assign {n}wready = (aw_n{j} != 0) && (want_w_t{j} || wt_wait{j} == {P});
`endif
assign {n}rvalid = rv{j};
{f"assign {n}rid = rid{j}[cur{j}];" if has('rid') else f"// {n}rid: no port"}
{f"assign {n}rlast = left{j}[cur{j}] == 0;" if has('rlast') else f"// {n}rlast: no port"}
assign {n}rresp = 2'd0;
assign {n}rdata = {data}'d0;
assign {n}bvalid = bv{j};
{f"assign {n}bid = bid_head{j};" if has('bid') else f"// {n}bid: no port"}
wire switched{j} = rv{j} && open{j}[cur{j}] && |(open{j} & ~({entries}'d1 << cur{j}));
assign {n}bresp = 2'd0;
wire ar_take{j} = {n}arvalid && {n}arready;
`ifdef NO_F4
wire new_pick{j} = (!rv{j} || r_done{j}) && want_rv{j};
`elsif X2_BROKEN
// Target 0 offers no read word while one of its writes is open. It answers writes as always.
wire new_pick{j} = (!rv{j} || r_done{j}) && {"(aw_n0 == 0 && b_n0 == 0 && !bv0) && " if j == 0 else ""}(want_rv{j} || {forced});
`else
wire new_pick{j} = (!rv{j} || r_done{j}) && (want_rv{j} || {forced});
`endif
"""
    for row in rows:
        text += f"""always @* if (reset_n && new_pick{j}) assume (!(may{j}[{row}] && passed{j}[{row}] >= {PICKS}) || pick{j} == {row});
"""
    text += f"""
always @* if (reset_n && new_pick{j} && |may{j}) assume (pick_ok{j});
always @(posedge clk_main) begin
  if (!reset_n) begin
    open{j} <= 0; rv{j} <= 0; bv{j} <= 0; b_n{j} <= 0; aw_n{j} <= 0; clock{j} <= 0;
  end else begin
    if (ar_take{j}) begin
      open{j}[free{j}] <= 1; rid{j}[free{j}] <= {arid}; left{j}[free{j}] <= {arlen}; born{j}[free{j}] <= clock{j};
      clock{j} <= clock{j} + 1;
    end
    if (r_done{j}) begin
      rv{j} <= 0;
      if (left{j}[cur{j}] == 0) open{j}[cur{j}] <= 0; else left{j}[cur{j}] <= left{j}[cur{j}] - 1;
    end
    if (new_pick{j} && may{j}[pick{j}] && !(r_done{j} && pick{j} == cur{j} && left{j}[cur{j}] == 0)) begin
      rv{j} <= 1; cur{j} <= pick{j};
      for (ix{j} = 0; ix{j} < {entries}; ix{j} = ix{j} + 1)
        if (may{j}[ix{j}] && ix{j} != pick{j}) passed{j}[ix{j}] <= passed{j}[ix{j}] + 1;
      passed{j}[pick{j}] <= 0;
    end
    rv_wait{j} <= (|open{j} && !rv{j}) ? (rv_wait{j} == {Q} ? {Q} : rv_wait{j} + 1) : 0;
    ar_wait{j} <= ({n}arvalid && !{n}arready && room{j}) ? ar_wait{j} + 1 : 0;
    aw_wait{j} <= ({n}awvalid && !{n}awready && aw_n{j} < 3) ? aw_wait{j} + 1 : 0;
    wt_wait{j} <= ({n}wvalid && !{n}wready && aw_n{j} != 0) ? wt_wait{j} + 1 : 0;
    // Writes: AW opens, one W per AW in order (single beats), then B in order.
    if ({n}awvalid && {n}awready) begin awq{j}[0] <= {awid}; awq{j}[1] <= awq{j}[0]; awq{j}[2] <= awq{j}[1]; end
    aw_n{j} <= aw_n{j} + ({n}awvalid && {n}awready) - ({n}wvalid && {n}wready && {wlast});
    if ({n}wvalid && {n}wready && {wlast}) begin
      bid{j}[0] <= awq{j}[aw_n{j} - 1]; bid{j}[1] <= bid{j}[0]; bid{j}[2] <= bid{j}[1];
    end
    b_n{j} <= b_n{j} + ({n}wvalid && {n}wready && {wlast}) - (bv{j} && {n}bready);
    if (bv{j} && {n}bready) bv{j} <= 0;
    else if (!bv{j} && b_n{j} != 0 && (want_bv{j} || bv_wait{j} == {Q})) begin
      bv{j} <= 1; bid_head{j} <= bid{j}[b_n{j} - 1];
    end
    bv_wait{j} <= (b_n{j} != 0 && !bv{j}) ? bv_wait{j} + 1 : 0;
  end
end
"""
    if ordered:
        text += f"""always @(posedge clk_main) begin
  if (!reset_n) locked{j} <= 0;
  else if (r_done{j}) locked{j} <= !{n}rlast;
end
"""
    return text


def quiet_counter(bound, history=False, name="quiet", idle="pending == 0"):
    """Keep every first failure. Values after it need no further counting."""
    if history and 0 < bound < 256:
        return (f"reg [{bound - 1}:0] {name} = 0;\n"
                f"always @(posedge clk_main) {name} <= (!reset_n || any_fire || {idle}) ? 0 : "
                f"(({name} << 1) | 1'b1);\n", f"!{name}[{bound - 1}]")
    bits = max(1, bound.bit_length())
    return (f"reg [{bits - 1}:0] {name} = 0;\n"
            f"always @(posedge clk_main) {name} <= (!reset_n || any_fire || {idle}) ? 0 : "
            f"({name} < {bound} ? {name} + 1 : {name});\n", f"{name} < {bound}")


def monitor(ports, sources, bound, history=False, per_source=False):
    """While anything is outstanding some handshake happens within bound cycles. Fairness makes the
    environment act within a few cycles and no path through the network is longer, so only a state
    waiting on itself stays silent. Sources issue a bounded number of requests of known length, so
    handshakes are finite and this bounds every request's answer."""
    fire = [f"({p[:-5]}valid && {p[:-5]}ready)" for p in ports if p.endswith('valid') and p[:-5] + 'ready' in ports]
    fire += [f"({p}valid && {p}ready)" for p in ()]
    text = f"\nwire any_fire = {' || '.join(fire)};\nwire [{len(sources) - 1}:0] pending;\n"
    for i in range(len(sources)):
        n = f'nl_i_s{i}_'
        accept_w = f"({n}awvalid && {n}awready)" if n + 'awvalid' in ports else "1'b0"
        answer_b = f"({n}bvalid && {n}bready)" if n + 'bvalid' in ports else "1'b0"
        text += f"""reg [3:0] out{i} = 0;
always @(posedge clk_main) if (reset_n)
  out{i} <= out{i} + ({n}arvalid && {n}arready) + {accept_w} - ({n}rvalid && {n}rready && {n}rlast) - {answer_b};
assign pending[{i}] = out{i} != 0;
"""
    if per_source:
        # The pending bits stay constant throughout a handshake-free interval.
        for i in range(len(sources)):
            counter, predicate = quiet_counter(bound, True, f'quiet_s{i}', f'!pending[{i}]')
            text += counter + f"always @* if (reset_n) PROGRESS_S{i}: assert ({predicate});\n"
    else:
        counter, predicate = quiet_counter(bound, history)
        text += counter + f"always @* if (reset_n) PROGRESS: assert ({predicate});\n"
    return text


def read_obligations(rule, ports, targets):
    """Ordered target behavior (X4) and single-burst outlet issue (X5)."""
    blocks = []
    for j in range(targets):
        bus = f'nl_t_t{j}_'
        if rule == 'X4':
            width = ports[bus + 'rid']
            blocks.append(f"""
reg burst{j} = 0;
reg [{width - 1}:0] burst_id{j} = 0;
always @(posedge clk_main) begin
  if (!reset_n) burst{j} <= 0;
  else if (r_done{j}) begin
    burst{j} <= !{bus}rlast;
    burst_id{j} <= {bus}rid;
  end
end
always @* if (reset_n && burst{j} && {bus}rvalid)
  X4_COHERENT_RID_T{j}: assert ({bus}rid == burst_id{j});
""")
            # Exercise a non-final transfer with a competing RID in the other row.
            witness = f"burst{j} && {bus}rvalid && (&open{j}) && rid{j}[0] != rid{j}[1]"
        else:
            assert rule == 'X5'
            blocks.append(f"""
always @* if (reset_n && |open{j})
  X5_ONE_OPEN_T{j}: assert (!ar_take{j});
""")
            witness = f"(|open{j}) && {bus}rvalid && {bus}arready"
        blocks.append(f"""(* keep *) wire witness{j} = reset_n && {witness};
always @* {rule}_ACTIVE_T{j}: cover (witness{j});
""")
    return ''.join(blocks)


def read_binding_obligations(manifest, sources):
    """Check the issuing ID table upstream of the two width converters."""
    blocks = []
    for i in range(sources):
        def value(key):
            return 'nl_internal_v' + str(manifest['signals'][f'source/s{i}/rr.{key}'])

        count, owner, push, dest = (value(key) for key in ('i0.count', 'i0.dest', 'push', 'dest'))
        blocks.append(f"""
always @(posedge clk_main) if (reset_n) begin
  X1_S{i}_ISSUE: assert (!({push} && |{count}) || {dest} == {owner});
  X1_S{i}_LOCK: assert (!$past(reset_n && (|{count})) || {owner} == $past({owner}));
  X1_S{i}_BUSY_T0: cover ({push} && (|{count}) && {owner} == 0);
  X1_S{i}_BUSY_T1: cover ({push} && (|{count}) && {owner} == 1);
end
""")
    return ''.join(blocks)


def one_target_obligations(mapping, shape_):
    """A single-ID reader cannot have open bus reads at both L7 targets."""
    assert shape_['name'] == 'L7_single_answer'
    layout = mapping['definition']['target_ids']['ports']
    blocks = []
    for i in range(len(shape_['sources'])):
        busy = []
        for j, target in enumerate(shape_['targets']):
            port = layout[f't{j}']
            assert port['fields'] == [dict(name='source_index', lsb=0, width=port['width'])]
            ids = [k for k, row in enumerate(port['sources']) if row['source'] == f's{i}']
            assert len(ids) == 1
            terms = [f"(open{j}[{k}] && rid{j}[{k}] == {port['width']}'d{ids[0]})"
                     for k in range(target['k'])]
            busy.append(f't{j}_open_s{i}')
            blocks.append(f"wire {busy[-1]} = {' || '.join(terms)};")
        assert len(busy) == 2
        blocks.append(f"always @* if (reset_n) X1_S{i}_ONE_TARGET: assert (!({busy[0]} && {busy[1]}));")
    return '\n'.join(blocks) + '\n'


def harness(shape_, mapping, bound, covers, cover_group=None, local_reads=None,
            per_source=False):
    ports = {p['name']: p['width'] for p in mapping['ports']}
    sources, targets = shape_['sources'], shape_['targets']
    bases = [0x1000 * j for j in range(len(targets))]
    head = """module nl_live(input wire clk_main);
""" if not shape_['gating'] else """module nl_live;
(* gclk *) wire global_clock;
reg clk_main = 0;
always @(posedge global_clock) clk_main <= !clk_main;
"""
    text = "`default_nettype none\n" + head + """reg started = 0;
always @(posedge clk_main) started <= 1;
wire reset_n = started;
"""
    for name, width in ports.items():
        if name not in ('clk_main', 'reset_n', 'test'):
            text += f"wire [{width - 1}:0] {name};\n"
    text += f"{mapping['module']} u_dut (.clk_main(clk_main), .reset_n(reset_n), .test(1'b0),\n"
    text += ",\n".join(f"  .{n}({n})" for n in ports if n not in ('clk_main', 'reset_n', 'test'))
    text += ");\n"
    for i, s in enumerate(sources):
        text += source_env(i, ports, bases, f"3'd{(s['w'] // 8).bit_length() - 1}", shape_['wrap'],
                           shape_['reads'], shape_['length'], shape_['slow'], shape_['write_beats'])
    for j, t in enumerate(targets):
        # Give the X5 responder room to accept a second AR if the DUT offers it.
        entries = 2 if local_reads == 'X5' else t['k']
        text += target_env(j, ports, entries, t.get('ordered', False))
    if local_reads:
        text += read_obligations(local_reads, ports, len(targets))
    else:
        text += monitor(ports, sources, bound, shape_['history'], per_source)
    if covers:
        def cover(label, predicate):
            if cover_group is None or label == cover_group or label.startswith(cover_group + '_'):
                return f"  {label}: cover ({predicate});\n"
            return ''

        text += """// Reachable with the fairness on: none of these may be assumed away.
always @(posedge clk_main) if (reset_n) begin
"""
        for i in range(len(sources)):
            text += cover(f'C_F1_{i}', f'r_block{i}')
        for i, s in enumerate(sources):
            if f'nl_i_s{i}_awvalid' in ports:
                text += cover(f'C_F2_{i}', f'w_owed{i} != 0 && !w_v{i}')
                break
        text += cover('C_F3', 'nl_t_t0_arvalid && !nl_t_t0_arready')
        text += cover('C_F4', 'switched0 && want_rv0 && rv0 && nl_t_t0_rready && !nl_t_t0_rlast')
        text += "end\n"
    text += "endmodule\n"
    if shape_['gating']:
        # The environment changes while the clock is low, so a gate latches what the flops see.
        # Choices constrained by an assumption (target selection and read row pick) drive only
        # posedge flops and never reach DUT ports combinationally; latching them at negedge would
        # freeze an earlier pick across state transitions and create an assumption dead-end.
        assumed_choice = re.compile(r'^(?:pick\d+|a[rw]_t\d+_new)$')

        def latched(m):
            width = m[1] or ''
            out = []
            for name in m[2].split(', '):
                if assumed_choice.match(name):
                    out.append(f"(* anyseq *) wire {width}{name};\n")
                else:
                    out.append(f"(* anyseq *) wire {width}{name}_any;\nreg {width}{name} = 0;\n"
                               f"always @(negedge clk_main) {name} <= {name}_any;\n")
            return ''.join(out)

        text = re.sub(r"\(\* anyseq \*\) wire (\[[^\]]*\] )?((?:\w+, )*\w+);\n", latched, text)
    return text


def release_at_last_only(rtl, mapping):
    """Each response output's release reads its candidates' last fragment and not their segment end.
    With separate paths the read response graph has the segments."""
    assign = re.compile(r'^assign (nl_internal_v\d+) = \((nl_internal_v\d+) ([&|]) (nl_internal_v\d+)\);$', re.M)
    binary = {m[1]: (m[2], m[3], m[4]) for m in assign.finditer(rtl)}
    patched = 0
    for store in mapping['network']['storage']:
        if not store['resource'].startswith(('graph/rsp/', 'graph/rrsp/')):
            continue
        _, _, tail = binary['nl_internal_v' + store['release'].split('/')[1]]
        for selected in binary[tail][0::2]:
            _, _, end = binary[selected]
            last, op, cut = binary[end]
            assert op == '|'
            rtl, n = re.subn(rf'^assign {end} = \({last} \| {cut}\);$', f'assign {end} = {last};', rtl, flags=re.M)
            assert n == 1
            patched += 1
    assert patched, 'hang fault did not bind'
    return rtl


def turn_stops_pieces(rtl, mapping):
    """Each word of a direction of a source with separate paths waits for the unit turn, not only a
    word that takes a unit: the stop of a direction loses its unit-taking term."""
    patched = 0
    for store in mapping['network']['storage']:
        if not re.fullmatch(r'source/\w+/read', store['resource']) or len(store['control']) < 6:
            continue
        # The pool's turn registers end the read engine's controls: hold, owner, last direction.
        hold = 'nl_internal_v' + store['control'][-3].removeprefix('value/')
        grants = re.findall(rf'^assign (nl_internal_v\d+) = \({hold} \? nl_internal_v\d+ : '
                            r'nl_internal_v\d+\);$', rtl, flags=re.M)
        if len(grants) != 2:
            continue
        for grant in grants:
            (denied,) = re.findall(rf'^assign (nl_internal_v\d+) = \(~{grant}\);$', rtl, flags=re.M)
            rtl, hits = re.subn(rf'^assign (nl_internal_v\d+) = \(nl_internal_v\d+ & {denied}\);$',
                                rf'assign \1 = {denied};', rtl, flags=re.M)
            assert hits == 1, 'unit turn mutation did not bind'
            patched += 1
    assert patched, 'no source with separate paths and a unit pool'
    return rtl


def gate_obligations(mapping, rtl):
    """SVA for the protocol gate on the merged-read target of L4."""
    gate = next(g for g in mapping['network']['clock_gates']
                if g.get('target') == 't0' and g.get('zone') == 'protocol')
    enable, idle, wake, remaining = (gate[k].replace('value/', 'nl_internal_v')
                                    for k in ('enable', 'idle', 'wake', 'remaining'))
    drivers = re.findall(rf'^\s+{remaining} <= (nl_internal_v\d+);$', rtl, flags=re.M)
    assert len(drivers) == 1, 'gate countdown state driver did not bind'
    next_remaining = drivers[0]
    return f"""
always @(posedge clk_main) if (reset_n) begin
  X7_ENABLE: assert ((!{wake} && {remaining} == 0) || {enable});
  X7_BUS_WAKE: assert ((!nl_t_t0_rvalid && !nl_t_t0_bvalid) || {enable});
  X7_RELOAD: assert (({idle} && !{wake}) || {next_remaining} == 2'd2);
  X7_COUNTDOWN: assert (!{idle} || {wake} ||
    {next_remaining} == ({remaining} == 0 ? 2'd0 : {remaining} - 2'd1));
  X7_WAKE_REACHED: cover ({remaining} == 0 && {wake});
end
"""


def generate_network(cli, work, shape_, manifest=False):
    gen = work / 'gen'
    (work / 'in.yaml').write_text(json.dumps(shape_['config']))
    subprocess.run([cli, 'generate', work / 'in.yaml', '--out-dir', gen,
                    *(['--verify-manifest'] if manifest else [])], check=True,
                   stdout=subprocess.DEVNULL)
    mapping = json.loads(next(gen.glob('*.map.json')).read_text())
    rtl = (gen / (mapping['module'] + '.v')).read_text()
    return gen, mapping, rtl


def outlet_cutpoints(manifest, targets):
    """Disconnect the incoming request and outgoing response ready at each tested outlet."""
    channels = {ch['name']: ch for ch in manifest['channels']}
    values = set()
    for j in range(targets):
        req = channels[f'link/req/req_node0>t{j}/out']
        rsp = channels[f'link/rsp/t{j}>rsp_node0/in']
        values.update((req['valid'], rsp['ready']))
        values.update(f['value'] for f in req['fields'] if f['value'] is not None)
    return [f"{manifest['module']}/nl_internal_v{v}" for v in sorted(values)]


def check_local_reads(args):
    rule = args.local_reads
    shape_ = SHAPES[{'X4': 'L11_ordered_reads', 'X5': 'L3_one_burst'}[rule]]
    gen, mapping, rtl = generate_network(args.cli, args.work, shape_, manifest=rule == 'X5')
    top = harness(shape_, mapping, args.bound, False, local_reads=rule)
    (args.work / 'top.sv').write_text(top)
    cells = [p for p in sorted(gen.glob('*.v')) if p.stem != mapping['module']]
    (args.work / 'design.v').write_text(rtl + ''.join(p.read_text() for p in cells))
    targets = len(shape_['targets'])
    cuts = []
    if rule == 'X5':
        manifest = json.loads((gen / (mapping['module'] + '.verify_manifest.json')).read_text())
        cuts = outlet_cutpoints(manifest, targets)
    return prove_local_reads(args.work, args.yosys, targets, cuts, args.limit)


def prove_local_reads(work, yosys, targets, cuts, limit):
    deadline = time.monotonic() + limit
    # Newer frontends represent immediate assertions as $check until lowering.
    help_text = subprocess.check_output([yosys, '-Q', '-T', '-p', 'help chformal'], text=True, timeout=limit)
    lower = 'chformal -lower' if '-lower' in help_text else ''
    prepare = f"""prep -top nl_live -flatten
{lower}
chformal -cover -remove
memory_map
opt -full
async2sync
dffunmap
opt_clean -purge
select -assert-count {targets} t:$assert
"""
    # Every concrete trace is still possible with arbitrary values on these wires.
    # Reachability below reloads the connected design and all its assumptions.
    cut = ''
    if cuts:
        wires = ' '.join(cuts)
        cut = f'select -assert-count {len(cuts)} {wires}\ncutpoint {wires}\n'
    script = f"""read_verilog -formal design.v
read_verilog -formal -sv top.sv
hierarchy -top nl_live
proc
design -save concrete
{cut}{prepare}chformal -assume -remove
setattr -unset keep
opt_clean -purge
techmap
opt -fast
dffunmap
setundef -undriven -anyseq
aigmap
opt_clean
write_aiger -zinit safety.aig
design -load concrete
{prepare}"""
    # Keep the fairness assumptions for each witness. Safety above allows arbitrary stalls.
    for j in range(targets):
        script += f'sat -set-assumes -seq 8 -prove-skip 7 -falsify -prove witness{j} 0\n'
    (work / 'local.ys').write_text(script)
    subprocess.run([yosys, '-Q', '-T', '-l', 'local.log', '-s', 'local.ys'],
                   cwd=work, stdout=subprocess.DEVNULL, check=True, timeout=deadline - time.monotonic())
    abc = next((path for name in ('yosys-abc', 'berkeley-abc', 'abc')
                if (path := shutil.which(name))), None)
    if abc is None:
        raise RuntimeError('ABC is required for the local read proofs')
    result = subprocess.run([abc, '-c', 'read_aiger safety.aig; strash; orpos; dc2; pdr'],
                            cwd=work, capture_output=True, text=True, check=True, timeout=deadline - time.monotonic())
    (work / 'proof.log').write_text(result.stdout + result.stderr)
    if not re.search(r'^Property proved\.', result.stdout, re.M):
        raise RuntimeError(f'Local read proof did not close. See {work / "proof.log"}')
    return 0


def run_case(case, args):
    name, shape_name, fault, defines, mode, depth, want = case
    depth = depth or args.depth
    shape_ = SHAPES[shape_name]
    work = args.work / name
    work.mkdir(parents=True)
    one_target = getattr(args, 'one_target', False)
    if one_target and name != 'L7_held_prove':
        raise ValueError('--one-target requires L7_held_prove')
    gen, mapping, rtl = generate_network(args.cli, work, shape_, manifest=one_target)
    if fault == 'no_upgrade':
        control = mapping['network']['formal']['sources']['s0']['marker_valid']
        wire = 'nl_internal_v' + control.removeprefix('value/')
        rtl, hits = re.subn(rf'^    {wire} <= nl_internal_v\d+;$',
                            f"    {wire} <= 1'b0;", rtl, flags=re.M)
        assert hits == 1, 'upgrade mutation did not bind'
    elif fault == 'x7_gate_wake':
        gate = next((g for g in mapping['network'].get('clock_gates', [])
                     if g.get('target') == 't0' and g.get('zone') == 'protocol'), None)
        assert gate is not None, 't0 protocol clock gate not found'
        enable = 'nl_internal_v' + gate['enable'].removeprefix('value/')
        rtl, hits = re.subn(rf'^assign {enable} = .+?;$', f"assign {enable} = 1'b0;", rtl, flags=re.M)
        assert hits == 1, 'clock-gate wake mutation did not bind'
    elif fault == 'piece_turn':
        rtl = turn_stops_pieces(rtl, mapping)
    elif fault is True:
        rtl = release_at_last_only(rtl, mapping)
    if one_target:
        manifest = json.loads((gen / (mapping['module'] + '.verify_manifest.json')).read_text())
        assert rtl.count('endmodule') == 1
        rtl = rtl.replace('endmodule', read_binding_obligations(manifest, len(shape_['sources'])) + 'endmodule')
    if getattr(args, 'local_gate', False):
        assert shape_name == 'L4_gated_merge' and rtl.count('endmodule') == 1
        rtl = rtl.replace('endmodule', gate_obligations(mapping, rtl) + 'endmodule')
    if shape_name == 'L8_upgrade' and mode == 'cover':
        anchors = mapping['network']['formal']['sources']['s0']
        value = lambda key: 'nl_internal_v' + anchors[key].removeprefix('value/')
        marker = 'endmodule'
        assert rtl.count(marker) == 1
        observe = (f"always @(posedge clk_main) if (reset_n) begin UPGRADE_REACHED: "
                   f"cover ({value('marker_valid')} && {value('request_upgrade')} && "
                   f"{value('request_ready')}); end\n")
        rtl = rtl.replace(marker, observe + marker)
    design = rtl
    for cell in sorted(gen.glob('nocloom_*.v')):
        if cell.name != mapping['module'] + '.v':
            design += '\n' + cell.read_text()
    (work / 'design.v').write_text(design)
    # Each positive group retains its original cover. Stronger-form controls
    # check their own covers without finding unrelated witnesses first.
    strong = [d.removesuffix('_STRONG') for d in defines if d.endswith('_STRONG')]
    assert len(strong) <= 1
    group = 'C_' + strong[0] if mode == 'cover' and strong else None
    if name.startswith('L2_covers_'):
        group = 'C_' + name.removeprefix('L2_covers_')
        assert group in FAIR_COVERS
    top = harness(shape_, mapping, args.bound, mode == 'cover' and shape_name != 'L8_upgrade', group,
                  per_source=getattr(args, 'per_source', False))
    if one_target:
        top = top.replace('endmodule', one_target_obligations(mapping, shape_) + 'endmodule')
    expected_unreached = set(re.findall(r'\b(C_F\w+): cover', top)) if strong else set()
    assert not strong or expected_unreached, 'strong fairness cover did not bind'
    if shape_name == 'L8_upgrade' and mode == 'cover':
        # A legal directed witness. The bounded safety task leaves these choices free.
        choices = ('new_ar0 && new_aw0 && want_w0 && want_r0 && want_b0',
                   'ar_t0_new == 0 && aw_t0_new == 0 && new_id0 == ar_sent0[0]',
                   'want_ar0 && want_aw0 && want_w_t0 && want_rv0 && want_bv0')
        directed = 'always @* if(reset_n) begin ' + ''.join(
            f'assume({choice});' for choice in choices) + 'end\n'
        top = top.replace('endmodule', directed + 'endmodule')
    (work / 'top.sv').write_text(''.join(f'`define {d}\n' for d in defines) + top)
    if mode == 'prove':
        if args.engine == 'abc' and not shape_['gating']:
            engine = 'abc pdr -l'
            options = 'aigsmt z3\n'
            depth_line = ''
        else:
            engine = 'smtbmc z3'
            options = ''
            depth_line = f'depth {depth}\n'
    else:
        engine = {'bmc': 'abc bmc3' if args.engine == 'abc' else 'smtbmc z3',
                  'cover': 'smtbmc z3'}[mode]
        if mode == 'cover' and want == 'pass':
            engine = 'smtbmc --unroll z3'
        options = 'aigsmt z3\n' if mode == 'bmc' and args.engine == 'abc' else ''
        depth_line = f'depth {depth}\n'
    if shape_['gating']:
        options += 'multiclock on\n'
        if depth_line:
            depth *= 2
            depth_line = f'depth {depth}\n'
    # Flatten these models before pruning so unused child ports do not
    # remain in the SMT model used for witnesses and counterexamples.
    flatten = mode == 'cover' or shape_['history']
    prep = 'prep -top nl_live' + (' -flatten\nopt_clean -purge' if flatten else '')
    (work / 'live.sby').write_text(
        f"[options]\nmode {mode}\n{depth_line}{options}\n[engines]\n{engine}\n\n[script]\n"
        f"read_verilog -formal design.v\nread -formal top.sv\n{prep}\n\n"
        "[files]\ndesign.v\ntop.sv\n")
    begin = time.monotonic()
    try:
        r = subprocess.run(['sby', 'live.sby'], cwd=work, capture_output=True, text=True,
                           timeout=args.limit)
        got = 'pass' if r.returncode == 0 else 'fail' if r.returncode == 2 else f'error{r.returncode}'
        log = r.stdout
    except subprocess.TimeoutExpired as e:
        got, log = 'timeout', ''
    if mode == 'cover' and want == 'pass' and got == 'pass':
        pattern = r'\b(\w+):\s*cover\s*\('
        labels = {'nl_live.' + label for label in re.findall(pattern, top)}
        labels.update('nl_live.u_dut.' + label for label in re.findall(pattern, design))
        reached = cover_locations(log, True)
        if not labels or reached != labels:
            got = 'unrelated coverage'
    if fault == 'no_upgrade' and got == 'fail':
        if cover_locations(log, False) != {'nl_live.u_dut.UPGRADE_REACHED'}:
            got = 'unrelated failure'
    if expected_unreached and got == 'fail':
        if cover_locations(log, False) != {'nl_live.' + label for label in expected_unreached}:
            got = 'unrelated failure'
    took = time.monotonic() - begin
    (work / 'sby.log').write_text(log)
    return dict(name=name, shape=shape_name, want=want, got=got, seconds=took,
                mode=mode, depth=depth, limit=args.limit)


D = 0  # use --depth, which bounds the check and is not the longest run of every shape
PASS, CEX = 'pass', 'fail'
FAIR_COVERS = ('C_F1_0', 'C_F1_1', 'C_F2_0', 'C_F3', 'C_F4')
CASES = [
    ('L1_prove', 'L1_plain', False, [], 'bmc', D, PASS),
    ('L1_hang', 'L1_plain', True, [], 'bmc', D, CEX),
    ('L2_prove', 'L2_read_write', False, [], 'bmc', D, PASS),
    ('L2s_prove', 'L2s_read_write', False, [], 'bmc', D, PASS),
    ('L2_hang', 'L2_read_write', True, [], 'bmc', D, CEX),
    ('L2s_hang', 'L2s_read_write', True, [], 'bmc', D, CEX),
    *[(f'L2_covers_{label[2:]}', 'L2_read_write', False, [], 'cover', 14, PASS)
      for label in FAIR_COVERS],
    ('L3_prove', 'L3_one_burst', False, [], 'bmc', D, PASS),
    ('L4_depth12_weak_prove', 'L4_gated_merge', False, [], 'bmc', 12, PASS),
    ('L5_depth38_prove', 'L5_long_wrap', False, [], 'bmc', 38, PASS),
    ('L6_prove', 'L6_single_id', False, [], 'bmc', D, PASS),
    ('L6_multi_hop_prove', 'L6_multi_hop', False, [], 'bmc', D, PASS),
    ('L6_hang', 'L6_single_id', True, [], 'bmc', D, CEX),
    ('L6_multi_hop_hang', 'L6_multi_hop', True, [], 'bmc', D, CEX),
    ('L7_prove', 'L7_single_answer', False, [], 'bmc', D, PASS),
    ('L7s_prove', 'L7s_single_answer', False, [], 'bmc', D, PASS),
    # One target answers such a source at a time: the hang fault leaves it no closed wait.
    ('L7_held_prove', 'L7_single_answer', True, [], 'bmc', D, PASS),
    ('L7s_held_prove', 'L7s_single_answer', True, [], 'bmc', D, PASS),
    ('L8_upgrade_depth32_prove', 'L8_upgrade', False, [], 'bmc', 32, PASS),
    ('L8_upgrade_cover', 'L8_upgrade', False, [], 'cover', 40, PASS),
    ('L8_upgrade_missing_cover', 'L8_upgrade', 'no_upgrade', [], 'cover', 40, CEX),
    ('L8_depth18_weak_prove', 'L8_merged_contexts', False, [], 'bmc', 18, PASS),
    # Reads of several IDs behind a merge: the merge's stored word and its waits.
    ('L9_prove', 'L9_merged_reads', False, [], 'bmc', D, PASS),
    ('L9_hang', 'L9_merged_reads', True, [], 'bmc', D, CEX),
    # Separate paths with a joined target: the write packet's later beat passes while a read head
    # keeps the unit turn. With the turn on every word the two wait for each other.
    ('L10_prove', 'L10_joined_write', False, [], 'bmc', D, PASS),
    ('L10_piece_turn_hang', 'L10_joined_write', 'piece_turn', [], 'bmc', D, CEX),
    ('L11_prove', 'L11_ordered_reads', False, [], 'bmc', D, PASS),
    # A needed assumption: without it the same RTL stalls for ever under the environment.
    ('F1_needed', 'L1_plain', False, ['NO_F1'], 'bmc', D, CEX),
    ('F2_needed', 'L1_plain', False, ['NO_F2'], 'bmc', D, CEX),
    ('F3_needed', 'L1_plain', False, ['NO_F3'], 'bmc', D, CEX),
    ('F4_needed', 'L1_plain', False, ['NO_F4'], 'bmc', D, CEX),
    # An assumption too strong: the state it must leave reachable is gone, or the hang is hidden.
    ('F1_strong_kills_cover', 'L2_read_write', False, ['F1_STRONG'], 'cover', 14, CEX),
    ('F2_strong_kills_cover', 'L2_read_write', False, ['F2_STRONG'], 'cover', 14, CEX),
    ('F3_strong_kills_cover', 'L2_read_write', False, ['F3_STRONG'], 'cover', 14, CEX),
    ('F4_strong_kills_cover', 'L2_read_write', False, ['F4_STRONG'], 'cover', 14, CEX),
    # Exclusion controls. X3_one_way: source 0 takes no read word while one of its writes is
    # open, and the network keeps the write response behind a read, so it stalls.
    # X2_one_way: target 0 sends no read word while one of its writes is open. No wait of the
    # network leads from a write back to a read, so progress stays, as the graph says.
    ('X2_one_way', 'L9_merged_reads', 'x2_target_one_way', ['X2_BROKEN'], 'bmc', D, PASS),
    ('X3_one_way', 'L2_read_write', 'x3_source_one_way', ['X3_BROKEN'], 'bmc', D, CEX),
    ('X7_broken', 'L4_gated_merge', 'x7_gate_wake', [], 'bmc', 16, CEX),
]

# The check of each exclusion with its condition broken. A control expects a counterexample,
# except for the exclusions in ONE_WAY_PROGRESS, whose one-way fault keeps progress.
EXCLUSION_CONTROLS = {
    'X1': 'L6_hang',
    'X2': 'X2_one_way',
    'X3': 'X3_one_way',
    'X4': 'L2_hang',
    'X5': 'L2_hang',
    'X6': 'L1_hang',
    'X7': 'X7_broken',
}
ONE_WAY_PROGRESS = {'X2'}


# Machine-readable proof status for every dependency exclusion (X1 to X7).
# Each entry names the liveness shape and public sby case. None of these shapes
# converges under sby mode prove (abc pdr or smtbmc z3) within CI budgets, so
# every public check stays bounded (bmc) and is recorded as bounded in the manuals.
EXCLUSION_PROOFS = [
    dict(rule='X1', paths='shared', shape='L7_single_answer', case='L7_held_prove',
         public_mode='bmc', depth=24, bound=10, unbounded_public=False),
    dict(rule='X1', paths='separate', shape='L7s_single_answer', case='L7s_held_prove',
         public_mode='bmc', depth=24, bound=10, unbounded_public=False),
    dict(rule='X2', paths='shared', shape='L2_read_write', case='L2_prove',
         public_mode='bmc', depth=24, bound=10, unbounded_public=False),
    dict(rule='X2', paths='separate', shape='L2s_read_write', case='L2s_prove',
         public_mode='bmc', depth=24, bound=10, unbounded_public=False),
    dict(rule='X3', paths='shared', shape='L2_read_write', case='L2_prove',
         public_mode='bmc', depth=24, bound=10, unbounded_public=False),
    dict(rule='X3', paths='separate', shape='L2s_read_write', case='L2s_prove',
         public_mode='bmc', depth=24, bound=10, unbounded_public=False),
    dict(rule='X4', paths='shared', shape='L11_ordered_reads', case='L11_prove',
         public_mode='bmc', depth=24, bound=10, unbounded_public=False),
    dict(rule='X5', paths='shared', shape='L3_one_burst', case='L3_prove',
         public_mode='bmc', depth=24, bound=10, unbounded_public=False),
    dict(rule='X6', paths='separate', shape='L10_joined_write', case='L10_prove',
         public_mode='bmc', depth=24, bound=10, unbounded_public=False),
    dict(rule='X7', paths='shared', shape='L4_gated_merge', case='L4_depth12_weak_prove',
         public_mode='bmc', depth=12, bound=10, unbounded_public=False),
]


def selftest(args):
    """Check cover result binding, prove-mode sby generation and exclusion proof records."""
    from unittest.mock import patch

    for history in (False, True):
        counter, predicate = quiet_counter(256, history, 'quiet_s0', '!pending[0]')
        assert 'reg [8:0] quiet_s0' in counter and predicate == 'quiet_s0 < 256'
    real_run = subprocess.run
    controls = [c for c in CASES if c[0].startswith('F') and c[0].endswith('_kills_cover')]
    assert len(controls) == 4
    root = args.work / f'selftest-{time.time_ns()}'
    for case in controls:
        group = case[3][0].removesuffix('_STRONG')
        labels = [f'C_{group}_{i}' for i in range(2)] if group == 'F1' else (
            ['C_F2_0'] if group == 'F2' else [f'C_{group}'])
        unrelated = 'C_F4' if group != 'F4' else 'C_F3'
        trials = [(labels, 2, 'fail'), ([unrelated], 2, 'unrelated failure'),
                  (labels, 1, 'error1')]
        if group == 'F1':
            trials.append((labels[:1], 2, 'unrelated failure'))
        for index, (unreached, rc, want) in enumerate(trials):
            def run(command, **kwargs):
                if command[0] != 'sby':
                    return real_run(command, **kwargs)
                log = '\n'.join('Unreached cover statement at nl_live.' + label
                                for label in unreached)
                return subprocess.CompletedProcess(command, rc, stdout=log, stderr='')

            opts = argparse.Namespace(cli=args.cli.resolve(), work=root / f'{group}-{index}',
                                   bound=10, depth=24, engine='abc', limit=1200)
            with patch.object(subprocess, 'run', side_effect=run):
                row = run_case(case, opts)
            assert row['got'] == want, (case[0], unreached, row, want)
    for positive in (c for c in CASES if c[0].startswith('L2_covers_')):
        labels = ['C_' + positive[0].removeprefix('L2_covers_')]
        trials = [(labels, 'pass'), (labels[:-1], 'unrelated coverage'),
                  (labels + ['UNRELATED'], 'unrelated coverage')]
        for index, (reached, want) in enumerate(trials):
            def run(command, **kwargs):
                if command[0] != 'sby':
                    return real_run(command, **kwargs)
                log = '\n'.join('Reached cover statement in step 10 at nl_live: ' + label for label in reached)
                return subprocess.CompletedProcess(command, 0, stdout=log, stderr='')

            opts = argparse.Namespace(cli=args.cli.resolve(), work=root / f'{positive[0]}-{index}',
                                      bound=10, depth=24, engine='abc', limit=1200)
            with patch.object(subprocess, 'run', side_effect=run):
                row = run_case(positive, opts)
            assert row['got'] == want, (reached, row, want)
    upgrade = next(c for c in CASES if c[0] == 'L8_upgrade_cover')
    for index, (label, want) in enumerate((('u_dut.UPGRADE_REACHED', 'pass'),
                                          ('UPGRADE_REACHED', 'unrelated coverage'),
                                          ('other.UPGRADE_REACHED', 'unrelated coverage'),
                                          ('UNRELATED', 'unrelated coverage'))):
        def run(command, **kwargs):
            if command[0] != 'sby':
                return real_run(command, **kwargs)
            log = 'Reached cover statement in step 21 at nl_live: ' + label
            return subprocess.CompletedProcess(command, 0, stdout=log, stderr='')

        opts = argparse.Namespace(cli=args.cli.resolve(), work=root / f'upgrade-{index}',
                                  bound=10, depth=24, engine='abc', limit=1200)
        with patch.object(subprocess, 'run', side_effect=run):
            row = run_case(upgrade, opts)
        assert row['got'] == want, (label, row, want)
    # Verify unbounded prove mode builds a valid sby script for both abc pdr and smtbmc z3.
    case_map = {c[0]: c for c in CASES}
    for rec in EXCLUSION_PROOFS:
        if rec['public_mode'] == 'none':
            assert rec['shape'] is None and rec['case'] is None and not rec['unbounded_public'], rec
            continue
        assert rec['shape'] in SHAPES, rec
        assert rec['case'] in case_map, rec
        entry = case_map[rec['case']]
        assert entry[1] == rec['shape'] and entry[4] == rec['public_mode'], (rec, entry)
        assert rec['unbounded_public'] == (rec['public_mode'] == 'prove'), rec
    assert set(EXCLUSION_CONTROLS) == {f'X{i}' for i in range(1, 8)}
    for rule, cname in EXCLUSION_CONTROLS.items():
        want = PASS if rule in ONE_WAY_PROGRESS else CEX
        assert cname in case_map and case_map[cname][6] == want, (rule, cname)
    # Verify the X7 clock-gate wake fault binds on L4_gated_merge without running sby.
    def run_x7(command, **kwargs):
        if command[0] != 'sby':
            return real_run(command, **kwargs)
        return subprocess.CompletedProcess(command, 2, stdout='FAIL\n', stderr='')

    opts_x7 = argparse.Namespace(cli=args.cli.resolve(), work=root / 'x7-bind',
                                 bound=10, depth=24, engine='abc', limit=1200, local_gate=True)
    with patch.object(subprocess, 'run', side_effect=run_x7):
        row_x7 = run_case(case_map['X7_broken'], opts_x7)
    assert row_x7['got'] == 'fail', row_x7
    x7_top = (root / 'x7-bind' / 'X7_broken' / 'top.sv').read_text(encoding='utf-8')
    assert 'if (open0[ix0]) begin' in x7_top and '(* anyseq *) wire [0:0] pick0;\n' in x7_top
    assert 'always @(negedge clk_main) want_r0 <= want_r0_any;' in x7_top
    assert 'pick0_any' not in x7_top and 'ar_t0_new_any' not in x7_top
    x7_rtl = (root / 'x7-bind' / 'X7_broken' / 'design.v').read_text(encoding='utf-8')
    for obligation in ('ENABLE', 'BUS_WAKE', 'RELOAD', 'COUNTDOWN', 'WAKE_REACHED'):
        assert x7_rtl.count(f'X7_{obligation}:') == 1
    # The held-grant experiment keeps both target ID decoders and both source monitors.
    opts = argparse.Namespace(cli=args.cli.resolve(), work=root / 'per-source', bound=10, depth=24,
                              engine='abc', limit=1200, per_source=True, one_target=True)
    with patch.object(subprocess, 'run', side_effect=run_x7):
        run_case(case_map['L7_held_prove'], opts)
    split = (opts.work / 'L7_held_prove/top.sv').read_text()
    for i in range(2):
        assert split.count(f'PROGRESS_S{i}: assert') == split.count(f'X1_S{i}_ONE_TARGET: assert') == 1
        assert f'any_fire || !pending[{i}]' in split
    assert 'PROGRESS: assert' not in split
    for eng, gating_shape, want_engine in (('abc', 'L1_plain', 'abc pdr -l'),
                                           ('z3', 'L1_plain', 'smtbmc z3'),
                                           ('abc', 'L4_gated_merge', 'smtbmc z3')):
        def run_prove(command, **kwargs):
            if command[0] != 'sby':
                return real_run(command, **kwargs)
            return subprocess.CompletedProcess(command, 0, stdout='PASS\n', stderr='')

        prove_work = root / f'prove-{eng}-{gating_shape}'
        opts = argparse.Namespace(cli=args.cli.resolve(), work=prove_work,
                                  bound=10, depth=24, engine=eng, limit=1200)
        with patch.object(subprocess, 'run', side_effect=run_prove):
            row = run_case((f'P_{eng}', gating_shape, False, [], 'prove', D, PASS), opts)
        sby_txt = (prove_work / f'P_{eng}' / 'live.sby').read_text(encoding='utf-8')
        assert row['got'] == 'pass' and 'mode prove' in sby_txt and want_engine in sby_txt, sby_txt
    print('LIVENESS DRIVER PASS')
    return 0


def check_quiet_counters(root):
    root.mkdir(parents=True)
    # Check the actual counter constructor against the original eight-bit
    # monitor for arbitrary reset and activity, including after a failure.
    for history, broken in ((False, False), (False, True), (True, False), (True, True)):
        kind = 'history' if history else 'binary'
        folder = root / (kind + ('_wrong_bound' if broken else '_equal'))
        folder.mkdir()
        counter, predicate = quiet_counter(10, history)
        (folder / 'formal.v').write_text(f"""module nl_quiet_check(input clk_main, input reset_n, input any_fire, input pending);
{counter}
reg [7:0] old_quiet=0;
reg old_bad=0, new_bad=0;
always @(posedge clk_main) begin
  old_quiet<=(!reset_n || any_fire || pending==0) ? 0 : old_quiet+1;
  old_bad<=old_bad || (reset_n && old_quiet>={11 if broken else 10});
  new_bad<=new_bad || (reset_n && !({predicate}));
end
always @* PREFIX_FAILURE_EQUAL: assert(old_bad==new_bad);
endmodule
""")
        (folder / 'task.sby').write_text(
            '[options]\nmode prove\ntimeout 30\naigsmt z3\n[engines]\nabc pdr -l\n'
            '[script]\nread -formal formal.v\nprep -top nl_quiet_check\n[files]\nformal.v\n')
        result = subprocess.run(['sby', 'task.sby'], cwd=folder, capture_output=True,
                          text=True, timeout=60)
        log = result.stdout + result.stderr
        (folder / 'run.log').write_text(log)
        status = (folder / 'task/status').read_text().split()[0]
        assert status == ('FAIL' if broken else 'PASS') and result.returncode == (2 if broken else 0)
        if broken:
            assert 'failed assertion nl_quiet_check.PREFIX_FAILURE_EQUAL' in log
            assert list((folder / 'task').rglob('*.vcd'))


def split_cover_budgets(rows, limit):
    members = [r for r in rows if r['name'].startswith('L2_covers_') and r['want'] == PASS]
    if len(members) != len(FAIR_COVERS):
        return []
    seconds = sum(r['seconds'] for r in members)
    accepted = seconds <= limit and all(r['got'] == PASS for r in members)
    return [dict(task='L2_covers', seconds=seconds, limit=limit,
                 status='PASS' if accepted else 'FAIL')]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--cli', type=Path, required=True)
    ap.add_argument('--work', type=Path, required=True)
    ap.add_argument('--only', default='')
    ap.add_argument('--self-test', action='store_true')
    ap.add_argument('--one-target', action='store_true',
                    help='Check the source ID bindings and target-side ownership on L7 with held grants')
    ap.add_argument('--per-source', action='store_true',
                    help='Check one quiet-window progress assertion per initiator')
    ap.add_argument('--local-reads', choices=('X4', 'X5'),
                    help='Prove the target read invariant and reach its antecedent on each port')
    ap.add_argument('--yosys', default='yosys')
    ap.add_argument('--local-gate', action='store_true',
                    help='Check the merged-read target clock gate in an L4 case')
    ap.add_argument('--bound', type=int, default=10)
    ap.add_argument('--depth', type=int, default=24)
    ap.add_argument('--limit', type=int, default=1200)
    ap.add_argument('--engine', choices=('abc', 'z3'), default='abc')
    ap.add_argument('--prove', action='store_true',
                    help='Run selected *_prove cases in sby prove (unbounded) mode')
    # Require each selected case to produce a counterexample, for fault-injected RTL.
    ap.add_argument('--expect-fail', action='store_true')
    ap.add_argument('--write-shapes', type=Path,
                    help='Write the definition of every shape into this directory and stop')
    args = ap.parse_args()
    if args.bound < 1 or args.limit < 1 or args.depth < 1:
        ap.error('--bound, --limit and --depth must be positive')
    if args.local_reads and (args.engine != 'abc' or args.bound != 10 or args.depth != 24):
        ap.error('--local-reads uses ABC PDR and a fixed eight-step reachability check')
    if args.local_reads and (args.only or args.prove or args.expect_fail or args.per_source
                             or args.local_gate or args.one_target or args.self_test or args.write_shapes):
        ap.error('--local-reads is a separate proof and witness check')
    if args.one_target and not args.only:
        args.only = '^L7_held_prove$'
    if args.local_gate and not args.only:
        args.only = '^L4_depth12_weak_prove$'
    args.cli = args.cli.resolve()
    args.work = args.work.resolve()
    args.work.mkdir(parents=True, exist_ok=True)
    if args.write_shapes:
        args.write_shapes.mkdir(parents=True, exist_ok=True)
        for name, shape_ in sorted(SHAPES.items()):
            (args.write_shapes / (name + '.yaml')).write_text(json.dumps(shape_['config']) + '\n')
        return 0
    if args.self_test:
        return selftest(args)
    args.work = args.work / f'run-{time.time_ns()}'
    if args.local_reads:
        args.work.mkdir()
        return check_local_reads(args)
    if not args.only or re.search(args.only, 'L1_prove'):
        check_quiet_counters(args.work / 'counter_contracts')
    rows = []
    for case in CASES:
        if args.only and not re.search(args.only, case[0]):
            continue
        if args.prove and case[4] == 'bmc' and case[6] == PASS:
            case = (case[0], case[1], case[2], case[3], 'prove', case[5], case[6])
        row = run_case(case, args)
        if args.expect_fail:
            row['want'] = CEX
        print(f"LIVENESS {row['name']}: want {row['want']} got {row['got']} {row['seconds']:.1f} s", flush=True)
        rows.append(row)
    budgets = split_cover_budgets(rows, args.limit)
    (args.work / 'budgets.json').write_text(json.dumps(budgets, indent=1) + '\n')
    for budget in budgets:
        print('COVER_BUDGET', budget['task'], budget['seconds'], budget['limit'], budget['status'])
    (args.work / 'exclusion_proofs.json').write_text(json.dumps(EXCLUSION_PROOFS, indent=1) + '\n')
    (args.work / 'results.json').write_text(json.dumps(rows, indent=1) + '\n')
    bad = [r for r in rows if r['want'] != r['got']] + [b for b in budgets if b['status'] != 'PASS']
    print('LIVENESS', 'FAIL' if bad else 'PASS', len(rows))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
