"""Link parity networks and a fault injection bench (docs/link-parity.md).

The bench drives AXI4 initiators and targets with random bursts and random ready, then flips bits
on the link nets that the fixture's parity_network recipe names. Each fault waits for a transfer at
its position, holds the flipped value for that clock edge, observes every checker and resets the
network. A fault is a list of (field, bit) flips at one position; the expected report follows from
the parity groups of the flipped bits. The fault ZERO holds every field of a position at zero, its
parity fields included: odd parity fails in every group of such a word. A MISS fault flips one data
bit of a decode miss answer, which holds the beat count of the answer in the low bits of each lane:
the count group covers those bits, a flip there is a header error, a flip in the other bits is a
payload error, and in both cases no initiator sees a beat that breaks its read burst. A HEADER
fault flips header bits of a decode miss answer whose count bits hold an even or an odd number of
ones: one flip is a header error, two flips follow the groups.
"""
import json
import math

PERIODS = [10.0, 14.0, 22.0, 26.0]


def _target(name, domain, width, base, size=0x1000, len_width=8):
    return {'name': name, 'clock_domain': domain, 'protocol': 'axi4', 'data_width': width,
            'len_width': len_width, 'mappings': [{'base': hex(base), 'size': hex(size)}],
            'attributes': 'amba'}


def _initiator(name, domain, width, len_width=8):
    return {'name': name, 'clock_domain': domain, 'protocol': 'axi4', 'data_width': width,
            'len_width': len_width}


def configuration(kind, header=True, payload=True):
    """One gated domain with every pipe kind and width conversion ('single'), three domains
    with crossings and width conversion ('clocked'), or one 32-bit initiator and target on 4-byte
    links ('miss')."""
    domains = ['main', 'middle', 'target'] if kind == 'clocked' else ['main']
    d = {'schema_version': 10, 'name': 'parity', 'address_width': 32,
         'reset_ports': [{'name': 'reset_n'}], 'test_ports': [{'name': 'test'}],
         'clock_domains': [], 'connectivity': 'all',
         'output': {'backend': 'verilog', 'language': 'verilog_2001'}}
    for i, name in enumerate(domains):
        domain = {'name': name, 'clock_port': 'clk_' + name, 'reset_port': 'reset_n',
                  'test_port': 'test'}
        if kind == 'clocked':
            domain['period_ps'] = int(PERIODS[i] * 1000)
        if header or payload:
            domain['parity_error_port'] = 'parity_' + name
        d['clock_domains'].append(domain)
    if header or payload:
        d['transport'] = {'link_parity': {'header': header, 'payload': payload}}
    if kind == 'miss':
        d['initiators'] = [_initiator('s0', 'main', 32)]
        d['targets'] = [_target('t0', 'main', 32, 0)]
        d['transport'] = dict(d.get('transport', {}), transport_word_bytes=4)
    elif kind == 'wide':
        d['initiators'] = [_initiator('s0', 'main', 1024, len_width=4)]
        d['targets'] = [_target('t0', 'main', 64, 0, 0x4000, len_width=8)]
        d['topology'] = {
            'request': {
                'nodes': [{'name': 'a', 'transport_word_bytes': 128},
                          {'name': 'b', 'transport_word_bytes': 64}],
                'links': [{'from': 'a', 'to': 'b', 'transport_word_bytes': 32,
                           'pipeline': {'slice': 'forward'}}],
                'entries': [{'endpoint': 's0', 'node': 'a'}],
                'exits': [{'endpoint': 't0', 'node': 'b'}]},
            'response': {
                'nodes': [{'name': 'x', 'transport_word_bytes': 64},
                          {'name': 'y', 'transport_word_bytes': 128}],
                'links': [{'from': 'x', 'to': 'y', 'pipeline': {'slice': 'forward'}}],
                'entries': [{'endpoint': 't0', 'node': 'x'}],
                'exits': [{'endpoint': 's0', 'node': 'y'}]}}
    elif kind == 'single':
        d['initiators'] = [_initiator('s0', 'main', 64), _initiator('s1', 'main', 32)]
        d['targets'] = [_target('t0', 'main', 32, 0), _target('t1', 'main', 128, 0x1000)]
        d['topology'] = {
            'request': {
                'nodes': [{'name': 'a', 'transport_word_bytes': 16},
                          {'name': 'b', 'transport_word_bytes': 4},
                          {'name': 'c', 'transport_word_bytes': 8}],
                'links': [{'from': 'a', 'to': 'b', 'pipeline': {'slice': 'full'},
                           'sender_pipeline': {'slice': 'backward'}},
                          {'from': 'b', 'to': 'c', 'pipeline': {'slice': 'half'},
                           'sender_pipeline': {'slice': 'forward', 'bypass_port': 'pipe_bypass'}}],
                'entries': [{'endpoint': 's0', 'node': 'a'},
                            {'endpoint': 's1', 'node': 'a',
                             'pipeline': {'slice': 'forward', 'ungated': True}}],
                'exits': [{'endpoint': 't0', 'node': 'c'}, {'endpoint': 't1', 'node': 'c'}]},
            'response': {
                'nodes': [{'name': 'x', 'transport_word_bytes': 8},
                          {'name': 'y', 'transport_word_bytes': 16}],
                'links': [{'from': 'x', 'to': 'y', 'pipeline': {'slice': 'forward'}}],
                'entries': [{'endpoint': 't0', 'node': 'x'}, {'endpoint': 't1', 'node': 'x'}],
                'exits': [{'endpoint': 's0', 'node': 'y'}, {'endpoint': 's1', 'node': 'y'}]}}
    else:
        d['clock_crossings'] = [{'from_domain': 'main', 'to_domain': 'middle',
                                 'synchronizer_stages': 3},
                                {'from_domain': 'middle', 'to_domain': 'target', 'depth': 4}]
        d['initiators'] = [_initiator('s0', 'main', 128), _initiator('s1', 'main', 32)]
        d['targets'] = [_target('t0', 'target', 32, 0), _target('t1', 'target', 64, 0x1000)]
        d['transport'] = dict(d.get('transport', {}), transport_word_bytes=4)
        d['topology'] = {
            'request': {
                'nodes': [{'name': 'leaf', 'clock_domain': 'middle'},
                          {'name': 'merge', 'transport_word_bytes': 16, 'clock_domain': 'middle'},
                          {'name': 'tail', 'transport_word_bytes': 8, 'clock_domain': 'middle'}],
                'links': [{'from': 'leaf', 'to': 'merge', 'pipeline': {'slice': 'backward'}},
                          {'from': 'merge', 'to': 'tail', 'transport_word_bytes': 4,
                           'sender_pipeline': {'slice': 'half'}}],
                'entries': [{'endpoint': 's0', 'node': 'leaf'}, {'endpoint': 's1', 'node': 'merge'}],
                'exits': [{'endpoint': 't0', 'node': 'tail'}, {'endpoint': 't1', 'node': 'tail'}]},
            'response': {
                'nodes': [{'name': 'merge', 'transport_word_bytes': 8, 'clock_domain': 'target'},
                          {'name': 'branch', 'transport_word_bytes': 16, 'clock_domain': 'middle'}],
                'links': [{'from': 'merge', 'to': 'branch', 'pipeline': {'slice': 'full'}}],
                'entries': [{'endpoint': 't0', 'node': 'merge'}, {'endpoint': 't1', 'node': 'merge'}],
                'exits': [{'endpoint': 's0', 'node': 'branch'}, {'endpoint': 's1', 'node': 'branch'}]}}
    return d


