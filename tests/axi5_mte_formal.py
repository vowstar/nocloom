"""Formal proof of the AXI5 MTE two-part write response merge (IHI 0022 Issue L A12.2.6).

Proves on end-to-end generated Verilog for both single-outstanding (1 write context) and
multi-outstanding (2 write contexts, 2 IDs) write-only AXI5 standard networks that:
  1. Exactly one combined write response (BCOMP=1) leaves the initiator per write context.
  2. No write response leaves before either a combined B or both separate parts (Completion and
     Match, in either order) have arrived at the target for that write context.
  3. The merged initiator BRESP matches the target Completion BRESP, and BTAGMATCH matches the
     target Match result (Pass or Fail) for Match writes and None for non-Match writes.
Also covers combined B, Completion-first (with SLVERR+Pass), Match-first (with OKAY+Fail), and
interleaved multi-ID responses so no assertion holds vacuously.

The multi-outstanding proof also proves helper invariants over named registers of the network:
where the write of each ID is, which B parts its write slot has taken, which initiator context
owns it, and that the tied request fields keep their values. Without them the property checker
must find the relation between the two write slots and the trackers alone. The verification
fixture names those registers, and its Verilog must equal the generated Verilog. In this proof
the target may answer a write once its AW is accepted. The covers accept only traces where each
B follows the W beat of its write.
"""
import argparse
import json
import os
import signal
import subprocess
import tempfile
from pathlib import Path

from sim_engine import generated_rtl


def make_cfg(multi):
    cap = 2 if multi else 1
    id_w = 1 if multi else 0
    return dict(
        schema_version=10,
        name=f'axi5_mte_formal_{"multi" if multi else "single"}',
        address_width=12,
        clock_gating=False,
        reset_ports=[dict(name='reset_n')],
        clock_domains=[dict(name='main', clock_port='clk_main', reset_port='reset_n')],
        initiators=[dict(
            name='cpu', clock_domain='main', protocol='axi5', data_width=64,
            address_width=12, id_width=id_w, len_width=0, access='write_only',
            max_outstanding=cap, axi5=dict(mte='standard'))],
        targets=[dict(
            name='ram', clock_domain='main', protocol='axi5', data_width=64,
            address_width=12, id_width=id_w, len_width=4, access='write_only',
            max_outstanding=cap, attributes='amba', axi5=dict(mte='standard'),
            mappings=[dict(base='0x0', size='0x1000', local_address='0x0')])],
        transport=dict(data_width=64),
        connectivity='all',
        output=dict(backend='verilog', language='verilog_2001'))


