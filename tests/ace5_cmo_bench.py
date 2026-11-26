"""Drive read cache maintenance and check target handshakes and R completions."""

import argparse
from dataclasses import dataclass
from pathlib import Path
import tempfile

from ahb5_domain import generate, harness, topology
from cross_hardware_sim import simulate


OPS = {'clean_shared': 8, 'clean_invalid': 9, 'make_invalid': 13}
MODES = ('mixed', 'clocked', 'wide', 'plain', 'interleaved')


def configuration(mode, enabled):
    clocked = mode == 'clocked'
    bits = {'mixed': 64, 'clocked': 128, 'wide': 1024, 'plain': 32, 'interleaved': 32}[mode]
    source = {'name': 'cpu', 'protocol': 'axi5' if mode == 'plain' else 'ace5_lite',
              'clock_domain': 'main', 'data_width': bits, 'len_width': 8, 'id_width': 3,
              'axi5': {'cmo_on_read': enabled, 'read_snoop_width': 4}}
    targets = []

    def add(name, width, protocol='ace5_lite', cmo=True, **extra):
        base = (len(targets) + 1) << 16
        local = 0x2000 if name == 'mainmem' else 0
        target = {'name': name, 'protocol': protocol, 'data_width': width, 'id_width': 4,
                  'clock_domain': 'slow' if clocked else 'main', 'attributes': 'amba',
                  'mappings': [{'base': hex(base), 'size': '0x1000', 'local_address': hex(local)}],
                  **extra}
        if protocol != 'axi4':
            target['axi5'] = {'cmo_on_read': enabled and cmo, 'read_snoop_width': 4}
        targets.append(target)
        return target

    add('mainmem', {'mixed': 32, 'clocked': 64, 'wide': 512, 'plain': 32, 'interleaved': 32}[mode])
    add('other', {'mixed': 128, 'clocked': 32, 'wide': 1024, 'plain': 64, 'interleaved': 32}[mode],
        'axi5' if mode in ('mixed', 'plain') else 'ace5_lite')
    if mode == 'mixed':
        add('legacy', 32, 'axi4')
        add('disabled', 64, cmo=False)
        add('writeonly', 32, 'axi4', access='write_only')
        sub = add('subline', 32)
        base = int(sub['mappings'][0]['base'], 16)
        sub['mappings'] = [{'base': hex(base), 'size': '0x20'},
                           {'base': hex(base + 32), 'size': '0x20', 'local_address': '0x40'}]
    transport = {'data_width': 32}
    if mode in ('mixed', 'clocked'):
        transport['packet_limits'] = [{'source': 'cpu', 'target': 'mainmem', 'max_bytes': 16}]
    if mode == 'mixed':
        transport['response_user_bits'] = 2
        for endpoint in [source, *targets[:2]]:
            endpoint['response_user_width'] = 2
            endpoint['axi5'].update(poison=True, trace=True)
    if clocked:
        transport['max_outstanding'] = 4

    cfg = {
        'schema_version': 10, 'name': 'ace5_cmo', 'address_width': 32, 'clock_gating': False,
        'reset_ports': [{'name': 'reset_n'}],
        'clock_domains': [{'name': d, 'clock_port': 'clk_' + d, 'reset_port': 'reset_n'}
                          for d in (['main', 'slow'] if clocked else ['main'])],
        'initiators': [source], 'targets': targets, 'connectivity': 'all',
        'output': {'backend': 'verilog', 'language': 'verilog_2001'},
    }
    if clocked:
        cfg['topology'] = topology(['cpu'], [t['name'] for t in targets])
    if mode == 'interleaved':
        cfg['clock_gating'] = True
        cfg['test_ports'] = [{'name': 'test'}]
        cfg['clock_domains'][0]['test_port'] = 'test'
        source['max_outstanding'] = 4
        for target in targets:
            target.update(len_width=8, max_outstanding=4, read_interleaving_disabled=False)
    else:
        cfg['transport'] = transport
    return cfg


@dataclass(frozen=True)
class Read:
    label: str
    target: str
    address: int
    local: int
    snoop: int
    domain: int
    size: int
    length: int
    burst: int
    cache: int
    lock: int
    response: int
    forwarded: bool
    beats: int = 1