def groups(probes):
    """The checkers and fault positions of a fixture probes.json."""
    every = probes['network']['groups']
    checkers = [g for g in every if g['kind'] == 'parity_checker']
    positions = [g for g in every if g['kind'] == 'parity_position']
    index = {g['name']: i for i, g in enumerate(checkers)}
    for p in positions:
        p['checker_index'] = index[p['checker']]
    return checkers, positions


def part_of(field):
    """The parity group of one flipped bit of a field: ('header',), ('count',) or ('lane', k)."""
    name, _, part, lane = field
    if part in ('header', 'header_parity'):
        return ('header',)
    if part == 'count_parity':
        return ('count',)
    return ('lane', lane)


def group_of(field, bit):
    group = part_of(field)
    return group if field[2] != 'payload_parity' else ('lane', bit)


ZERO = 'zero'
MISS = 'miss'
HEADER = 'header'
# An address outside every target window of configuration(): reads to it are decode misses.
MISS_ADDRESS = 0x100000


def expectation(position, flips):
    """0: no report (every group flips an even number of bits), 1: header, 2: payload. The count
    group counts in a decode miss answer only: the other fragments hold data in its bits."""
    lanes = any(f[2] == 'payload_parity' for f in position['fields'])
    if flips == ZERO:
        return 1 if any(f[2] == 'header_parity' for f in position['fields']) else 2
    if flips[0] == MISS:
        return 1 if flips[2] < flips[3] else 2 if lanes else 0
    answer = flips[0] == HEADER
    if answer:
        _, _, flips, count = flips
    counts = {}
    for f, b in flips:
        field = position['fields'][f]
        groups = [group_of(field, b)]
        if answer and field[2] == 'payload' and field[0] == f'data{field[3]}' and b < count:
            groups.append(('count',))
        for g in groups:
            counts[g] = counts.get(g, 0) + 1
    odd = [g for g, n in counts.items()
           if n % 2 and (answer or g != ('count',)) and (lanes or g[0] != 'lane')]
    if any(g in (('header',), ('count',)) for g in odd):
        return 1
    return 2 if odd else 0


