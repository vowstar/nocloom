"""Link parity checks (docs/link-parity.md).

--faults KIND flips every protected bit and every parity bit at every fault position of the
'single' or 'clocked' network and expects one report from the segment's checker; double flips
follow the parity groups. The 'miss' network, with header parity alone and with both parts, also
flips the header bits of decode miss answers with even and odd counts. --traffic runs the scoreboarded stress traffic with and without parity
and compares the testbench observations. --configuration checks the definition rules.
"""
import argparse
import copy
import json
import re
import subprocess
import tempfile
from pathlib import Path

from cross_hardware_sim import simulate
from link_parity_bench import (HEADER, MISS, ZERO, bench, configuration, double_faults, expectation,
                               groups, header_faults, miss_faults, registers, single_faults,
                               zero_faults)
from sim_engine import generated_rtl


def generate(cli, config, case, expect=0):
    case.mkdir(parents=True, exist_ok=True)
    path = case / 'input.yaml'
    path.write_text(json.dumps(config, indent=1) + '\n')
    result = subprocess.run([cli, 'generate', str(path), '--out-dir', str(case / 'gen')],
                            capture_output=True, text=True, timeout=300)
    (case / 'generate.log').write_text(result.stdout + result.stderr)
    assert result.returncode == expect, result.stderr
    return result


def faults(cli, fixture, kind, work, bypass, subset, payload=True):
    config = configuration(kind, payload=payload)
    # Misses of the first initiator travel to the first target, which answers each read miss with
    # one word that holds its beat count (decode_packet.hpp): the MISS faults flip its data.
    config['initiators'][0]['default_target'] = config['targets'][0]['name']
    case = work / f'{kind}_bypass{bypass}' if payload else work / f'{kind}_header'
    generate(cli, config, case)
    subprocess.run([fixture, 'parity_network', str(case / 'fixture'), '--param',
                    f'config={case / "input.yaml"}', '--probes'], check=True, timeout=300)
    product = (case / 'gen/nocloom_parity.v').read_text()
    # The fixture's nets name the product module: the same bytes.
    assert (case / 'fixture/network.v').read_text() == product
    mapping = json.loads((case / 'gen/nocloom_parity.map.json').read_text())
    probes = json.loads((case / 'fixture/probes.json').read_text())
    checkers, positions = groups(probes)
    assert len(checkers) == len(mapping['network']['link_parity']['checkers'])
    chosen = single_faults(positions) + double_faults(positions)
    if subset:
        chosen = chosen[::subset]
        if kind == 'wide':
            # Guarantee upper data-word faults above 32 bytes (slices 8..31) are always exercised.
            extra_wide = []
            seen = {(p, tuple(flips)) for p, flips in chosen if isinstance(flips, list)}
            for p, pos in enumerate(positions):
                slices = [
                    (f, field[3])
                    for f, field in enumerate(pos['fields'])
                    if field[2] == 'payload' and field[0] == f'data{field[3]}' and field[3] >= 8
                ]
                if slices:
                    for f, _ in (slices[0], slices[-1]):
                        key = (p, ((f, 0),))
                        if key not in seen:
                            seen.add(key)
                            extra_wide.append((p, [(f, 0)]))
                    last_f = slices[-1][0]
                    for pair in ([(last_f, 1), (last_f, 6)], [(slices[0][0], 2), (last_f, 5)]):
                        key = (p, tuple(pair))
                        if key not in seen:
                            seen.add(key)
                            extra_wide.append((p, pair))
                for f, field in enumerate(pos['fields']):
                    if field[2] == 'payload_parity' and field[1] > 8:
                        for b in sorted({8, field[1] - 1}):
                            key = (p, ((f, b),))
                            if key not in seen:
                                seen.add(key)
                                extra_wide.append((p, [(f, b)]))
            chosen += extra_wide
    # Every run holds each position at zero once, and flips the data of decode miss answers.
    assert 'error_logging' not in config
    off_path = [e['name'] for e in config['targets'][1:] + config['initiators'][1:]]
    missed = miss_faults(positions, checkers, off_path)
    chosen += zero_faults(positions) + (missed[::subset] if subset else missed)
    if kind == 'miss':
        chosen += header_faults(positions, checkers, off_path)
    (case / 'faults.json').write_text(json.dumps(chosen) + '\n')
    (case / 'network.v').write_text(generated_rtl(case / 'gen/nocloom_parity.v'))
    (case / 'tb.sv').write_text(bench(mapping, config, checkers, positions, chosen,
                                      registers(product)))
    rc = simulate(case, work / 'compiled', (f'+bypass={bypass}', '+seed=5'))
    log = (case / 'simulation.log').read_text()
    match = re.search(r'CHECK_PASS link_parity faults=(\d+) reached=(\d+) unreached=(\d+) '
                      r'header=(\d+) payload=(\d+) silent=(\d+)', log)
    extra = re.search(r'CHECK_COUNTS zero=(\d+) port_rises=(\d+) miss=(\d+)', log)
    assert rc == 0 and match and extra, log[-4000:]
    counts = dict(zip(('faults', 'reached', 'unreached', 'header', 'payload', 'silent', 'zero',
                       'port_rises', 'miss'), map(int, match.groups() + extra.groups())))
    expected = {0: 0, 1: 0, 2: 0}
    for p, flips in chosen:
        expected[expectation(positions[p], flips)] += 1
    assert counts['unreached'] == 0, counts
    assert counts['zero'] == sum(flips == ZERO for _, flips in chosen) == len(positions), counts
    assert counts['miss'] == sum(flips[0] in (MISS, HEADER) for _, flips in chosen) > 0, counts
    # Each reported fault raises its domain's port once, two cycles after the report.
    assert counts['port_rises'] == counts['header'] + counts['payload'], counts
    assert (counts['silent'], counts['header'], counts['payload']) == (
        expected[0], expected[1], expected[2]), (counts, expected)
    return dict(kind=kind, bypass=bypass, parts='both' if payload else 'header',
                checkers=len(checkers), positions=len(positions), **counts)


