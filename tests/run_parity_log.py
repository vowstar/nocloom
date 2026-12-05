"""Read link parity faults through the APB error-log register window."""

import argparse
import concurrent.futures
import copy
import json
from pathlib import Path
import re
import subprocess
import tempfile

from cross_hardware_sim import simulate
from link_parity_bench import bench, configuration, double_faults, group_of, groups, registers
from run_link_parity import generate
from sim_engine import generated_rtl


BANK = 0x100000


def definition(kind):
    config = configuration(kind)
    config['connectivity'] = {s['name']: [t['name'] for t in config['targets']]
                              for s in config['initiators']}
    config['connectivity']['cfg'] = ['csr']
    config['initiators'].append(dict(name='cfg', protocol='apb4', data_width=32,
                                     clock_domain='main'))
    for direction in ('request', 'response'):
        graph = config['topology'][direction]
        graph['nodes'].append(dict(name='cfg_bus', **({'clock_domain': 'main'}
                                                     if kind == 'clocked' else {})))
        entry, exit = ('cfg', 'csr') if direction == 'request' else ('csr', 'cfg')
        graph['entries'].append(dict(endpoint=entry, node='cfg_bus'))
        graph['exits'].append(dict(endpoint=exit, node='cfg_bus'))
    config['error_logging'] = dict(
        registers=dict(name='csr', base=hex(BANK), size='0x1000', clock_domain='main'),
        logs=[dict(name='errors', watch_parity=True)])
    return config


def apb_tasks(base=BANK):
    return f"""
task automatic apb(input bit write, input [7:0] offset, input [31:0] data,
                   output reg [31:0] value);
 integer cycles;
 begin
  @(negedge clk_main);
  nl_i_cfg_psel = 1; nl_i_cfg_penable = 0; nl_i_cfg_pwrite = write;
  nl_i_cfg_paddr = 32'h{base:x} + offset; nl_i_cfg_pwdata = data;
  nl_i_cfg_pstrb = write ? 4'hf : 0;
  @(negedge clk_main); nl_i_cfg_penable = 1;
  @(posedge clk_main);
  for (cycles = 1; !nl_i_cfg_pready && cycles < 100; cycles = cycles+1)
   @(posedge clk_main);
  if (nl_i_cfg_pready !== 1 || nl_i_cfg_pslverr !== 0)
   $fatal(1, "parity log APB access %h", offset);
  value = nl_i_cfg_prdata;
  #0.2; nl_i_cfg_psel = 0; nl_i_cfg_penable = 0;
 end
endtask

task automatic word_is(input [7:0] offset, input [31:0] expected);
 reg [31:0] value;
 begin
  apb(0, offset, 0, value);
  if (value !== expected)
   $fatal(1, "parity log offset=%h value=%h expected=%h", offset, value, expected);
 end
endtask

task automatic control(input [31:0] data);
 reg [31:0] unused;
 apb(1, 'h04, data, unused);
endtask
"""


def choose_faults(positions):
    # A header bit and every payload parity group at every position. The two-bit
    # cases check multiple groups in one record, simultaneous header and payload,
    # and even flips within a group.
    faults = []
    for i, position in enumerate(positions):
        for k, field in enumerate(position['fields']):
            if field[2] in ('payload_parity', 'header_parity'):
                faults.extend((i, [(k, bit)]) for bit in range(field[1]))
    return faults + double_faults(positions)


def expected_groups(position, flips):
    mask = 0
    for k, bit in flips:
        group = group_of(position['fields'][k], bit)
        if group[0] == 'header':
            continue
        mask ^= 1 << group[1]
    return mask


def read_hooks(mapping, positions, faults):
    checkers = mapping['network']['link_parity']['checkers']
    index = {row['name']: i for i, row in enumerate(checkers)}
    metadata = []
    for p, flips in faults:
        pos = positions[p]
        checker = index[pos['checker']]
        response = int(checkers[checker]['direction'] == 'response')
        metadata.append((checker, response, expected_groups(pos, flips)))
    tasks = apb_tasks() + f'integer expected[0:{len(faults)-1}][0:2];\ninitial begin\n'
    for i, row in enumerate(metadata):
        tasks += ' '.join(f'expected[{i}][{j}] = {n};' for j, n in enumerate(row)) + '\n'
    tasks += 'end\n'
    return dict(
        tasks=tasks,
        traffic="word_is('h00, 'h02000020); word_is('h04, 0);",
        fault="""
  if (ok == 0) $fatal(1, "parity log fault position was not reached");
  if (fault[i][6] == 0) word_is('h04, 0);
  else begin
   word_is('h04, 'h41);
   word_is('h08, expected[i][0]);
   word_is('h0c, 2*expected[i][1] + (fault[i][6] == 2));
   word_is('h10, fault[i][6] == 1 ? 1 : expected[i][2]);
   word_is('h14, 0); word_is('h18, 0); word_is('h20, 0);
   control(1);
   word_is('h04, 'h40);
   word_is('h08, expected[i][0]);
  end""",
        reset="word_is('h04, 0); word_is('h08, 0); word_is('h0c, 0); word_is('h10, 0);")