# Named registers and nets of the multi-outstanding network that the helper invariants read
# (binding names of the verification fixture). A pipe's output fields follow its port order.
TARGET, SOURCE = 'burst_service/ram/w.', 'source/cpu/wr.'
B_PIPE, AW_PIPE = 'target/ram/pipe/b.', 'source/cpu/pipe/aw.'
PROBES = {
    # The initiator's AW pipe: the AW stays in it until its head word has left.
    'p_aw_full': AW_PIPE + 'spare', 'p_aw_id': AW_PIPE + 'output.field0',
    'p_aw_addr': AW_PIPE + 'output.field1', 'p_aw_len': AW_PIPE + 'output.field2',
    'p_aw_size': AW_PIPE + 'output.field3', 'p_aw_burst': AW_PIPE + 'output.field4',
    'p_aw_lock': AW_PIPE + 'output.field5', 'p_aw_cache': AW_PIPE + 'output.field6',
    'p_aw_prot': AW_PIPE + 'output.field7', 'p_aw_tagop': AW_PIPE + 'output.field8',
    # The initiator's write engine, its descriptor and its B stage.
    'p_state': SOURCE + 'state', 'p_tag': SOURCE + 'tag', 'p_poisoned': SOURCE + 'poisoned',
    'p_d_id': SOURCE + 'desc.id', 'p_d_addr': SOURCE + 'desc.addr',
    'p_d_len': SOURCE + 'desc.len', 'p_d_size': SOURCE + 'desc.size',
    'p_d_burst': SOURCE + 'desc.burst', 'p_d_lock': SOURCE + 'desc.lock',
    'p_d_cache': SOURCE + 'desc.cache', 'p_d_prot': SOURCE + 'desc.prot',
    'p_d_tagop': SOURCE + 'desc.tag_op',
    'p_b_full': SOURCE + 'b_full', 'p_b_id': SOURCE + 'rsp_id',
    # The target's AW stage, its response stage and its B pipe.
    'p_busy': TARGET + 'busy', 'p_aw_pending': TARGET + 'aw_pending', 'p_done': TARGET + 'done',
    'p_head_pending': TARGET + 'head_pending',
    'p_e_id': TARGET + 'descriptor.id', 'p_e_tag': TARGET + 'descriptor.tag',
    'p_r_full': TARGET + 'response_full', 'p_r_id': TARGET + 'rsp.id',
    'p_r_tag': TARGET + 'rsp.tag', 'p_r_code': TARGET + 'response',
    'p_r_match': TARGET + 'rsp.tag_match', 'p_r_spare': TARGET + 'response_spare',
    'p_pb_full': B_PIPE + 'spare', 'p_pb_resp': B_PIPE + 'output.field0',
    'p_pb_id': B_PIPE + 'output.field1', 'p_pb_comp': B_PIPE + 'output.field2',
    'p_pb_match': B_PIPE + 'output.field3',
}
for _k in (0, 1):
    # Initiator write context k and target write slot k.
    PROBES.update({f'p_c{_k}_valid': SOURCE + f's{_k}.valid',
                   f'p_c{_k}_match': SOURCE + f's{_k}.match'})
    PROBES.update({f'p_s{_k}_{f}': TARGET + f'slot{_k}.{f}'
                   for f in ('valid', 'id', 'tag', 'b_part', 'code')})
# Flags that stay zero: the network is write-only, it has one initiator, no write is split into
# packets and the target refuses no request.
IDLE = (
    [f'burst_service/ram/r.{f}' for f in ('full', 'spare', 'issue', 'slot0.valid',
                                          'slot1.valid')] +
    [f'source/cpu/rr.{f}' for f in ('state', 'rsp_full', 's0.valid', 's1.valid')] +
    [SOURCE + f for f in ('s0.poison', 's1.poison')] +
    [f'source/cpu/packets/r.{f}' for f in ('busy', 'word_full', 'pending', 'context0.used',
                                           'context1.used')] +
    [f'source/cpu/packets/w.{f}' for f in ('open', 'opening', 'context0.open', 'context1.open',
                                           'context0.used', 'context1.used')] +
    [TARGET + f for f in ('reject', 'bad', 'slot0.local', 'slot0.bad', 'slot1.local',
                          'slot1.bad', 'descriptor.source', 'slot0.source', 'slot1.source',
                          'rsp.source', 'rsp_spare.source')] +
    ['source/cpu/request.cursor'])
PROBES.update({f'p_idle{i}': key for i, key in enumerate(IDLE)})
PROBE_WIDTHS = {'p_aw_id': 1, 'p_aw_addr': 12, 'p_aw_tagop': 2, 'p_pb_resp': 2, 'p_pb_id': 1,
                'p_pb_comp': 1, 'p_pb_match': 2}


def probed(rtl, top, bindings):
    """The network with PROBES as extra outputs, and the width of each probe."""
    header = f'module {top} (\n'
    assert rtl.count(header) == 1
    widths = {name: bindings[key]['width'] for name, key in PROBES.items()}
    assert all(widths[name] == w for name, w in PROBE_WIDTHS.items()), widths
    rtl = rtl.replace(header, header + ''.join(
        f'  output wire [{w - 1}:0] {name},\n' for name, w in widths.items()))
    end = rtl.index('endmodule')
    return rtl[:end] + ''.join(f'assign {name} = nl_internal_v{bindings[key]["index"]};\n'
                               for name, key in PROBES.items()) + rtl[end:], widths