def with_parity(config, header=True, payload=True):
    config = copy.deepcopy(config)
    config.setdefault('transport', {})['link_parity'] = {'header': header, 'payload': payload}
    for domain in config['clock_domains']:
        domain['parity_error_port'] = 'parity_' + domain['name']
    return config


def watch_ports(text, config, mapping):
    """A bench that fails on any parity report and prints a digest of every other output at every
    edge of its clock, so that two networks compare cycle by cycle."""
    lines = ''.join(f"always @(posedge {d['clock_port']}) if (dut.parity_{d['name']} === 1'b1) begin "
                    f'$display("ASSERT_FAIL:LINK_PARITY.FALSE_REPORT"); $fatal(1); end\n'
                    for d in config['clock_domains'] if 'parity_error_port' in d)
    outputs = [p for p in mapping['ports'] if p['direction'] == 'output'
               and p['signal'] != 'parity_error']
    for clock in sorted({p['clock'] for p in outputs}):
        terms = []
        for p in outputs:
            if p['clock'] != clock:
                continue
            for low in range(0, p['width'], 64):
                high = min(low + 64, p['width']) - 1
                terms.append(f"dut.{p['name']}[{high}:{low}]" if p['width'] > 1 else 'dut.' + p['name'])
        mix = ''.join(f' digest_{clock} = {{digest_{clock}[62:0], digest_{clock}[63]}} ^ {t};'
                      for t in terms)
        lines += (f'reg [63:0] digest_{clock} = 0; always @(posedge {clock}) begin{mix} end\n'
                  f'final $display("OUTPUT_DIGEST {clock} %h", digest_{clock});\n')
    assert text.count('endmodule') >= 1
    head, tail = text.rsplit('endmodule', 1)
    return head + lines + 'endmodule' + tail


def traffic_observations(log):
    prefixes = ("STRESS_PASS ", "MULTI_BURSTS ", "UNEXPECTED_BRESP ", "UNEXPECTED_RRESP ",
                "RDATA ", "MEM_MISMATCH ", "AXI4_TARGET_PASS ", "HOLD_OBSERVATION ",
                "SOURCE_PROGRESS ", "TARGET_PROGRESS ", "OUTPUT_DIGEST ", "ASSERT_FAIL:")
    return [line for line in log.splitlines() if line.startswith(prefixes)]