def single_faults(positions):
    """Every bit of every field, parity fields included, at every position."""
    faults = []
    for p, position in enumerate(positions):
        for f, field in enumerate(position['fields']):
            for b in range(field[1]):
                faults.append((p, [(f, b)]))
    return faults


def double_faults(positions):
    """At each position: two bits of one payload lane (cancel), two bits of the header (cancel),
    one bit in each of two lanes and one header bit with one payload bit (both detected)."""
    faults = []
    for p, position in enumerate(positions):
        fields = position['fields']
        lanes = {}
        header = []
        for f, field in enumerate(fields):
            if field[2] == 'payload':
                lanes.setdefault(field[3], []).append(f)
            elif field[2] == 'header':
                header.append(f)
        data = [f for f in sorted(sum(lanes.values(), [])) if fields[f][0].startswith('data')
                and not fields[f][0].startswith('data_user')]
        if data:
            faults.append((p, [(data[0], 1), (data[0], 6)]))
        address = [f for f in header if fields[f][0] == 'address']
        if address:
            faults.append((p, [(address[0], 4), (address[0], 5)]))
        if len(data) > 1:
            faults.append((p, [(data[0], 3), (data[1], 9)]))
        if data and header:
            faults.append((p, [(header[0], 0), (data[-1], 2)]))
    return faults


def zero_faults(positions):
    """Every position with all of its fields at zero, the parity fields included."""
    return [(p, ZERO) for p in range(len(positions))]


def miss_faults(positions, checkers, off_path):
    """Every data bit of a decode miss answer at every response position on its path: the link of
    the position's checker names no endpoint of off_path. A fault also names the count bits of a
    lane, the width of the request length field."""
    links = {c['name']: c['link'] for c in checkers}
    count, = {f[1] for p in positions for f in p['fields'] if f[0] == 'length'}
    faults = []
    for p, position in enumerate(positions):
        names = [f[0] for f in position['fields']]
        ends = set(links[position['checker']].split('/', 1)[1].split('>'))
        if 'result' not in names or ends & set(off_path):
            continue
        for f, field in enumerate(position['fields']):
            if field[2] == 'payload' and field[0] == f'data{field[3]}':
                faults += [(p, (MISS, f, b, count)) for b in range(field[1])]
    return faults


def header_faults(positions, checkers, off_path):
    """At every response position on the path of a decode miss answer, for answers whose count
    bits hold an even and an odd number of ones: every header bit and parity bit flipped alone,
    and three pairs. Two header bits cancel, a header bit with the count bit is a header error and
    the count bit with a count bit of the data cancel in the count group."""
    links = {c['name']: c['link'] for c in checkers}
    count, = {f[1] for p in positions for f in p['fields'] if f[0] == 'length'}
    faults = []
    for p, position in enumerate(positions):
        fields = position['fields']
        names = [f[0] for f in fields]
        ends = set(links[position['checker']].split('/', 1)[1].split('>'))
        if 'result' not in names or ends & set(off_path):
            continue
        bits = [(f, b) for f, field in enumerate(fields)
                if field[2] in ('header', 'header_parity', 'count_parity') for b in range(field[1])]
        result = names.index('result')
        header = names.index('header_parity')
        pairs = [[(result, 0), (header, 0)]]
        if 'count_parity' in names:
            counted = names.index('count_parity')
            pairs += [[(result, 1), (counted, 0)], [(counted, 0), (names.index('data0'), 0)]]
        for parity in (0, 1):
            faults += [(p, (HEADER, parity, [flip], count)) for flip in bits]
            faults += [(p, (HEADER, parity, pair, count)) for pair in pairs]
    return faults


def _ports(mapping):
    return [p for p in mapping['ports']]


def registers(rtl):
    """The internal nets of a generated module that are registers."""
    import re
    return set(re.findall(r'^reg (?:\[\d+:0\] )?(nl_internal_v\d+);', rtl, flags=re.M))