def build_harness(ports, top, multi, probes=None):
    # Tie off data/address payload inputs orthogonal to two-part B response merging so Yosys
    # constant-folds irrelevant datapath registers before PDR.
    const_inputs = {
        'nl_i_cpu_awaddr': "12'd0",
        'nl_i_cpu_awlen': "4'd0",
        'nl_i_cpu_awsize': "3'd3",
        'nl_i_cpu_awburst': "2'd1",
        'nl_i_cpu_awlock': "1'b0",
        'nl_i_cpu_awcache': "4'b1111",
        'nl_i_cpu_awprot': "3'd0",
        'nl_i_cpu_wdata': "64'd0",
        'nl_i_cpu_wstrb': "8'hff",
        'nl_i_cpu_wlast': "1'b1",
        'nl_i_cpu_wtag': "4'd0",
        'nl_i_cpu_wtagupdate': "1'b0",
    }
    inputs, wires, conns = [], [], []
    for p in ports:
        name = p['name']
        if name == 'clk_main':
            continue
        w = p['width']
        if p['direction'] == 'input' and name in const_inputs:
            conns.append(f'.{name}({const_inputs[name]})')
            continue
        decl = f'wire [{w - 1}:0] {name}'
        (inputs if p['direction'] == 'input' else wires).append(decl)
        conns.append(f'.{name}({name})')
    for name, w in (probes or {}).items():
        wires.append(f'wire [{w - 1}:0] {name}')
        conns.append(f'.{name}({name})')

    if not multi:
        body = '''
reg started = 1'b0;
reg i_aw_open = 1'b0;
reg i_active = 1'b0;
reg i_is_match = 1'b0;
reg t_aw_done = 1'b0;
reg t_w_done = 1'b0;
reg t_has_comp = 1'b0;
reg t_has_match = 1'b0;
reg t_both = 1'b0;
reg [1:0] t_comp_resp = 2'd0;
reg [1:0] t_match_resp = 2'd0;
reg t_match_pass = 1'b0;
reg saw_comp_first = 1'b0;
reg saw_match_first = 1'b0;
reg saw_combined = 1'b0;

wire i_aw_fire = nl_i_cpu_awvalid && nl_i_cpu_awready;
wire i_w_fire  = nl_i_cpu_wvalid  && nl_i_cpu_wready;
wire i_b_fire  = nl_i_cpu_bvalid  && nl_i_cpu_bready;
wire t_aw_fire = nl_t_ram_awvalid && nl_t_ram_awready;
wire t_w_fire  = nl_t_ram_wvalid  && nl_t_ram_wready;
wire t_b_fire  = nl_t_ram_bvalid  && nl_t_ram_bready;

wire b_is_comp_only  = nl_t_ram_bcomp && (nl_t_ram_btagmatch == 2'd1);
wire b_is_match_only = !nl_t_ram_bcomp && (nl_t_ram_btagmatch == 2'd2 || nl_t_ram_btagmatch == 2'd3);
wire b_is_combined   = nl_t_ram_bcomp && (nl_t_ram_btagmatch != 2'd1);
wire b_can_send      = t_aw_done && t_w_done && !t_both;

always @(posedge clk_main) begin
  started <= 1'b1;
  if (reset_n) begin
    if (i_aw_fire) begin
      i_active <= 1'b1;
      i_is_match <= (nl_i_cpu_awtagop == 2'd3);
      if (!i_w_fire) i_aw_open <= 1'b1;
    end else if (i_w_fire) begin
      i_aw_open <= 1'b0;
    end
    if (t_aw_fire) t_aw_done <= 1'b1;
    if (t_w_fire)  t_w_done  <= 1'b1;

    if (t_b_fire) begin
      if (b_is_combined) begin
        t_has_comp <= 1'b1;
        t_has_match <= 1'b1;
        t_both <= 1'b1;
        t_comp_resp <= nl_t_ram_bresp;
        t_match_resp <= 2'd0;
        t_match_pass <= (nl_t_ram_btagmatch == 2'd3);
        saw_combined <= 1'b1;
      end else if (b_is_comp_only) begin
        t_has_comp <= 1'b1;
        t_comp_resp <= nl_t_ram_bresp;
        if (t_has_match) t_both <= 1'b1;
        else saw_comp_first <= 1'b1;
      end else if (b_is_match_only) begin
        t_has_match <= 1'b1;
        t_match_resp <= nl_t_ram_bresp;
        t_match_pass <= (nl_t_ram_btagmatch == 2'd3);
        if (t_has_comp) t_both <= 1'b1;
        else saw_match_first <= 1'b1;
      end
    end

    if (i_b_fire) begin
      i_active <= 1'b0;
      t_aw_done <= 1'b0;
      t_w_done <= 1'b0;
      t_has_comp <= 1'b0;
      t_has_match <= 1'b0;
      t_both <= 1'b0;
      saw_comp_first <= 1'b0;
      saw_match_first <= 1'b0;
      saw_combined <= 1'b0;
    end
  end
end

always @* begin
  assume(reset_n == started);
  // Single-beat INCR physical writes (either Match or non-Match), one in flight at a time.
  assume(!nl_i_cpu_awvalid || !i_active);
  assume(nl_i_cpu_wvalid == (i_aw_open || (nl_i_cpu_awvalid && !i_active)));
  // Legal target B channel: combined, Completion-only, or Match-only; each part at most once.
  assume(!nl_t_ram_bvalid || b_can_send);
  assume(!nl_t_ram_bvalid || (b_is_combined || b_is_comp_only || b_is_match_only));
  // Non-Match writes only receive combined B with BTAGMATCH=None (00).
  assume(!nl_t_ram_bvalid || i_is_match || (nl_t_ram_bcomp && nl_t_ram_btagmatch == 2'd0));
  // Match writes receive combined Pass/Fail or separate Completion + Match (Pass/Fail).
  assume(!nl_t_ram_bvalid || !i_is_match || !b_is_combined ||
         (nl_t_ram_btagmatch == 2'd2 || nl_t_ram_btagmatch == 2'd3));
  assume(!nl_t_ram_bvalid || !t_has_comp  || b_is_match_only);
  assume(!nl_t_ram_bvalid || !t_has_match || b_is_comp_only);
  // Target BRESP in {OKAY(00), SLVERR(10), DECERR(11)} (non-exclusive writes).
  assume(!nl_t_ram_bvalid || nl_t_ram_bresp != 2'd1);

  if (reset_n && nl_i_cpu_bvalid) begin
    // Never emit B before both parts (or combined B) arrived, and at most once per write.
    assert(i_active);
    assert(t_both);
    assert(nl_i_cpu_bcomp == 1'b1);
    // With the admitted BRESP values, bitwise OR selects DECERR before SLVERR before OKAY.
    assert(nl_i_cpu_bresp == (t_comp_resp | t_match_resp));
    if (i_is_match)
      assert(nl_i_cpu_btagmatch == (t_match_pass ? 2'd3 : 2'd2));
    else
      assert(nl_i_cpu_btagmatch == 2'd0);
  end
end

always @(posedge clk_main) if (reset_n) begin
  cover(i_b_fire && i_is_match && saw_combined && nl_i_cpu_btagmatch == 2'd3);
  cover(i_b_fire && i_is_match && saw_comp_first && nl_i_cpu_bresp == 2'd2 &&
        nl_i_cpu_btagmatch == 2'd3);
  cover(i_b_fire && i_is_match && saw_match_first && nl_i_cpu_bresp == 2'd0 &&
        nl_i_cpu_btagmatch == 2'd2);
end
'''
    else:
        body = '''
reg started = 1'b0;
reg i_aw_open = 1'b0;
reg [1:0] i_active = 2'b00;
reg [1:0] i_is_match = 2'b00;
reg [1:0] t_aw_done = 2'b00;
reg [1:0] t_has_comp = 2'b00;
reg [1:0] t_has_match = 2'b00;
reg [1:0] t_comp_resp [0:1];
reg [1:0] t_match_resp [0:1];
reg [1:0] t_match_pass = 2'b00;
reg [1:0] saw_comp_first = 2'b00;
reg [1:0] saw_match_first = 2'b00;
reg       saw_interleaved = 1'b0;
// AW beats minus W beats that the target has accepted, and whether a B came before its W beat.
reg [2:0] t_w_owed = 3'd0;
reg       saw_early_b = 1'b0;

initial begin
  t_comp_resp[0] = 2'd0;
  t_comp_resp[1] = 2'd0;
  t_match_resp[0] = 2'd0;
  t_match_resp[1] = 2'd0;
end

wire i_aw_fire = nl_i_cpu_awvalid && nl_i_cpu_awready;
wire i_w_fire  = nl_i_cpu_wvalid  && nl_i_cpu_wready;
wire i_b_fire  = nl_i_cpu_bvalid  && nl_i_cpu_bready;
wire t_aw_fire = nl_t_ram_awvalid && nl_t_ram_awready;
wire t_w_fire  = nl_t_ram_wvalid  && nl_t_ram_wready;
wire t_b_fire  = nl_t_ram_bvalid  && nl_t_ram_bready;

wire       bid = nl_t_ram_bid;
wire [1:0] t_both = t_has_comp & t_has_match;
wire b_is_comp_only  = nl_t_ram_bcomp && (nl_t_ram_btagmatch == 2'd1);
wire b_is_match_only = !nl_t_ram_bcomp && (nl_t_ram_btagmatch == 2'd2 || nl_t_ram_btagmatch == 2'd3);
wire b_is_combined   = nl_t_ram_bcomp && (nl_t_ram_btagmatch != 2'd1);
wire b_can_send      = t_aw_done[bid] && !t_both[bid];

always @(posedge clk_main) begin
  started <= 1'b1;
  if (reset_n) begin
    if (i_aw_fire) begin
      i_active[nl_i_cpu_awid] <= 1'b1;
      i_is_match[nl_i_cpu_awid] <= (nl_i_cpu_awtagop == 2'd3);
      if (!i_w_fire) i_aw_open <= 1'b1;
    end else if (i_w_fire) begin
      i_aw_open <= 1'b0;
    end

    if (t_aw_fire) t_aw_done[nl_t_ram_awid] <= 1'b1;
    t_w_owed <= t_w_owed + {2'd0, t_aw_fire} - {2'd0, t_w_fire};

    if (t_b_fire) begin
      if (t_w_owed != 3'd0) saw_early_b <= 1'b1;
      if (b_is_combined) begin
        t_has_comp[bid] <= 1'b1;
        t_has_match[bid] <= 1'b1;
        t_comp_resp[bid] <= nl_t_ram_bresp;
        t_match_resp[bid] <= 2'd0;
        t_match_pass[bid] <= (nl_t_ram_btagmatch == 2'd3);
        if (t_has_comp[~bid] && !t_both[~bid]) saw_interleaved <= 1'b1;
      end else if (b_is_comp_only) begin
        t_has_comp[bid] <= 1'b1;
        t_comp_resp[bid] <= nl_t_ram_bresp;
        if (!t_has_match[bid]) saw_comp_first[bid] <= 1'b1;
      end else if (b_is_match_only) begin
        t_has_match[bid] <= 1'b1;
        t_match_resp[bid] <= nl_t_ram_bresp;
        t_match_pass[bid] <= (nl_t_ram_btagmatch == 2'd3);
        if (!t_has_comp[bid]) saw_match_first[bid] <= 1'b1;
      end
    end

    if (i_b_fire) begin
      i_active[nl_i_cpu_bid] <= 1'b0;
      t_aw_done[nl_i_cpu_bid] <= 1'b0;
      t_has_comp[nl_i_cpu_bid] <= 1'b0;
      t_has_match[nl_i_cpu_bid] <= 1'b0;
      saw_comp_first[nl_i_cpu_bid] <= 1'b0;
      saw_match_first[nl_i_cpu_bid] <= 1'b0;
    end
  end
end

always @* begin
  assume(reset_n == started);
  // Up to two concurrent single-beat writes, one per distinct ID (A12.2.4 unique in flight).
  assume(!nl_i_cpu_awvalid || (!i_aw_open && !i_active[nl_i_cpu_awid]));
  assume(nl_i_cpu_wvalid == (i_aw_open || nl_i_cpu_awvalid));
  // Legal target B channel per ID (freely interleaved across ID 0 and ID 1). A B part may come
  // once the AW of its write is accepted, also before the W beat.
  assume(!nl_t_ram_bvalid || b_can_send);
  assume(!nl_t_ram_bvalid || (b_is_combined || b_is_comp_only || b_is_match_only));
  assume(!nl_t_ram_bvalid || i_is_match[bid] || (nl_t_ram_bcomp && nl_t_ram_btagmatch == 2'd0));
  assume(!nl_t_ram_bvalid || !i_is_match[bid] || !b_is_combined ||
         (nl_t_ram_btagmatch == 2'd2 || nl_t_ram_btagmatch == 2'd3));
  assume(!nl_t_ram_bvalid || !t_has_comp[bid]  || b_is_match_only);
  assume(!nl_t_ram_bvalid || !t_has_match[bid] || b_is_comp_only);
  assume(!nl_t_ram_bvalid || nl_t_ram_bresp != 2'd1);

  if (reset_n && nl_i_cpu_bvalid) begin
    assert(i_active[nl_i_cpu_bid]);
    assert(t_both[nl_i_cpu_bid]);
    assert(nl_i_cpu_bcomp == 1'b1);
    assert(nl_i_cpu_bresp == (t_comp_resp[nl_i_cpu_bid] | t_match_resp[nl_i_cpu_bid]));
    if (i_is_match[nl_i_cpu_bid])
      assert(nl_i_cpu_btagmatch == (t_match_pass[nl_i_cpu_bid] ? 2'd3 : 2'd2));
    else
      assert(nl_i_cpu_btagmatch == 2'd0);
  end
end

// Helper invariants. Each one is an assertion of this proof.
genvar x;
generate for (x = 0; x < 2; x = x + 1) begin : id
  // Where the write of ID x is: in the initiator's AW pipe, in the target's AW stage, in a write
  // slot, in the target's response stage or in the initiator's B stage. The AW stage can hold
  // the descriptor before the head word has left the AW pipe (p_head_pending).
  wire at_pipe  = p_aw_full && p_aw_id == x;
  wire at_entry = p_busy && p_e_id == x;
  wire at_slot0 = p_s0_valid && p_s0_id == x;
  wire at_slot1 = p_s1_valid && p_s1_id == x;
  wire at_stage = p_r_full && p_r_id == x;
  wire at_b     = p_b_full && p_b_id == x;
  wire answered = at_stage || at_b;
  wire [2:0] places = at_pipe + (at_entry && !p_head_pending) + at_slot0 + at_slot1 +
                      at_stage + at_b;
  // A B part in the target's B pipe: the trackers have counted it, its slot has not taken it.
  wire wait_b    = p_pb_full && p_pb_id == x;
  wire wait_comp = wait_b && p_pb_comp;
  wire wait_match = wait_b && !(p_pb_comp && p_pb_match == 2'd1);
  wire got_comp  = t_has_comp[x] && !wait_comp;
  wire got_match = t_has_match[x] && !wait_match;
  // A slot's parts: 0 none, 1 Completion, 2 Match Fail, 3 Match Pass. The internal result code
  // of a BRESP and the internal tag match code of the merged response.
  wire [1:0] part  = got_comp ? 2'd1 : got_match ? {1'b1, t_match_pass[x]} : 2'd0;
  wire [1:0] kept_resp = (got_comp ? t_comp_resp[x] : 2'd0) |
                         (got_match ? t_match_resp[x] : 2'd0);
  wire [1:0] merged_resp = t_comp_resp[x] | t_match_resp[x];
  wire [1:0] kept_code = kept_resp == 2'd3 ? 2'd1 : kept_resp == 2'd0 ? 2'd0 : 2'd2;
  wire [1:0] merged_code = merged_resp == 2'd3 ? 2'd1 : merged_resp == 2'd0 ? 2'd0 : 2'd2;
  wire [1:0] match = !i_is_match[x] ? 2'd0 : t_match_pass[x] ? 2'd2 : 2'd1;
  // The initiator context of a network tag is in use and holds the Match flag of the write.
  wire [1:0] owned = {p_c1_valid && p_c1_match == i_is_match[x],
                      p_c0_valid && p_c0_match == i_is_match[x]};
  always @* if (reset_n) begin
    // One place for each write in flight, none otherwise.
    assert(places == {2'd0, i_active[x]});
    assert(t_aw_done[x] == ((at_entry && !p_aw_pending) || at_slot0 || at_slot1 || answered));
    // The AW pipe and the write engine keep the Match flag of the request.
    assert(!at_pipe || (p_aw_tagop == 2'd3) == i_is_match[x]);
    assert(!(p_state == 2'd1 && p_d_id == x) ||
           (owned[p_tag] && (p_d_tagop == 2'd3) == i_is_match[x]));
    assert(!at_entry || owned[p_e_tag]);
    assert(!at_slot0 || owned[p_s0_tag]);
    assert(!at_slot1 || owned[p_s1_tag]);
    assert(!at_stage || owned[p_r_tag]);
    // A waiting B part is in the trackers.
    assert(!wait_comp || (t_has_comp[x] && t_comp_resp[x] == p_pb_resp));
    assert(!wait_match || (t_has_match[x] && t_match_pass[x] == (p_pb_match == 2'd3)));
    // A write takes B parts only in a slot, and it leaves the slot with both parts.
    assert(at_slot0 || at_slot1 || answered || (!got_comp && !got_match));
    assert(!at_slot0 || (!(got_comp && got_match) && p_s0_b_part == part));
    assert(!at_slot1 || (!(got_comp && got_match) && p_s1_b_part == part));
    assert(!(at_slot0 && (got_comp || got_match)) || p_s0_code == kept_code);
    assert(!(at_slot1 && (got_comp || got_match)) || p_s1_code == kept_code);
    assert(!answered || (got_comp && got_match));
    // Both responses contribute to BRESP. BTAGMATCH reports the tag comparison.
    assert(!at_stage || (p_r_code == merged_code && p_r_match == match));
    assert(!at_b || (nl_i_cpu_bresp == merged_resp &&
                     nl_i_cpu_btagmatch == (match == 2'd0 ? 2'd0 : match == 2'd2 ? 2'd3 : 2'd2)));
  end
end endgenerate

// Each network tag in use has one holder: the write engine before its head word reaches the
// target, the target's AW stage, a write slot or the response stage.
wire [1:0] context_valid = {p_c1_valid, p_c0_valid};
genvar k;
generate for (k = 0; k < 2; k = k + 1) begin : tag
  wire [2:0] holders = (p_state == 2'd1 && p_tag == k && !p_head_pending) +
                       (p_busy && p_e_tag == k) + (p_s0_valid && p_s0_tag == k) +
                       (p_s1_valid && p_s1_tag == k) + (p_r_full && p_r_tag == k);
  always @* if (reset_n) assert(holders == {2'd0, context_valid[k]});
end endgenerate

always @* if (reset_n) begin
  // A B part comes after the AW of its write, and a Completion never carries EXOKAY.
  assert(((t_has_comp | t_has_match) & ~t_aw_done) == 2'b00);
  assert(!t_has_comp[0] || t_comp_resp[0] != 2'd1);
  assert(!t_has_comp[1] || t_comp_resp[1] != 2'd1);
  // The write engine works on the AW in the AW pipe. The tied request fields keep their values
  // in the pipe and in the descriptor, so no request is refused.
  assert(p_state == 2'd0 || (p_state == 2'd1 && p_aw_full && p_d_id == p_aw_id));
  assert(p_aw_addr == 12'd0 && p_aw_len == 4'd0 && p_aw_size == 3'd3 && p_aw_burst == 2'd1 &&
         !p_aw_lock && p_aw_cache == 4'd15 && p_aw_prot == 3'd0);
  assert(p_d_addr == 32'd0 && p_d_len == 4'd0 && !p_d_lock && p_d_prot == 3'd0 && !p_poisoned);
  assert(p_state == 2'd0 || (p_d_size == 3'd3 && p_d_burst == 2'd1 && p_d_cache == 4'd15));
  // A head word that waits has its descriptor in the target's AW stage and its AW in the pipe.
  assert(!p_head_pending || (p_busy && !p_done && p_aw_full && p_aw_id == p_e_id &&
                             p_state == 2'd1 && p_tag == p_e_tag));
  assert(!(p_busy && p_done) || p_aw_pending);
  assert(!p_aw_pending || p_busy);
  // The response stage holds one response, and only while the initiator's B stage is full.
  assert(!p_r_spare);
  assert(!p_r_full || p_b_full);
  // The read path is idle, no write is split and the target answers no write itself.
  assert({IDLE} == 0);
end

always @(posedge clk_main) if (reset_n) begin
  cover(i_b_fire && nl_i_cpu_bid == 1'b0 && saw_interleaved && saw_comp_first[0] &&
        nl_i_cpu_btagmatch == 2'd3 && !saw_early_b);
  cover(i_b_fire && nl_i_cpu_bid == 1'b1 && saw_match_first[1] && nl_i_cpu_btagmatch == 2'd2 &&
        !saw_early_b);
end
'''

    body = body.replace('{IDLE}', '{' + ', '.join(n for n in (probes or {}) if 'idle' in n) + '}')
    return f'''module formal_top(input wire clk_main, {', '.join('input ' + s for s in inputs)});
{'; '.join(wires)};
{top} dut(.clk_main(clk_main), {', '.join(conns)});
{body}
endmodule
'''