def clear_and_overflow(mapping, positions, probes, first_data):
    index = {row['name']: i for i, row in enumerate(mapping['network']['link_parity']['checkers'])}
    chosen = []
    for direction in ('req', 'rsp'):
        p, pos = next((i, pos) for i, pos in enumerate(positions[first_data:], first_data)
                      if pos['checker'].startswith(f'parity/{direction}/'))
        field, = (i for i, f in enumerate(pos['fields']) if f[2] == 'payload_parity')
        chosen.append((p, field, index[pos['checker']]))
    signals, = (g['nets'] for g in probes['network']['groups'] if g['kind'] == 'parity_log')
    nets = {name: net for name, net, _ in signals}
    tasks = f"""
integer clear_and_capture = 0, clear_and_loss = 0;
always @(posedge clk_main) if (reset_n && dut.{nets['clear']}) begin
 if (dut.{nets['offered']}) clear_and_capture = clear_and_capture+1;
 if (dut.{nets['lost']}) clear_and_loss = clear_and_loss+1;
end
"""
    for signal, (pos, field, _) in zip(('request', 'response'), chosen):
        tasks += f"""
task automatic damage_{signal};
 integer ready_to_inject;
 begin
  wait_{pos}(ready_to_inject);
  if (!ready_to_inject) $fatal(1, "no transfer for {signal} fault");
  inject(1, {pos}, {field}, 0, -1, 0);
  @(posedge clk_main); #0.2;
  inject(2, {pos}, {field}, 0, 0, 0);
  repeat (4) @(posedge clk_main);
 end
endtask
"""
    a, z = (c[2] for c in chosen)
    tasks += f"""
task automatic log_races;
 begin
  damage_request;
  word_is('h04, 'h41); word_is('h08, {a});
  damage_response;
  word_is('h04, 'h43); word_is('h08, {a});
  control(2);
  word_is('h04, 'h41);
  control('h200);
  damage_response;
  damage_request;
  word_is('h04, 'h241); word_is('h08, {a});
  control('h203);
  word_is('h04, 'h243); word_is('h08, {z});
  word_is('h0c, 3); word_is('h10, 1);
  if (clear_and_capture != 1 || clear_and_loss != 1)
   $fatal(1, "clear race did not reach the logger");
  control(3);
  word_is('h04, 'h40);
 end
endtask
"""
    return tasks


def window_faults(mapping, positions, probes):
    index = {row['name']: i for i, row in enumerate(mapping['network']['link_parity']['checkers'])}
    signals, = (g['nets'] for g in probes['network']['groups'] if g['kind'] == 'parity_log')
    nets = {name: net for name, net, _ in signals}
    checks = []
    for i, pos in enumerate(positions):
        for kind, part in enumerate(('header_parity', 'payload_parity')):
            field, = (k for k, f in enumerate(pos['fields']) if f[2] == part)
            checker = index[pos['checker']]
            reply = int(pos['checker'].startswith('parity/rsp/'))
            # A blocked register link can stop software, so check its latched record directly.
            observation = (f"""if (dut.{nets['class']} !== 4
       || dut.{nets['parity_checker']} !== {checker}
       || dut.{nets['parity_payload']} !== 0
       || dut.{nets['parity_response']} !== {reply}
       || dut.{nets['parity_groups']} !== 1)
     $fatal(1, "blocked register link record");""" if kind == 0 else
                f"""word_is('h04, 'h41); word_is('h08, {checker});
    word_is('h0c, {2 * reply + 1}); word_is('h10, 1);""")
            access = f"""
    @(negedge clk_main);
    nl_i_cfg_psel = 1; nl_i_cfg_penable = 0; nl_i_cfg_pwrite = 0;
    nl_i_cfg_paddr = 32'h{BANK:x}; nl_i_cfg_pstrb = 0;
    @(negedge clk_main); nl_i_cfg_penable = 1;
    repeat (20) @(negedge clk_main);
    nl_i_cfg_psel = 0; nl_i_cfg_penable = 0;
""" if kind == 0 else "word_is('h00, 'h02000020);"
            checks.append(f"""
  reset_network;
  fork
   begin
    {access}
   end
   begin
    wait_{i}(found);
    if (!found) $fatal(1, "no register link transfer");
    inject(1, {i}, {field}, 0, -1, 0);
    @(posedge clk_main); #0.2;
    inject(2, {i}, {field}, 0, 0, 0);
   end
  join
  {observation}
""")
    return ("task window_faults; integer found; begin\n" + "".join(checks)
            + 'reset_network; end endtask\n'), len(checks)