def cases(cfg, mode, ordinary, enabled):
    source = cfg['initiators'][0]
    word = source['data_width'] // 8
    targets = {t['name']: t for t in cfg['targets']}
    rows = []

    def add(label, target='mainmem', snoop=8, domain=0, size=min(word, 64).bit_length() - 1,
            length=64 // min(word, 64) - 1, burst=1, cache=15, lock=0, offset=0,
            response=0, forwarded=True, beats=1):
        mapping = targets[target]['mappings'][0]
        step = 0 if target == 'subline' else sum(r.target == target for r in rows) * 128
        address = int(mapping['base'], 16) + step + offset
        local = int(mapping.get('local_address', '0'), 16) + step + (offset // 64) * 64
        rows.append(Read(label, target, address, local, snoop, domain, size, length,
                         burst, cache, lock, response, forwarded, beats))

    add('ordinary', snoop=0, size=min(word, 8).bit_length() - 1, length=0)
    if ordinary:
        return rows
    if not enabled:
        add('source_disabled', snoop=13, length=3, response=2, forwarded=False, beats=4)
        return rows

    for op, snoop in OPS.items():
        for domain in ((0,) if mode == 'plain' else (0, 1, 2)):
            add(f'{op}_domain_{domain}', snoop=snoop, domain=domain, cache=2 if domain == 0 else 15)
        add(f'{op}_other', 'other', snoop=snoop, cache=7)
        if word < 64:
            add(f'{op}_wrap', snoop=snoop, burst=2, offset=word, cache=6)
    add('target_slverr', snoop=9, response=2)
    for label, fields in {
        'device': {'cache': 0},
        'reserved_cache': {'cache': 4},
        'exclusive': {'lock': 1},
        'fixed': {'burst': 0},
        'reserved_burst': {'burst': 3},
        'misaligned_incr': {'offset': 1},
        'bad_length': {'length': 2},
        'bad_size': {'size': 0},
        'persistent': {'snoop': 10},
        'reserved_snoop': {'snoop': 12, 'length': 0},
    }.items():
        add(label, **fields, response=2, forwarded=False)
    if mode != 'plain':
        add('system', domain=3, response=2, forwarded=False)
    if word < 64:
        add('misaligned_wrap', burst=2, offset=1, response=2, forwarded=False)
    else:
        add('one_beat_wrap', burst=2, response=2, forwarded=False)
        add('upper_half_downsize', offset=64)
        add('upper_half_equal', 'other', offset=64)
    if mode == 'mixed':
        for target in ('legacy', 'disabled', 'writeonly', 'subline'):
            add(target, target, response=2, forwarded=False)
        add('shareable_to_nsh', 'other', domain=2, response=2, forwarded=False)
        add('unmapped', offset=0x10000 + 0x8000, response=2, forwarded=False)
        add('ordinary_burst', 'other', snoop=0, size=3, length=3, beats=4)
    return rows


def manager(cfg, cases_, ports, mode):
    p = 'nl_i_cpu_'
    names = {port['name'] for port in ports}
    domain = f'{p}ardomain = domain;' if p + 'ardomain' in names else ''
    sideband = ''
    if p + 'ruser' in names:
        sideband = f"""
      check({p}ruser == (forwarded ? 2'b10 : 2'b00), label_);
      if (dataless) check({p}rpoison == 0, label_);
      if (forwarded && resp == 0) check({p}rtrace, label_);"""
    calls = []
    sends = []
    responses = []
    for k, read in enumerate(cases_):
        sends.append(f'send_ar("{read.label}", 32\'h{read.address:08x}, {read.snoop}, {read.domain}, '
                     f'{read.size}, {read.length}, {read.burst}, {read.cache}, {read.lock}, {k % 8});')
        responses.append(f'take_r("{read.label}", {k % 8}, {read.response}, {read.beats}, '
                         f'{int(read.snoop != 0)}, {int(read.forwarded)}, {k});')
    k = 0
    while k < len(sends):
        batch = 2 if mode in ('clocked', 'interleaved') and len(sends) > 2 and k in (0, 2, 6) else 1
        calls.extend(sends[k:k+batch])
        calls.extend(responses[k:k+batch])
        k += batch
    width = min(cfg['initiators'][0]['data_width'], 64)
    return f"""
integer cycle = 0;
always @(posedge clk_main) cycle <= cycle + 1;
integer started [0:7];
bit seen [0:{len(cases_) - 1}];
task automatic send_ar(input string label_, input [31:0] addr, input [3:0] op,
                       input [1:0] domain, input [2:0] size, input [7:0] len,
                       input [1:0] burst, input [3:0] cache, input bit lock, input [2:0] id);
  @(negedge clk_main);
  {p}arvalid = 1; {p}araddr = addr; {p}arsnoop = op; {domain}
  {p}arsize = size; {p}arlen = len; {p}arburst = burst; {p}arcache = cache;
  {p}arlock = lock; {p}arid = id;
  @(posedge clk_main); while (!{p}arready) @(posedge clk_main);
  started[id] = cycle;
  @(negedge clk_main); {p}arvalid = 0;
endtask

task automatic take_r(input string label_, input [2:0] id, input [1:0] resp, input int beats,
                      input bit dataless, input bit forwarded, input int row);
  integer offered;
  @(posedge clk_main); while (!{p}rvalid) @(posedge clk_main);
  offered = cycle;
  repeat (3) begin
    @(posedge clk_main);
    check({p}rvalid && {p}rid == id && {p}rresp == resp, label_);
  end
  @(negedge clk_main); {p}rready = 1;
  for (integer i = 0; i < beats; i = i + 1) begin
    @(posedge clk_main); while (!{p}rvalid) @(posedge clk_main);
    check({p}rid == id && {p}rresp == resp && {p}rlast == (i == beats - 1), label_);
    if (dataless) check({p}rdata == 0, label_);
    else check({p}rdata[{width - 1}:0] == {width}'h{'a5' * (width // 8)}, label_);
    check(seen[row] == forwarded, label_);
    {sideband}
  end
  $display("READ %s %0d", label_, offered - started[id]);
  @(negedge clk_main); {p}rready = 0;
endtask

initial begin
  wait (reset_n);
  {chr(10).join(calls)}
  repeat (8) begin
    @(posedge clk_main);
    check(!{p}rvalid, "extra completion");
  end
  $display("ACE5_CMO_PASS");
  $finish;
end
"""


def subordinate(target, rows, ports):
    name = target['name']
    p = f'nl_t_{name}_'
    if target.get('access') == 'write_only':
        return f'always @(posedge clk_main) if (reset_n) check(!{p}awvalid, "unexpected AW");'
    names = {port['name'] for port in ports}
    clk = 'clk_' + target['clock_domain']
    width = target['data_width']
    word = min(width // 8, 64)
    expected = []
    for k, read in enumerate(rows):
        if read.target != name or not read.forwarded:
            continue
        expected.append(f"      32'h{read.local:08x}: begin")
        expected.append(f'        check(!seen[{k}], "duplicate {read.label}"); seen[{k}] = 1;')
        if p + 'arsnoop' in names:
            expected.append(f'        check({p}arsnoop == {read.snoop}, "{read.label} opcode");')
        if p + 'ardomain' in names:
            expected.append(f'        check({p}ardomain == {read.domain}, "{read.label} domain");')
        if read.snoop:
            expected.append(f'        check({p}arlen == {64 // word - 1} && '
                            f'{p}arsize == {word.bit_length() - 1} && {p}arburst == 1, '
                            f'"{read.label} shape");')
            expected.append(f'        check({p}arcache == {read.cache} && !{p}arlock, '
                            f'"{read.label} attributes");')
        expected.append(f'        beats = {"1" if read.snoop else p + "arlen + 1"};'
                        f' response = {read.response};')
        expected.append('      end')
    sideband = (f"{p}ruser = 2'b10; {p}rtrace = 1; {p}rpoison = '1;"
                if p + 'ruser' in names else '')
    return f"""
always @(posedge {clk}) if (reset_n) check(!{p}awvalid, "unexpected AW at {name}");
initial begin : respond_{name}
  integer beats;
  reg [{target['id_width'] - 1}:0] id;
  reg [1:0] response;
  wait (reset_n);
  forever begin
    @(posedge {clk}); while (!{p}arvalid) @(posedge {clk});
    repeat (2) @(posedge {clk});
    @(negedge {clk}); {p}arready = 1;
    @(posedge {clk});
    check({p}arvalid, "AR withdrawn at {name}");
    case ({p}araddr)
{chr(10).join(expected)}
      default: check(0, $sformatf("unexpected AR at {name} %h", {p}araddr));
    endcase
    id = {p}arid;
    @(negedge {clk}); {p}arready = 0;
    repeat (2) @(negedge {clk});
    for (integer i = 0; i < beats; i = i + 1) begin
      {p}rvalid = 1; {p}rid = id; {p}rresp = response; {p}rlast = (i == beats - 1);
      {p}rdata = {{{width // 8}{{8'ha5}}}};
      {sideband}
      @(posedge {clk}); while (!{p}rready) @(posedge {clk});
      @(negedge {clk}); {p}rvalid = 0;
    end
  end
end
"""


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--cli', type=Path, required=True)
    p.add_argument('--work', type=Path, required=True)
    p.add_argument('--mode', choices=MODES, required=True)
    p.add_argument('--disable', action='store_true')
    p.add_argument('--ordinary-only', action='store_true')
    args = p.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='cmo-', dir=args.work))
    cfg = configuration(args.mode, not args.disable)
    rtl, ports = generate(args.cli.resolve(), work / 'design', cfg)
    rows = cases(cfg, args.mode, args.ordinary_only, not args.disable)
    bench = manager(cfg, rows, ports, args.mode)
    for target in cfg['targets']:
        bench += subordinate(target, rows, ports)
    (work / 'network.v').write_text(rtl)
    (work / 'tb.sv').write_text(harness('nocloom_' + cfg['name'], ports, bench))
    return simulate(work, work / 'cache')


if __name__ == '__main__':
    raise SystemExit(main())