def bench(mapping, config, checkers, positions, faults, regs, observe=400, log_hooks=None,
          tail=60, warmup=3000, post=500, reset_hold=4, reset_release=8):
    """The SystemVerilog bench for one network and one fault list. A flipped register keeps its
    value until its next load; a flipped net holds it for one clock edge."""
    ports = _ports(mapping)
    log_hooks = log_hooks or {}
    clocks = [d['clock_port'] for d in config['clock_domains']]
    period = {d['clock_port']: (d['period_ps'] / 1000 if 'period_ps' in d else PERIODS[i])
              for i, d in enumerate(config['clock_domains'])}
    slowest = max(clocks, key=lambda c: period[c])
    domain_clock = {d['name']: d['clock_port'] for d in config['clock_domains']}
    error_ports = [(d['name'], d['parity_error_port']) for d in config['clock_domains']
                   if 'parity_error_port' in d]
    windows = {t['name']: int(t['mappings'][0]['base'], 16) for t in config['targets']}
    out = ['`timescale 1ns/1ps', 'module tb;']
    for c in clocks:
        out.append(f'reg {c}=0; initial begin #{clocks.index(c) * 0.37:.2f}; '
                   f'forever #{period[c] / 2} {c}=~{c}; end')
    driven = {c for c in clocks}
    for p in ports:
        if p['name'] in driven:
            continue
        w = '' if p['width'] == 1 else f"[{p['width'] - 1}:0] "
        out.append(f"{'reg' if p['direction'] == 'input' else 'wire'} {w}{p['name']}"
                   + (' = 0;' if p['direction'] == 'input' else ';'))
    out.append(f"{mapping['module']} dut(" + ', '.join(f".{p['name']}({p['name']})" for p in ports)
               + ');')
    out.append('reg traffic=0, miss_mode=0; integer seed=1, protocol=0; reg [1023:0] fa, fb;')
    out.append('function [31:0] step; input [31:0] x; step = x * 32\'d1103515245 + 32\'d12345; '
               'endfunction')
    # Initiators: one write and one read burst at a time, random target, length 1 to 4.
    progress = []
    for s in config['initiators']:
        n, w = s['name'], s['data_width']
        clk = domain_clock[s['clock_domain']]
        size = int(math.log2(w // 8))
        w_off = f'(r[21:16] << {size})' if size <= 4 else f'(r[{15 + max(1, 9 - size)}:16] << {size})'
        r_off = f'(r[29:24] << {size})' if size <= 4 else f'(r[{23 + max(1, 9 - size)}:24] << {size})'
        pre = f'nl_i_{n}_'
        bases = list(windows.values())
        pick = ' : '.join(f'(r[3:2]%{len(bases)}=={i}) ? 32\'h{b:x}' for i, b in enumerate(bases))
        progress.append(f'{n}_done')
        out.append(f'''reg [31:0] {n}_r; integer {n}_ws, {n}_rs, {n}_left, {n}_done = 0, {n}_rlen = 0, {n}_rbeat = 0;
always @(posedge {clk} or negedge reset_n) begin : {n}_driver
 reg [31:0] r;
 if (!reset_n) begin {n}_ws=0; {n}_rs=0; {n}_left=0; {pre}awvalid<=0; {pre}wvalid<=0; {pre}arvalid<=0;
  {pre}bready<=0; {pre}rready<=0; {n}_r=seed*7+{len(progress)}; end
 else begin
  {n}_r = step({n}_r); r = {n}_r;
  {pre}bready <= r[5]|r[6]; {pre}rready <= r[7]|r[8];
  case ({n}_ws)
  0: if (traffic && r[9:8]==0) begin
      {pre}awaddr <= ({pick} : 32'h0) + {w_off}; {pre}awlen <= r[11:10]; {pre}awsize <= {size};
      {pre}awburst <= 1; {pre}awid <= r[15:12]; {pre}awvalid <= 1; {pre}wvalid <= 1;
      {pre}wdata <= {{{(w + 31) // 32}{{r}}}}; {pre}wstrb <= {{{w // 8}{{1'b1}}}}; {pre}wlast <= r[11:10]==0;
      {n}_left = r[11:10]; {n}_ws = 1; end
  1: begin
      if ({pre}awvalid && {pre}awready) {pre}awvalid <= 0;
      if ({pre}wvalid && {pre}wready) begin
       if ({pre}wlast) {pre}wvalid <= 0;
       else begin {n}_left = {n}_left - 1; {pre}wlast <= {n}_left == 0; {pre}wdata <= ~{pre}wdata; end
      end
      if ((!{pre}awvalid || {pre}awready) && (!{pre}wvalid || ({pre}wready && {pre}wlast))) {n}_ws = 2;
     end
  2: if ({pre}bvalid && {pre}bready) begin {n}_ws = 0; {n}_done = {n}_done + 1; end
  endcase
  // R beats only for the read in flight, RLAST on its last beat alone.
  if ({pre}rvalid && {pre}rready) begin
   if ({n}_rs != 2 || {pre}rlast !== ({n}_rbeat == {n}_rlen)) protocol = protocol + 1;
   {n}_rbeat = {n}_rbeat + 1; end
  case ({n}_rs)
  0: if (traffic && r[13:12]==0) begin
      {pre}araddr <= (miss_mode && r[31] ? 32'h{MISS_ADDRESS:x} : {pick} : 32'h0) + {r_off};
      {pre}arlen <= r[17:16]; {pre}arsize <= {size};
      {pre}arburst <= 1; {pre}arid <= r[23:20]; {pre}arvalid <= 1; {n}_rs = 1;
      {n}_rlen = r[17:16]; {n}_rbeat = 0; end
  1: if ({pre}arready) begin {pre}arvalid <= 0; {n}_rs = 2; end
  2: if ({pre}rvalid && {pre}rready && {pre}rlast) begin {n}_rs = 0; {n}_done = {n}_done + 1; end
  endcase
 end
end''')
    for t in config['targets']:
        n, w = t['name'], t['data_width']
        clk = domain_clock[t['clock_domain']]
        pre = f'nl_t_{n}_'
        out.append(f'''reg [31:0] {n}_r; integer {n}_ws, {n}_rs, {n}_count, {n}_len;
always @(posedge {clk} or negedge reset_n) begin : {n}_driver
 reg [31:0] r;
 if (!reset_n) begin {n}_ws=0; {n}_rs=0; {pre}awready<=0; {pre}wready<=0; {pre}bvalid<=0; {pre}arready<=0;
  {pre}rvalid<=0; {n}_r=seed*13+{len(out)}; end
 else begin
  {n}_r = step({n}_r); r = {n}_r;
  case ({n}_ws)
  0: begin {pre}awready <= r[4]; if ({pre}awvalid && {pre}awready) begin {pre}bid <= {pre}awid;
      {pre}awready <= 0; {n}_ws = 1; end end
  1: begin {pre}wready <= r[5]; if ({pre}wvalid && {pre}wready && {pre}wlast) begin {pre}wready <= 0;
      {pre}bvalid <= 1; {pre}bresp <= 0; {n}_ws = 2; end end
  2: if ({pre}bready) begin {pre}bvalid <= 0; {n}_ws = 0; end
  endcase
  case ({n}_rs)
  0: begin {pre}arready <= r[6]; if ({pre}arvalid && {pre}arready) begin {pre}arready <= 0; {pre}rid <= {pre}arid;
      {n}_len = {pre}arlen; {n}_count = 0; {pre}rvalid <= 1; {pre}rdata <= {{{(w + 31) // 32}{{r}}}};
      {pre}rresp <= 0; {pre}rlast <= {pre}arlen == 0; {n}_rs = 1; end end
  1: if ({pre}rready) begin
      if ({pre}rlast) begin {pre}rvalid <= 0; {n}_rs = 0; end
      else begin {n}_count = {n}_count + 1; {pre}rdata <= ~{pre}rdata; {pre}rlast <= {n}_count == {n}_len; end
     end
  endcase
 end
end''')
    # Checker observation: each event counted on the checker's clock.
    nc = len(checkers)
    out.append(f'integer hcount[0:{nc - 1}], pcount[0:{nc - 1}]; reg counting=0; integer k, leak=0;')
    out.append(f'initial for (k=0;k<{nc};k=k+1) begin hcount[k]=0; pcount[k]=0; end')
    # The lane errors of each checker (the map's payload_errors), sampled with each of its events.
    recorded = {c['name']: c for c in mapping['network']['link_parity']['checkers']}
    lanes = {}
    for i, c in enumerate(checkers):
        row = recorded[c['name']]
        if 'payload_errors' in row:
            lanes[i] = ('nl_internal_v' + row['payload_errors'].split('/')[1],
                        row['word_bytes'] // 4)
    out.append(f'reg [255:0] seen_lanes[0:{nc - 1}];')
    net = {}
    for i, c in enumerate(checkers):
        nets = {name: n for name, n, _ in c['nets']}
        net[i] = nets
        if i in lanes:
            out.append(f"always @(posedge {c['clock']}) if (counting && (dut.{nets['header_event']}"
                       f" === 1'b1 || dut.{nets['payload_event']} === 1'b1)) "
                       f"seen_lanes[{i}] = dut.{lanes[i][0]};")
        # A header error or a blocked checker passes nothing on, and a blocked checker takes nothing.
        out.append(f"always @(posedge {c['clock']}) if (counting) begin "
                   f"if (dut.{nets['header_event']} === 1'b1) hcount[{i}] = hcount[{i}] + 1; "
                   f"if (dut.{nets['payload_event']} === 1'b1) pcount[{i}] = pcount[{i}] + 1; "
                   f"if (dut.{nets['output_valid']} === 1'b1 && (dut.{nets['header_error']} === 1'b1 "
                   f"|| dut.{nets['blocked']} === 1'b1)) leak = leak + 1; "
                   f"if (dut.{nets['input_ready']} === 1'b1 && dut.{nets['blocked']} === 1'b1) "
                   f"leak = leak + 1; end")
    # The error port of a domain rises two cycles after a report of one of its checkers, and at
    # no other time: a report at one edge, the checker's held report at the next, the port after.
    out.append('integer port_early=0, port_late=0, port_rises=0;')
    for domain, port in error_ports:
        events = ' || '.join(f"dut.{net[i]['header_event']} === 1'b1 || "
                             f"dut.{net[i]['payload_event']} === 1'b1"
                             for i, c in enumerate(checkers) if c['domain'] == domain) or "1'b0"
        out.append(f"""reg {port}_e1=0, {port}_e2=0, {port}_was=0;
always @(posedge {domain_clock[domain]} or negedge reset_n)
 if (!reset_n) begin {port}_e1 <= 0; {port}_e2 <= 0; {port}_was <= 0; end
 else begin
  if ({port}_e2 && {port} !== 1'b1) port_late = port_late + 1;
  if ({port} === 1'b1 && !{port}_was) begin
   port_rises = port_rises + 1;
   if (!{port}_e2) port_early = port_early + 1;
  end
  {port}_was <= {port} === 1'b1; {port}_e2 <= {port}_e1; {port}_e1 <= {events};
 end""")
    # Fault position tasks.
    for p, position in enumerate(positions):
        nets = {name: n for name, n, _ in position['nets']}
        clk = position['clock']
        out.append(f'''task automatic wait_{p}(output integer ok); integer t; begin ok = 0;
 for (t = 0; t < 4000 && ok == 0; t = t + 1) begin @(negedge {clk}); #0.2;
  if (dut.{nets['valid']} === 1'b1 && dut.{nets['ready']} === 1'b1) ok = 1; end end endtask''')
        names = [f[0] for f in position['fields']]
        if 'result' in names:
            # A decode miss answer carries result 3 (the configurations here have no error flag).
            # want selects answers whose count bits hold an even (0) or odd (1) number of ones.
            result = nets[f"field{names.index('result')}"]
            count, = {f[1] for q in positions for f in q['fields'] if f[0] == 'length'}
            ones = ' ^ '.join(f"(^dut.{nets[f'field{f}']}[{count - 1}:0])"
                              for f, field in enumerate(position['fields'])
                              if field[2] == 'payload' and field[0] == f'data{field[3]}')
            out.append(f'''task automatic wait_miss_{p}(output integer ok, input integer want); integer t;
 begin ok = 0;
 for (t = 0; t < 20000 && ok == 0; t = t + 1) begin @(negedge {clk}); #0.2;
  if (dut.{nets['valid']} === 1'b1 && dut.{nets['ready']} === 1'b1 && dut.{result} === 2'd3
      && (want < 0 || ({ones}) === want[0])) ok = 1;
 end end endtask''')
        flips, releases = [], []
        for f, field in enumerate(position['fields']):
            name, width = nets[f'field{f}'], field[1]
            write = (lambda v: f'dut.{name} = {v}[{width - 1}:0];') if name in regs else (
                lambda v: f'force dut.{name} = {v}[{width - 1}:0];')
            flips.append(f' {f}: begin if (slot == 0) begin fa = dut.{name}; fa[b1] = ~fa[b1]; '
                         f'if (b2 >= 0) fa[b2] = ~fa[b2]; {write("fa")} '
                         f'end else begin fb = dut.{name}; fb[b1] = ~fb[b1]; '
                         f'{write("fb")} end end')
            if name not in regs:
                releases.append(f' {f}: release dut.{name};')
        out.append(f'task automatic flip_{p}(input integer f, input integer b1, input integer b2, '
                   f'input integer slot); case (f)\n' + '\n'.join(flips) + '\n endcase endtask')
        out.append(f'task automatic release_{p}(input integer f); case (f)\n'
                   + '\n'.join(releases) + '\n default: ;\n endcase endtask')
        zeros = [(f"dut.{nets[f'field{f}']} = 0;" if nets[f'field{f}'] in regs
                  else f"force dut.{nets[f'field{f}']} = 0;")
                 for f in range(len(position['fields']))]
        out.append(f'task automatic zero_{p}; begin ' + ' '.join(zeros) + ' end endtask')
        out.append(f'task automatic unzero_{p}; begin '
                   + ' '.join(f"release dut.{nets[f'field{f}']};"
                              for f in range(len(position['fields']))
                              if nets[f'field{f}'] not in regs) + ' end endtask')
    # Faults go through one process, so the compiled bench holds each position's flip, release
    # and clear once however many call sites request them (a simulator may inline every call).
    # inject(op, position, field, bit, second bit, slot): op 1 flips, 2 releases, 3 clears and
    # 4 undoes the clear; it returns in the same time step once the process has applied it.
    ops = {1: 'flip_{p}(inj_f, inj_b1, inj_b2, inj_slot);', 2: 'release_{p}(inj_f);',
           3: 'zero_{p};', 4: 'unzero_{p};'}
    dispatch = '\n'.join(f' {op}: case (inj_p)\n' + '\n'.join(
        f'  {p}: {call.format(p=p)}' for p in range(len(positions))) + '\n endcase'
        for op, call in ops.items())
    out.append(f'''integer inj_op = 0, inj_p = 0, inj_f = 0, inj_b1 = 0, inj_b2 = 0, inj_slot = 0;
integer inj_seq = 0, inj_done = 0;
always @(inj_seq) begin
 case (inj_op)
{dispatch}
 endcase
 inj_done = inj_seq;
end
task automatic inject(input integer op, p, f, b1, b2, slot);
 begin
  inj_op = op; inj_p = p; inj_f = f; inj_b1 = b1; inj_b2 = b2; inj_slot = slot;
  inj_seq = inj_seq + 1;
  wait (inj_done == inj_seq);
 end
endtask''')
    # The fault table: position, two flips (field, bit, second bit), expected kind and checker.
    rows = []
    for p, flips in faults:
        position = positions[p]
        kind = expectation(position, flips)
        if flips == ZERO:
            rows.append((p, -2, 0, -1, -1, -1, kind, position['checker_index']))
        elif flips[0] == MISS:
            rows.append((p, flips[1], flips[2], -3, -1, -1, kind, position['checker_index']))
        elif flips[0] == HEADER:
            # The marker -4 waits for an answer with an even count, -5 for an odd one.
            (f, b), *second = flips[2]
            f2, b2 = second[0] if second else (-1, -1)
            rows.append((p, f, b, -4 - flips[1], f2, b2, kind, position['checker_index']))
        elif len(flips) == 1:
            (f, b), = flips
            rows.append((p, f, b, -1, -1, -1, kind, position['checker_index']))
        elif flips[0][0] == flips[1][0]:
            rows.append((p, flips[0][0], flips[0][1], flips[1][1], -1, -1, kind,
                         position['checker_index']))
        else:
            rows.append((p, flips[0][0], flips[0][1], -1, flips[1][0], flips[1][1], kind,
                         position['checker_index']))
    out.append(f'integer fault[0:{len(rows) - 1}][0:7];')
    out.append('initial begin')
    for i, row in enumerate(rows):
        out.append(' ' + ' '.join(f'fault[{i}][{j}]={v};' for j, v in enumerate(row)))
    out.append('end')
    waits = '\n'.join(f'  {p}: if (fault[i][3] <= -3) wait_miss_{p}(ok, fault[i][3] == -3 ? -1 : '
                      f'-4 - fault[i][3]); else wait_{p}(ok);'
                      if 'result' in [f[0] for f in positions[p]['fields']] else
                      f'  {p}: wait_{p}(ok);' for p in range(len(positions)))
    clocks_of = '\n'.join(f'  {p}: @(posedge {positions[p]["clock"]});' for p in range(len(positions)))
    # Without payload parity no checker has lanes: an empty case is not legal in every engine.
    all_lanes = '\n'.join(f"  {i}: lanes_ok = seen_lanes[{i}][{n - 1}:0] === {{{n}{{1'b1}}}};"
                          for i, (_, n) in sorted(lanes.items())) or '  default: ;'
    block = '\n'.join(f"  {i}: blocked = dut.{net[i]['blocked']};" for i in range(nc))
    ports_on = ' + '.join(f'({port} === 1\'b1)' for _, port in error_ports) or '0'
    port_of = '\n'.join(f"  {i}: own = {dict(error_ports)[c['domain']]};" for i, c in enumerate(checkers))
    total = ' '.join(f'events = events + hcount[{i}] + pcount[{i}];' for i in range(nc))
    out.append(log_hooks.get('tasks', ''))
    out.append(f'''task check; input ok; input [8*40-1:0] label; input integer i; begin
 if (ok !== 1'b1) begin $display("ASSERT_FAIL:LINK_PARITY.%0s fault=%0d pos=%0d field=%0d bit=%0d kind=%0d",
  label, i, fault[i][0], fault[i][1], fault[i][2], fault[i][6]); $fatal(1); end end endtask
task reset_network; begin
 reset_n = 0; repeat ({reset_hold}) @(posedge {slowest}); reset_n = 1; repeat ({reset_release}) @(posedge {slowest}); end endtask
integer i, ok, first, count, events, reached, unreached, header_reports, payload_reports, silent, done_before;
integer zero_reports, miss_reports, protocol_before;
reg blocked, own, lanes_ok;
initial begin
 if (!$value$plusargs("first=%d", first)) first = 0;
 if (!$value$plusargs("count=%d", count)) count = {len(rows)};
 if (!$value$plusargs("seed=%d", seed)) seed = 1;
 if (!$value$plusargs("bypass=%d", ok)) ok = 0;
 {'pipe_bypass = ok;' if any(p['name'] == 'pipe_bypass' for p in ports) else ''}
 reached = 0; unreached = 0; header_reports = 0; payload_reports = 0; silent = 0; zero_reports = 0; miss_reports = 0;
 reset_network; traffic = 1; counting = 1;
 repeat ({warmup}) @(posedge {slowest});
 events = 0; {total}
 done_before = {' + '.join(progress)};
 check(events == 0 && ({ports_on}) == 0, "FALSE_REPORT", 0);
 check(done_before > 20, "NO_TRAFFIC", 0);
 {log_hooks.get('traffic', '')}
 for (i = first; i < first + count && i < {len(rows)}; i = i + 1) begin
  counting = 0; for (k = 0; k < {nc}; k = k + 1) begin hcount[k] = 0; pcount[k] = 0; end
  counting = 1;
  miss_mode = fault[i][3] <= -3; protocol_before = protocol;
  case (fault[i][0])
{waits}
  endcase
  if (ok == 0) begin unreached = unreached + 1; $display("FAULT_UNREACHED fault=%0d pos=%0d", i, fault[i][0]); end
  else begin
   reached = reached + 1;
   if (fault[i][1] == -2) inject(3, fault[i][0], 0, 0, 0, 0);
   else inject(1, fault[i][0], fault[i][1], fault[i][2], fault[i][3], 0);
   if (fault[i][4] >= 0) inject(1, fault[i][0], fault[i][4], fault[i][5], -1, 1);
   case (fault[i][0])
{clocks_of}
   endcase
   #0.2;
   if (fault[i][1] == -2) inject(4, fault[i][0], 0, 0, 0, 0);
   else begin
    inject(2, fault[i][0], fault[i][1], 0, 0, 0);
    if (fault[i][4] >= 0) inject(2, fault[i][0], fault[i][4], 0, 0, 0);
   end
   for (k = 0; k < {observe} && hcount[fault[i][7]] + pcount[fault[i][7]] == 0; k = k + 1)
    @(posedge {slowest});
   repeat ({tail}) @(posedge {slowest});
   miss_mode = 0;
   events = 0; {total}
   check(leak == 0, "BLOCK_LEAK", i);
   // An answer changed without a report can break its burst, a reported one cannot.
   if (fault[i][3] <= -3) begin
    if (fault[i][3] == -3 || fault[i][6] != 0) check(protocol == protocol_before, "PROTOCOL", i);
    miss_reports = miss_reports + 1; end
   case (fault[i][7])
{block}
   endcase
   case (fault[i][7])
{port_of}
   endcase
   if (fault[i][6] == 0) begin
    check(events == 0 && ({ports_on}) == 0, "UNEXPECTED_REPORT", i); silent = silent + 1; end
   else begin
    check(events == 1, "REPORT_COUNT", i);
    check(fault[i][6] == 1 ? hcount[fault[i][7]] == 1 && blocked === 1'b1
                           : pcount[fault[i][7]] == 1 && blocked === 1'b0, "REPORT_KIND", i);
    check(own === 1'b1 && ({ports_on}) == 1, "ERROR_PORT", i);
    check(port_early == 0 && port_late == 0, "PORT_DELAY", i);
    if (fault[i][1] == -2) begin
     // A word of zeros fails in every payload lane as well.
     lanes_ok = 1'b1;
     case (fault[i][7])
{all_lanes}
     endcase
     check(lanes_ok, "ZERO_LANES", i);
     zero_reports = zero_reports + 1;
    end
    if (fault[i][6] == 1) header_reports = header_reports + 1; else payload_reports = payload_reports + 1;
   end
  end
  {log_hooks.get('fault', '')}
  counting = 0;
  done_before = {' + '.join(progress)};
  reset_network;
  check(({ports_on}) == 0, "RESET_CLEARS_PORT", i);
  {log_hooks.get('reset', '')}
 end
 repeat ({post}) @(posedge {slowest});
 check({' + '.join(progress)} > done_before, "TRAFFIC_AFTER_RESET", i);
 {log_hooks.get('finish', '')}
 $display("CHECK_PASS link_parity faults=%0d reached=%0d unreached=%0d header=%0d payload=%0d silent=%0d",
  count, reached, unreached, header_reports, payload_reports, silent);
 check(port_early == 0 && port_late == 0, "PORT_DELAY", i);
 $display("CHECK_COUNTS zero=%0d port_rises=%0d miss=%0d", zero_reports, port_rises, miss_reports);
 $finish;
end
endmodule''')
    return '\n'.join(out) + '\n'