def crossed_overflow(mapping, positions):
    cut = next(c for c in mapping['network']['cdc']['cuts']
               if c['name'].startswith('cut/log_bank/parity/'))
    checkers = mapping['network']['link_parity']['checkers']
    by_name = {c['name']: i for i, c in enumerate(checkers)}
    pos, site = next((i, p) for i, p in enumerate(positions)
                     if p['domain'] == cut['from_domain'] and
                     checkers[by_name[p['checker']]]['clock_domain'] == p['domain'])
    field, = (i for i, f in enumerate(site['fields']) if f[2] == 'payload_parity')
    clock = site['clock']
    idx = by_name[site['checker']]
    return f"""
task automatic damage_crossed;
 integer found;
 begin
  wait_{pos}(found);
  if (!found) $fatal(1, "no transfer for crossed fault");
  inject(1, {pos}, {field}, 0, -1, 0);
  @(posedge {clock}); #0.2;
  inject(2, {pos}, {field}, 0, 0, 0);
  repeat (12) @(posedge clk_main);
 end
endtask

task automatic crossed_drops;
 integer j, held;
 reg [31:0] status;
 begin
  damage_crossed;
  word_is('h04, 'h41); word_is('h08, {idx});
  control('h200);
  repeat ({cut['depth'] + 5}) damage_crossed;
  word_is('h04, 'h241);
  held = 0;
  for (j=0; j<{cut['depth'] + 4}; j=j+1) begin
   control('h201);
   repeat (12) @(posedge clk_main);
   apb(0, 'h04, 0, status);
   if (status[0]) begin
    held = held+1;
    word_is('h08, {idx});
   end
  end
  if (held != {cut['depth'] + 2} || status !== 'h242)
   $fatal(1, "crossed overflow records=%0d status=%h", held, status);
  control(2);
  word_is('h04, 'h40);
 end
endtask
"""


def prepare(cli, fixture, work, kind):
    config = definition(kind)
    generate(cli, config, work)
    subprocess.run([fixture, 'parity_network', str(work / 'fixture'), '--param',
                    f'config={work / "input.yaml"}', '--probes'], check=True, timeout=60)
    rtl = work / 'gen/nocloom_parity.v'
    mapping = json.loads(rtl.with_suffix('.map.json').read_text())
    probes = json.loads((work / 'fixture/probes.json').read_text())
    checkers, positions = groups(probes)
    # The configuration path remains available for software access even when a data link is blocked.
    by_name = {c['name']: c for c in checkers}
    reg_window = [p for p in positions if {'cfg', 'csr'}.intersection(
        by_name[p['checker']]['link'].split('/')[-1].split('>'))]
    data = [p for p in positions if p not in reg_window]
    positions = reg_window + data
    faults = [(p + len(reg_window), flips) for p, flips in choose_faults(data)]
    assert {by_name[p['checker']]['domain'] for p in data} == {
        d['name'] for d in config['clock_domains']}
    traffic = copy.deepcopy(config)
    traffic['initiators'] = [s for s in config['initiators'] if s['name'] != 'cfg']
    hooks = read_hooks(mapping, positions, faults)
    for s in traffic['initiators']:
        port = 'nl_i_' + s['name']
        hooks['tasks'] += f"""
always @(posedge clk_main) if (reset_n) begin
 if ({port}_bvalid && {port}_bready && {port}_bresp !== 0)
  $fatal(1, "write response status");
 if ({port}_rvalid && {port}_rready && {port}_rresp !== 0)
  $fatal(1, "read response status");
end
"""
    if kind == 'single':
        hooks['tasks'] += clear_and_overflow(mapping, positions, probes, len(reg_window))
        hooks['traffic'] += ' counting = 0; log_races; reset_network;'
    else:
        hooks['tasks'] += crossed_overflow(mapping, positions)
        hooks['traffic'] += ' counting = 0; crossed_drops; reset_network;'
    cases, extra = window_faults(mapping, reg_window, probes)
    hooks['tasks'] += cases
    hooks['finish'] = (f'traffic = 0; window_faults; '
                       f'$display("CHECK_PASS parity_log_window faults={extra}");')
    (work / 'network.v').write_text(generated_rtl(rtl))
    # Each fault position shares a clock domain with its checker (at most one pipeline slice
    # away), and the log crossing reaches clk_main within 8 cycles (under 4 slowest cycles).
    (work / 'tb.sv').write_text(bench(mapping, traffic, checkers, positions, faults,
                                      registers(rtl.read_text()), observe=24, log_hooks=hooks,
                                      tail=12, warmup=600, post=120, reset_hold=2,
                                      reset_release=4))
    return len(positions), len(faults)


def run_kind(cli, fixture, work, kind):
    case = work / kind
    positions, faults = prepare(cli, fixture, case, kind)
    rc = simulate(case, case / 'compiled', ('+seed=5',))
    log = (case / 'simulation.log').read_text()
    assert rc == 0 and re.search(rf'CHECK_PASS link_parity faults={faults} '
                                 rf'reached={faults} unreached=0 ', log), log[-4000:]
    assert 'CHECK_PASS parity_log_window' in log, log
    return kind, positions, faults


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cli', required=True)
    parser.add_argument('--fixture', required=True)
    parser.add_argument('--work', type=Path, required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='run-', dir=args.work))
    with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
        futures = [pool.submit(run_kind, args.cli, args.fixture, work, kind)
                   for kind in ('single', 'clocked')]
        for future in futures:
            kind, positions, faults = future.result()
            print(f'{kind}: {positions} positions, {faults} faults')


if __name__ == '__main__':
    main()
