"""The loads command and validate --traffic: files, exit codes and stable bytes."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--cli', required=True)
    p.add_argument('--examples', required=True)
    p.add_argument('--work', required=True)
    args = p.parse_args()
    root = Path(args.work)
    root.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='run-', dir=root))
    examples = Path(args.examples)

    def cli(*argv, expect=0):
        result = subprocess.run([args.cli, *map(str, argv)], capture_output=True, text=True,
                                timeout=60)
        assert result.returncode == expect, (argv, result.returncode, result.stdout, result.stderr)
        return result.stdout + result.stderr

    def loads(name, out, traffic=None, *extra, expect=0):
        return cli('loads', examples / f'{name}.yaml', '--traffic',
                   traffic or examples / f'{name}.traffic.yaml', '--out-dir', work / out, *extra,
                   expect=expect)

    def files(out):
        return {f.name: f.read_bytes() for f in sorted((work / out).iterdir())}

    # Two runs give the same bytes, and only the two report files.
    text = loads('single', 'first')
    assert text.splitlines() == ['Generated 2 files', 'Network peak load: 0.85',
                                 'Ranked link rsp/mem>rsp_node0: 0.85',
                                 'Position rsp/mem>rsp_node0 sender/0: 0.85'], text
    loads('single', 'second')
    first = files('first')
    assert first == files('second'), 'REPEAT_BYTES'
    assert sorted(first) == ['nocloom_loads_single.link_loads.csv',
                             'nocloom_loads_single.link_loads.json'], sorted(first)
    report = json.loads(first['nocloom_loads_single.link_loads.json'])
    assert report['format'] == 'nocloom.link_loads' and report['format_version'] == 1
    assert '_license' in report and first['nocloom_loads_single.link_loads.csv'].startswith(b'#')
    # The order of the flows in the matrix changes no byte.
    matrix = (examples / 'single.traffic.yaml').read_text()
    head, flows, tail = matrix.partition('flows:\n')
    body, targets, rest = tail.partition('targets:\n')
    one, mark, two = body.partition('  - name: cpu_writes\n')
    assert mark and one.startswith('  - name: cpu_reads\n'), 'MATRIX_SHAPE'
    swapped = work / 'swapped.traffic.yaml'
    swapped.write_text(head + flows + mark + two + one + targets + rest)
    loads('single', 'swapped', swapped)
    assert files('swapped') == first, 'FLOW_ORDER_BYTES'
    # One format, and a contributor limit.
    loads('single', 'json', None, '--format', 'json', '--contributor-limit', '1')
    assert sorted(files('json')) == ['nocloom_loads_single.link_loads.json']
    limited = json.loads(files('json')['nocloom_loads_single.link_loads.json'])
    position = limited['links'][0]['positions'][0]
    assert len(position['contributors']) == 1 and position['contributors_total'] == 2
    loads('single', 'csv', None, '--format', 'csv')
    assert sorted(files('csv')) == ['nocloom_loads_single.link_loads.csv']
    # An overloaded link is reported, not rejected.
    assert 'Position req/req_node0>req_node1 sender/0: 1.2' in loads('shared', 'shared')
    assert 'Position rsp/rsp_node0>rsp_node1 crossing: at least 0.64' in loads(
        'clocks', 'clocks')
    # validate checks the matrix and writes nothing.
    text = cli('validate', examples / 'half.yaml', '--traffic', examples / 'half.traffic.yaml')
    assert 'Traffic matrix is valid\nNetwork peak load: 0.8\n' in text, text
    # A half-rate exit gives the network maximum its lower bound. The async crossing
    # is ranked first by its unknown upper bound and still has its own lower bound.
    clocks = work / 'peak.yaml'
    mixed = (examples / 'clocks.yaml').read_text()
    needle = '{endpoint: cpu, node: y, pipeline: {slice: forward}}'
    assert needle in mixed, mixed
    clocks.write_text(mixed.replace(needle, '{endpoint: cpu, node: y, pipeline: {slice: half}}'))
    traffic = examples / 'clocks.traffic.yaml'
    text = cli('loads', clocks, '--traffic', traffic, '--out-dir', work / 'peak')
    expected_tail = ['Network peak load: at least 0.8',
                     'Ranked link rsp/rsp_node0>rsp_node1: at least 0.64',
                     'Position rsp/rsp_node0>rsp_node1 crossing: at least 0.64']
    assert text.splitlines()[1:] == expected_tail, text
    assert cli('validate', clocks, '--traffic', traffic).splitlines()[2:] == expected_tail
    peak = json.loads(files('peak')['nocloom_loads_clocks.link_loads.json'])['peak']
    assert peak['link'] == 'rsp/rsp_node0>rsp_node1' and peak['position'] == 'crossing'
    for key, low in (('load', '4/5'), ('link_load', '16/25'), ('position_load', '16/25')):
        assert (peak[key]['status'], peak[key]['low'], peak[key]['high']) == ('bounded', low, None)
    # A source and target both declare a 64-byte boundary. The range starts at 0x38 and
    # offers starts 0x38 and 0x40. Only 0x40 is legal and there must be one packet per burst.
    limited_axi = work / 'limited-axi.yaml'
    single = (examples / 'single.yaml').read_text()
    assert single.count('protocol: axi4') == 2
    limited_axi.write_text(single.replace('protocol: axi4,',
                                          'protocol: axi5, axi5: {max_transaction_bytes: 64},'))
    base_flow = dict(name='r', initiator='cpu', direction='read', rate='1 M/s', alignment=8)

    def boundary_case(label, base, size, length, field=None):
        matrix_path = work / f'{label}.yml'
        matrix_path.write_text(json.dumps(dict(traffic_version=1, flows=[
            dict(base_flow, bytes=length, addresses=[dict(base=base, size=size)])])))
        output = work / label
        status = int(field is not None)
        check = cli('validate', limited_axi, '--traffic', matrix_path, expect=status)
        load = cli('loads', limited_axi, '--traffic', matrix_path, '--out-dir', output,
                   expect=status)
        if field:
            assert field in check and field in load and not output.exists(), (check, load)
            return
        flow = json.loads(files(label)['nocloom_loads_single.link_loads.json'])['flows'][0]
        assert flow['transactions']['value'] == flow['packets']['value'] == '1000000', flow
        assert flow['bytes']['value'] == str(length * 1_000_000), flow

    boundary_case('max_bytes', 0, 64, 64)
    boundary_case('filter_crossing_starts', 0x38, 0x28, 32)
    boundary_case('no_legal_start', 0x38, 32, 32, 'NCL_TRAFFIC_ADDRESS [flows[0].addresses[0]]')
    boundary_case('too_many_bytes', 0, 128, 128, 'NCL_TRAFFIC_RANGE [flows[0].bytes]')
    # Diagnostics exit with 1 and name the place in the traffic file.
    bad = work / 'bits.traffic.yaml'
    bad.write_text(matrix.replace('100 M/s', '100 Mb/s'))
    text = loads('single', 'bits', bad, expect=1)
    assert 'bits.traffic.yaml:6:11: NCL_TRAFFIC_UNIT [flows[0].rate]' in text, text
    assert not (work / 'bits').exists(), 'FAILED_RUN_WROTE'
    bad.write_text(matrix.replace('initiator: cpu\n', 'initiator: gpu\n', 1))
    text = cli('validate', examples / 'single.yaml', '--traffic', bad, expect=1)
    assert 'bits.traffic.yaml:4:16: NCL_TRAFFIC_NAME [flows[0].initiator]' in text, text
    # A command without its matrix is a syntax error.
    cli('loads', examples / 'single.yaml', '--out-dir', work / 'none', expect=2)
    cli('loads', examples / 'single.yaml', '--traffic', examples / 'single.traffic.yaml',
        '--out-dir', work / 'format', '--format', 'xml', expect=2)
    # An existing directory is not replaced.
    text = loads('single', 'first', expect=3)
    assert 'NCL_IO_' in text, text
    assert files('first') == first, 'REPLACED'
    print('PASS link_loads_cli')


if __name__ == '__main__':
    main()