def run_case(cli, fixture, base_work, kind):
    multi = kind == 'multi'
    work = Path(tempfile.mkdtemp(prefix=f'{kind}-', dir=base_work)).resolve()
    cfg = make_cfg(multi)
    name = cfg['name']
    yaml_path = work / f'{name}.yaml'
    yaml_path.write_text(json.dumps(cfg, indent=1) + '\n')
    out = work / 'generated'
    subprocess.run([str(cli), 'generate', str(yaml_path), '--out-dir', str(out)],
                   check=True, capture_output=True, text=True, timeout=120)
    ports = json.loads((out / f'nocloom_{name}.map.json').read_text())['ports']
    rtl, probes = generated_rtl(out / f'nocloom_{name}.v'), None
    if multi:
        # The fixture names the registers of the same Verilog: the probes only add outputs.
        named = work / 'named'
        subprocess.run([str(fixture), 'inherited_level_network', str(named), '--list-bindings',
                        '--param', f'config={yaml_path}'],
                       check=True, capture_output=True, text=True, timeout=120)
        if (named / 'network.v').read_bytes() != (out / f'nocloom_{name}.v').read_bytes():
            raise RuntimeError('Fixture RTL differs from generated RTL')
        bindings = json.loads((named / 'bindings.json').read_text())['network']
        rtl, probes = probed(rtl, f'nocloom_{name}', bindings)
    (work / 'network.v').write_text(rtl)
    (work / 'formal_top.sv').write_text(build_harness(ports, f'nocloom_{name}', multi, probes))
    # SBY runs the script in the src directory of each task: it reads the sources in place.
    sby = '''[tasks]
prove
cover
[options]
prove: mode prove
prove: depth 20
prove: timeout 300
prove: aigsmt z3
cover: mode cover
cover: depth 28
cover: timeout 120
[engines]
prove: abc pdr
cover: smtbmc z3
[script]
read_verilog -formal ../../network.v
read_verilog -formal -sv ../../formal_top.sv
prep -top formal_top
'''
    (work / 'mte_twopart.sby').write_text(sby)
    with subprocess.Popen(['sby', 'mte_twopart.sby'], cwd=work, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, start_new_session=True) as proc:
        try:
            out_s, err_s = proc.communicate(timeout=360)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            out_s, err_s = proc.communicate()
            print(out_s, err_s)
            print('TIMEOUT', kind, work)
            return 1
        code = proc.returncode
    for task in ('prove', 'cover'):
        status = work / f'mte_twopart_{task}' / 'status'
        if not status.exists() or status.read_text().split()[0] != 'PASS':
            print(out_s, err_s)
            print('FAIL', kind, task, work)
            return 1
    print(f'AXI5_MTE_FORMAL {kind} prove=PASS cover=PASS')
    return code


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--cli', type=Path, required=True)
    ap.add_argument('--fixture', type=Path, required=True)
    ap.add_argument('--work', type=Path, required=True)
    ap.add_argument('--case', choices=('single', 'multi', 'all'), default='all')
    args = ap.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    cases = ('single', 'multi') if args.case == 'all' else (args.case,)
    for kind in cases:
        rc = run_case(args.cli.resolve(), args.fixture.resolve(), args.work.resolve(), kind)
        if rc:
            return rc
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
