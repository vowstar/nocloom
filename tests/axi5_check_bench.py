"""Check AXI5 parity across transactions and inject a fault at every inbound bit."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile

from axi5_bench import bench
from cross_hardware_sim import simulate
from sim_engine import generated_rtl


CHANNELS = ('aw', 'w', 'b', 'ar', 'r')
ADDRESS = (
    ('addrchk', 'addr', 8), ('idchk', 'id idunq', 8), ('lenchk', 'len', 0),
    ('ctlchk0', 'size burst lock prot', 0), ('ctlchk1', 'region cache qos', 0),
    ('ctlchk2', 'domain snoop', 0), ('ctlchk3', 'atop', 0), ('paschk', 'pas', 0),
    ('instprivchk', 'inst priv', 0), ('userchk', 'user', 8), ('tracechk', 'trace', 0),
    ('loopchk', 'loop', 8), ('pbhachk', 'pbha', 0), ('mpamchk', 'mpam', 0),
    ('nsaidchk', 'nsaid', 0), ('subsysidchk', 'subsysid', 0),
)
GROUPS = {
    'aw': ADDRESS, 'ar': ADDRESS,
    'w': (('datachk', 'data', 8), ('strbchk', 'strb', 8), ('lastchk', 'last', 0),
          ('userchk', 'user', 8), ('poisonchk', 'poison', 8), ('tracechk', 'trace', 0)),
    'b': (('idchk', 'id idunq', 8), ('respchk', 'resp', 0), ('userchk', 'user', 8),
          ('tracechk', 'trace', 0), ('loopchk', 'loop', 8)),
    'r': (('datachk', 'data', 8), ('idchk', 'id idunq', 8), ('respchk', 'resp', 0),
          ('lastchk', 'last', 0), ('userchk', 'user', 8), ('poisonchk', 'poison', 8),
          ('tracechk', 'trace', 0), ('loopchk', 'loop', 8)),
}


def configuration(mode, check):
    clocked = mode == 'clocked'
    domains = ('fast', 'slow') if clocked else ('main',)
    props = dict(interface_check=check, unique_id=True, write_loop_width=5, read_loop_width=7,
                 trace=True, poison=True, nsaid=True, pbha=True, mpam='partid_12',
                 subsystem_id_width=8, shareable=True, write_snoop_width=4, read_snoop_width=4,
                 atomic=True)
    alternative = dict(prot=False, priv_inst=True, pas_width=1, cache=False)
    source = dict(name='src', clock_domain=domains[0], protocol='axi5', data_width=128,
                  id_width=8, len_width=8, user_width=9, user_flags={'flag': 'user[8]'},
                  data_user_width=16, response_user_width=9, axi5=props.copy())
    target = dict(name='dst', clock_domain=domains[-1], protocol='axi5', data_width=32,
                  id_width=9, len_width=5, user=['flag'] * 9, response_user_width=9,
                  data_user_width=4, axi5=props.copy(), attributes='amba', region_port=True,
                  atomic='target', axqos_levels=[1, 2, 3, 5, 8, 9, 13, 15],
                  mappings=[dict(base='0x10000', size='0x10000', local_address='0x10000',
                                 region=9)])
    if clocked:
        source['axi5'].update(alternative)
        source['qos'] = dict(levels=dict(read=3, write=7))
    else:
        target['axi5'].update(alternative)
        source['qos'] = dict(axqos_map=list(range(8)))
    cfg = dict(
        schema_version=10, name='axi5_check', address_width=32, clock_gating=False,
        reset_ports=[dict(name='reset_n')],
        clock_domains=[dict(name=d, clock_port='clk_' + d, reset_port='reset_n') for d in domains],
        initiators=[source], targets=[target], connectivity='all',
        transport=dict(data_width=32, user_flags=['flag'], response_user_bits=9,
                       data_user_bits_per_byte=1, packet_limits=[
                           dict(source='src', target='dst', max_bytes=32)]),
        output=dict(backend='verilog', language='verilog_2001'))
    if clocked:
        def graph(entry, exit_, first, last):
            return dict(nodes=[dict(name=d, clock_domain=d) for d in domains],
                        links=[{'from': first, 'to': last}],
                        entries=[dict(endpoint=entry, node=first)],
                        exits=[dict(endpoint=exit_, node=last)])
        cfg['topology'] = dict(request=graph('src', 'dst', 'fast', 'slow'),
                               response=graph('dst', 'src', 'slow', 'fast'))
    return cfg


def endpoints(mode):
    return {'nl_i_src_': 'clk_fast' if mode == 'clocked' else 'clk_main',
            'nl_t_dst_': 'clk_slow' if mode == 'clocked' else 'clk_main'}


def plans(ports, mode, check):
    pins = {p['name']: (p['width'], p['direction']) for p in ports}
    expected = {}
    for stem in endpoints(mode):
        for ch, groups in GROUPS.items():
            for suffix, signals, size in (*groups, ('validchk', 'valid', 0),
                                          ('readychk', 'ready', 0)):
                if check != 'all' and (check != 'data' or suffix != 'datachk'):
                    continue
                fields = [stem + ch + name for name in signals.split()
                          if stem + ch + name in pins]
                if not fields:
                    continue
                bits = [(field, i) for field in fields for i in range(pins[field][0])]
                name = stem + ch + suffix
                chunks = [bits[i:i + size] for i in range(0, len(bits), size)] if size else [bits]
                expected[name] = (chunks, fields, stem, ch,
                                  suffix in ('validchk', 'readychk'), ch + suffix != 'brespchk')
                assert pins.get(name) == (len(chunks), pins[fields[0]][1]), name
    actual = {name for name in pins if re.search(r'chk[0-9]?$', name)}
    assert actual == set(expected), (actual - set(expected), set(expected) - actual)
    for stem in endpoints(mode):
        assert pins.get(stem + 'check_error') == (None if check == 'none' else (5, 'output'))
    return pins, expected


def expression(chunks, odd, prefix=''):
    def parity(bits):
        vector = ', '.join(f'{prefix}{name}[{i}]' for name, i in reversed(bits))
        return ('~^' if odd else '^') + '{' + vector + '}'
    return '{' + ', '.join(parity(bits) for bits in reversed(chunks)) + '}'


def transactions(mode):
    out = []
    for i in range(12):
        p = i & 1
        addr = 0x10000 + i * 0x100
        size, length = (4, 7) if i % 3 else (2, 11)
        drive = dict(idunq=(1, p), loop=(7, i * 9), trace=(1, p), nsaid=(4, i),
                     mpam=(14, i * 619), pbha=(4, 15 - i), subsysid=(8, i * 17),
                     user=(9, p << 8), domain=(2, 3), snoop=(4, 0))
        if mode == 'clocked':
            drive.update(priv=(1, p), inst=(1, 1 - p), pas=(1, p))
        else:
            drive.update(prot=(3, i & 7), cache=(4, 3), qos=(3, i & 7))
        if i % 2 == 0:
            drive['atop'] = (6, 0)
        out.append(dict(index=i, source='src', target='dst', write=i % 2 == 0, addr=addr,
                        lo=addr, hi=addr + ((length + 1) << size), id=i % 4, burst=1,
                        size=size, len=length, drive=drive, expect={}))
    for k, atop in enumerate((0x10, 0x1b)):
        i = 12 + k
        p = i & 1
        addr = 0x10000 + i * 0x100
        drive = dict(idunq=(1, p), loop=(7, i * 9), trace=(1, p), nsaid=(4, i),
                     mpam=(14, i * 619), pbha=(4, 15 - i), subsysid=(8, i * 17),
                     user=(9, p << 8), domain=(2, 0), snoop=(4, 0), atop=(6, atop))
        if mode == 'clocked':
            drive.update(priv=(1, p), inst=(1, 1 - p), pas=(1, p))
        else:
            drive.update(prot=(3, i & 7), cache=(4, 3), qos=(3, i & 7))
        out.append(dict(index=i, source='src', target='dst', write=True, addr=addr,
                        lo=addr, hi=addr + 4, id=i % 4, burst=1, size=2, len=0,
                        drive=drive, expect=dict(atop=(6, atop))))
    return out


def traffic(cfg, ports, pins, groups, mode):
    derived, monitors = {}, []
    for name, (chunks, _, stem, channel, control, odd) in groups.items():
        want = expression(chunks, odd)
        if pins[name][1] == 'input':
            derived[name] = want
        else:
            enabled = '1' if control else stem + channel + 'valid'
            monitors.append(f'if ({enabled}) check({name} === {want}, "GENERATE {name}");')
    for stem, clk in endpoints(mode).items():
        body = [s for s in monitors if f'GENERATE {stem}' in s]
        if stem + 'check_error' in pins:
            body.append(f'check({stem}check_error === 5\'b0, "FALSE_ERROR {stem}");')
        for ch in CHANNELS:
            # This trace also compares the exact transfer times against mode none.
            body.append(f'if ({stem}{ch}valid && {stem}{ch}ready) '
                        f'$display("TRANSFER {stem}{ch} %0t", $time);')
        monitors.append(f'always @(posedge {clk}) if (reset_n) begin\n'
                        + '\n'.join(body) + '\nend')
    blocks = '\n'.join(s for s in monitors if s.startswith('always'))
    return bench(cfg, ports, transactions(mode), 0, 'nocloom_axi5_check', 'AXI5_CHECK_TRAFFIC',
                 derived, blocks)


def fault_vectors(pins, groups):
    for name, (_, fields, stem, ch, control, _) in groups.items():
        if pins[name][1] == 'input':
            for pin in [*fields, name]:
                yield pin, stem, ch, control


def fault_bench(pins, groups, mode):
    inputs = {p: w for p, (w, d) in pins.items() if d == 'input' and p.startswith('nl_')}
    codes = {p: i for i, p in enumerate(inputs)}
    clocks = endpoints(mode)
    clocks_code = 'always #5 clk_main = ~clk_main;'
    if mode == 'clocked':
        clocks_code = 'always #5 clk_fast = ~clk_fast; always #7 clk_slow = ~clk_slow;'
    declarations, initializes = [], []
    for pin, (size, direction) in pins.items():
        if pin in inputs:
            code = codes[pin]
            if pin in groups:
                chunks, _, _, _, _, odd = groups[pin]
                declarations.append(f'wire [{size - 1}:0] good_{pin} = '
                                    f'{expression(chunks, odd, "good_")};')
            else:
                declarations.append(f'reg [{size - 1}:0] good_{pin};')
                initializes.append(f'good_{pin} = 0;')
            declarations.append(f'wire [{size - 1}:0] {pin} = good_{pin} ^ '
                                f'((fault_pin == {code}) ? ({size}\'d1 << fault_bit) : 0);')
        elif direction == 'output':
            declarations.append(f'wire [{size - 1}:0] {pin};')
    cases = []
    for pin, stem, ch, control in fault_vectors(pins, groups):
        clk = clocks[stem]
        other = next(e for e in clocks if e != stem)
        error = stem + 'check_error'
        channel = CHANNELS.index(ch)
        for bit in range(inputs[pin]):
            label = f'{pin}[{bit}]'
            event = f"check({error} === 5'd{1 << channel}, \"MISSED {label}\");"
            quiet = f'check({error} === 0 && {other}check_error === 0, "QUIET {label}");'
            lines = ['new_case();', f'@(negedge {clk});',
                     f'fault_pin = {codes[pin]}; fault_bit = {bit};']
            if not control:
                lines += [f'@(posedge {clk}); #1; {quiet}', f'@(negedge {clk});',
                          f'good_{stem}{ch}valid = 1;']
            lines += [f'@(posedge {clk}); #1; {event}',
                      f'check({other}check_error === 0, "WRONG_PORT {label}");']
            if control:
                lines += [f'repeat (3) begin @(posedge {clk}); #1; {quiet} end',
                          f'@(negedge {clk}); fault_pin = -1;',
                          f'@(posedge {clk}); #1; {quiet}',
                          f'@(negedge {clk}); fault_pin = {codes[pin]};',
                          f'@(posedge {clk}); #1; {event}']
            cases.append(' '.join(lines))
    clk = clocks['nl_i_src_']
    wdata = codes['nl_i_src_wdata']
    cache = 'good_nl_i_src_awcache = 3;' if 'nl_i_src_awcache' in pins else ''
    stall = f'''
  new_case();
  @(negedge {clk}); good_nl_i_src_wvalid = 1;
  repeat (2) begin
    @(posedge {clk}); #1;
    check(!nl_i_src_wready && nl_i_src_check_error === 0, "HELD_CLEAN");
  end
  @(negedge {clk}); fault_pin = {wdata}; fault_bit = 0;
  @(posedge {clk}); #1;
  check(!nl_i_src_wready && nl_i_src_check_error === 5'd2, "HELD_FIRST_ERROR");
  repeat (4) begin
    @(posedge {clk}); #1;
    check(!nl_i_src_wready && nl_i_src_check_error === 0, "HELD_DUPLICATE");
  end
  @(negedge {clk}); fault_pin = -1;
  @(posedge {clk}); #1;
  check(nl_i_src_check_error === 0, "HELD_RECOVER");
  @(negedge {clk}); fault_pin = {wdata};
  @(posedge {clk}); #1;
  check(nl_i_src_check_error === 0, "HELD_RECURRENCE");
  @(negedge {clk});
  good_nl_i_src_awaddr = 32'h10000;
  good_nl_i_src_awsize = 2;
  good_nl_i_src_awburst = 1;
  good_nl_i_src_awlen = 1;
  {cache}
  good_nl_i_src_awvalid = 1;
  good_nl_t_dst_awready = 1;
  good_nl_t_dst_wready = 1;
  fork
    begin
      @(posedge {clk});
      while (!nl_i_src_awready) @(posedge {clk});
      @(negedge {clk}); good_nl_i_src_awvalid = 0;
    end
    begin
      @(posedge {clk});
      while (!nl_i_src_wready) @(posedge {clk});
      #1; check(nl_i_src_check_error === 0, "HELD_TRANSFER");
    end
  join
  @(negedge {clk}); good_nl_i_src_wlast = 1;
  @(posedge {clk}); #1;
  check(nl_i_src_check_error === 5'd2, "NEXT_BEAT");
'''
    return f"""`timescale 1ns/1ps
module tb;
reg clk_main = 0, clk_fast = 0, clk_slow = 0, reset_n;
{clocks_code}
integer fault_pin, fault_bit;
{chr(10).join(declarations)}
nocloom_axi5_check dut({', '.join(f'.{p}({p})' for p in pins)});
task automatic check(input ok, input string message);
  if (!ok) $fatal(1, "CHECK_FAIL: %s", message);
endtask
task automatic new_case;
  begin
    reset_n = 0;
    fault_pin = -1;
    {' '.join(initializes)}
    #43;
    check(nl_i_src_check_error === 0 && nl_t_dst_check_error === 0, "RESET");
    reset_n = 1;
    #43;
    check(nl_i_src_check_error === 0 && nl_t_dst_check_error === 0, "IDLE");
  end
endtask
initial begin
  {chr(10).join(cases)}
  {stall}
  $display("AXI5_CHECK_FAULTS bits={len(cases)}");
  $display("CHECK_PASS");
  $finish;
end
initial begin
  #300000;
  $fatal(1, "CHECK_FAIL: FAULT_TIMEOUT");
end
endmodule
"""


def generate(cli, work, cfg):
    work.mkdir()
    definition = work / 'network.yaml'
    definition.write_text(json.dumps(cfg, indent=1) + '\n')
    command = [cli, 'generate', str(definition), '--out-dir', str(work / 'generated')]
    result = subprocess.run(command, capture_output=True, text=True, timeout=120)
    if result.returncode:
        raise RuntimeError(result.stderr)
    out = work / 'generated' / 'nocloom_axi5_check'
    rtl = generated_rtl(out.with_suffix('.v'))
    ports = json.loads(out.with_suffix('.map.json').read_text())['ports']
    return rtl, ports


def run(work, rtl, tb):
    (work / 'network.v').write_text(rtl)
    (work / 'tb.sv').write_text(tb)
    code = simulate(work, work / 'cache')
    log = (work / 'simulation.log').read_text()
    if code or 'CHECK_PASS' not in log or 'CHECK_FAIL' in log:
        raise RuntimeError(log[-4000:])
    return log


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--cli', required=True)
    ap.add_argument('--work', required=True, type=Path)
    ap.add_argument('--mode', required=True, choices=('switch', 'clocked', 'data'))
    args = ap.parse_args()
    mode, check = ('switch', 'data') if args.mode == 'data' else (args.mode, 'all')
    args.work.mkdir(parents=True, exist_ok=True)
    base = Path(tempfile.mkdtemp(prefix='run-', dir=args.work)).resolve()
    traces = []
    for selection in ('none', check):
        work = base / selection
        cfg = configuration(mode, selection)
        rtl, ports = generate(args.cli, work, cfg)
        pins, groups = plans(ports, mode, selection)
        log = run(work, rtl, traffic(cfg, ports, pins, groups, mode))
        mark = next(line for line in log.splitlines() if line.startswith('AXI5_CHECK_TRAFFIC'))
        assert int(re.search(r'split=(\d+)', mark)[1]) > 0, mark
        traces.append(sorted(line for line in log.splitlines() if line.startswith('TRANSFER')))
    assert traces[0] and traces[0] == traces[1], 'CHECK_FAIL: changed transaction timing'
    faults = base / 'faults'
    faults.mkdir()
    log = run(faults, rtl, fault_bench(pins, groups, mode))
    print(mark, f'transfers={len(traces[0])}')
    print(next(line for line in log.splitlines() if line.startswith('AXI5_CHECK_FAULTS')))


if __name__ == '__main__':
    main()