def traffic(cli, work):
    """Compare scoreboarded traffic through pipelines and width conversion across three domains."""
    from run_link_pipeline import pipeline_configuration
    from axi4_width_stress_bench import bench as stress_bench
    from graph_clocked_bench import write_bench
    rows = []
    plain = pipeline_configuration('bounded32')
    for link, pipe in zip(plain['topology']['request']['links'] + plain['topology']['response']['links'],
                          [dict(slice='half'), dict(slice='backward'), dict(slice='full'),
                           dict(slice='forward')]):
        link['pipeline'] = pipe
    logs = {}
    for label, config in (('off', plain), ('on', with_parity(plain))):
        case = work / f'stress_{label}'
        generate(cli, config, case)
        mapping = json.loads((case / 'gen/nocloom_stress.map.json').read_text())
        (case / 'network.v').write_text(generated_rtl(case / 'gen/nocloom_stress.v'))
        text = stress_bench('bounded32', mapping, False)
        (case / 'tb.sv').write_text(watch_ports(text, config, mapping))
        rc = simulate(case, work / 'compiled', ('+seed=23', '+segs=6'))
        log = (case / 'simulation.log').read_text()
        assert rc == 0 and re.search(r'STRESS_PASS .*unexpected_err=0(?:\s|$)', log), log[-3000:]
        logs[label] = traffic_observations(log)
    assert logs['off'] == logs['on'] and any('OUTPUT_DIGEST' in x for x in logs['on']), \
        'Parity changed the stress traffic'
    rows.append(dict(case='stress_bounded32', status='PASS', lines=len(logs['on'])))
    source = Path(__file__).resolve().parents[1]
    text = (source / 'examples/axi4_graph_clocked.yaml').read_text()
    text = text.replace('transport:\n', 'transport:\n  link_parity: {header: true, payload: true}\n')
    for name in ('main', 'middle', 'target'):
        text = text.replace(f'{{name: {name}, clock_port:', f'{{name: {name}, parity_error_port: '
                            f'parity_{name}, clock_port:')
    logs = {}
    for label, body in (('off', (source / 'examples/axi4_graph_clocked.yaml').read_text()),
                        ('on', text)):
        case = work / f'clocked_{label}'
        case.mkdir()
        (case / 'input.yaml').write_text(body)
        result = subprocess.run([cli, 'generate', str(case / 'input.yaml'), '--out-dir',
                                 str(case / 'gen')], capture_output=True, text=True, timeout=300)
        assert result.returncode == 0, result.stderr
        mapping = json.loads((case / 'gen/nocloom_graph.map.json').read_text())
        domains = mapping['definition']['clock_domains']
        contract = {'module': mapping['module'], 'ports': mapping['ports'], 'mode': 'endpoints',
                    'definition': mapping['definition'],
                    'objects': mapping['network']['cdc']['objects'],
                    'domains': [{'name': d['name']} for d in domains]}
        (case / 'network.v').write_text(generated_rtl(case / 'gen/nocloom_graph.v'))
        (case / 'bindings.json').write_text(json.dumps({
            'module': mapping['module'], 'data_bits': 32, 'address_bits': 32, 'id_bits': 4,
            'len_bits': 8, 'ports': [{'name': p['name'], 'width': p['width'],
                                      'input': p['direction'] == 'input'}
                                     for p in mapping['ports']]}))
        write_bench(case, contract, decerr=3)
        config = {'clock_domains': [dict(name=d['name'], clock_port='clk_' + d['name'],
                                         **({'parity_error_port': 1} if label == 'on' else {}))
                                    for d in domains]}
        (case / 'tb.sv').write_text(watch_ports((case / 'tb.sv').read_text(), config, mapping))
        rc = simulate(case, work / 'compiled')
        log = (case / 'simulation.log').read_text()
        assert rc == 0 and 'AXI4_TARGET_PASS graph_async phases=10' in log, log[-3000:]
        logs[label] = traffic_observations(log)
    assert logs['off'] == logs['on'] and any('OUTPUT_DIGEST' in x for x in logs['on']), \
        'Parity changed the clocked traffic'
    rows.append(dict(case='clocked_example', status='PASS', lines=len(logs['on'])))
    return rows


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--cli', required=True)
    parser.add_argument('--fixture')
    parser.add_argument('--work', required=True)
    parser.add_argument('--faults', choices=('single', 'clocked', 'miss', 'wide'))
    parser.add_argument('--bypass', type=int, default=0)
    parser.add_argument('--subset', type=int, default=0)
    parser.add_argument('--traffic', action='store_true')
    args = parser.parse_args()
    base = Path(args.work).resolve()
    base.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='run-', dir=base))
    (base / 'latest.txt').write_text(str(work) + '\n')
    rows = []
    if args.faults == 'miss':
        rows += [faults(args.cli, args.fixture, 'miss', work, 0, 0, payload)
                 for payload in (False, True)]
    elif args.faults:
        rows.append(faults(args.cli, args.fixture, args.faults, work, args.bypass, args.subset))
    if args.traffic:
        rows += traffic(args.cli, work)
    (work / 'results.json').write_text(json.dumps(rows, indent=1) + '\n')
    print(json.dumps(rows))


if __name__ == '__main__':
    main()
