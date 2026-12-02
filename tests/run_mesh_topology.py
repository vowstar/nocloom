"""Mesh helper structure, reproducible examples and AXI4 transactions.

--order REQUEST,RESPONSE selects the route orders of the example (xy or yx each). --cdc moves the
endpoints and nodes of column 2 to a second clock domain before the transactions run.
"""
import argparse
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def run(argv, log, timeout=180):
    result = subprocess.run([str(a) for a in argv], capture_output=True,
                            text=True, timeout=timeout)
    log.write_text(result.stdout + result.stderr)
    assert result.returncode == 0, (argv, result.stdout[-4000:], result.stderr[-4000:])


def order_suffix(order):
    """The name suffix of an order pair REQUEST,RESPONSE: none for xy,xy, then the request order
    and a response order other than xy."""
    match = re.fullmatch(r'(xy|yx),(xy|yx)', order)
    assert match, ('ORDER', order)
    request, response = match.groups()
    if order == 'xy,xy':
        return ''
    return '_' + request + ('' if response == 'xy' else '_' + response)


def example_name(order):
    """The definition name the example gives an order pair."""
    return 'mesh_axi' + order_suffix(order)


def second_domain(text):
    """The example YAML with column 2 in domain side: its endpoints, its nodes and the domain."""
    domain = '  - {name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}\n'
    assert text.count(domain) == 1, 'MAIN_DOMAIN'
    text = text.replace(domain, domain + domain.replace('main', 'side'))
    text, endpoints = re.subn(r'^(  - \{name: [it][0-2]2, clock_domain: )main,', r'\1side,', text,
                              flags=re.M)
    text, nodes = re.subn(r'^(      - \{name: mesh_r[0-2]_c2, clock_domain: )main\}', r'\1side}',
                          text, flags=re.M)
    assert endpoints == 5 and nodes >= 4, ('SIDE_DOMAIN', endpoints, nodes)
    name = re.search(r'^name: (\w+)$', text, re.M).group(1)
    return text.replace(f'name: {name}\n', f'name: {name}_cdc\n', 1)


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--unit')
    p.add_argument('--tag', help='Catch2 test spec for --unit, such as a hidden tag')
    p.add_argument('--example')
    p.add_argument('--cli')
    p.add_argument('--case')
    p.add_argument('--transactions', action='store_true')
    p.add_argument('--order', default='xy,xy', choices=['xy,xy', 'xy,yx', 'yx,xy', 'yx,yx'])
    p.add_argument('--cdc', action='store_true')
    p.add_argument('--work', required=True)
    args = p.parse_args()
    base = Path(args.work).resolve()
    base.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='mesh-', dir=base))
    (base / 'latest.txt').write_text(str(work) + '\n')
    if args.unit:
        run([args.unit, *([args.tag] if args.tag else [])], work / 'unit.log', timeout=540)
        return
    order = ['--order', args.order] if args.order != 'xy,xy' else []
    if args.transactions:
        generated = work / 'helper'
        run([args.example, *order, generated], work / 'example.log')
        if args.cdc:
            yaml = work / 'cdc.yaml'
            yaml.write_text(second_domain(
                (generated / (example_name(args.order) + '.yaml')).read_text()))
            generated = work / 'cdc'
            run([args.cli, 'generate', yaml, '--out-dir', generated], work / 'cdc.log')
        driver = Path(__file__).parent / 'verif/nlverif/run.py'
        case = Path(args.case)
        run([sys.executable, driver, '--case', case, '--work', work / 'transactions',
             '--param', f'generated={generated}', '--param', f'order={args.order}',
             '--param', f'cdc={int(args.cdc)}', '--negative'],
            work / 'transactions.log', timeout=1100)
        return
    # The shipped examples: the default orders and Y-then-X requests with X-then-Y responses.
    for order in ('xy,xy', 'yx,xy'):
        name = example_name(order)
        flag = ['--order', order] if order != 'xy,xy' else []
        generated = work / f'helper_{name}'
        run([args.example, *flag, generated], work / f'example_{name}.log')
        repeated = work / f'repeated_{name}'
        run([args.example, *flag, repeated], work / f'repeated_{name}.log')
        expected = {f.name: f.read_bytes() for f in generated.iterdir()}
        assert expected == {f.name: f.read_bytes() for f in repeated.iterdir()}, 'REPEATED_BYTES'
        shipped = ROOT / f'examples/{name}.yaml'
        assert shipped.read_bytes() == (generated / f'{name}.yaml').read_bytes(), 'YAML_BYTES'
        for label, yaml in [('generated', generated / f'{name}.yaml'), ('shipped', shipped)]:
            directory = work / f'{label}_{name}'
            run([args.cli, 'generate', yaml, '--out-dir', directory], work / f'{label}_{name}.log')
            actual = {f.name: f.read_bytes() for f in directory.iterdir()}
            assert actual == {k: v for k, v in expected.items() if k != f'{name}.yaml'}, 'CLI_BYTES'
        mapping = json.loads((generated / f'nocloom_{name}.map.json').read_text())
        transactions = mapping['definition']['endpoint_transactions']
        assert transactions['initiators'] == {
            f'i{r}{c}': dict(id_width=2, len_width=8) for r in (0, 2) for c in (0, 2)}
        assert transactions['targets'] == {
            f't{r}{c}': dict(id_width=4, len_width=8) for r in range(3) for c in range(3)}
    # A request route from i00 to t22 turns at the column end for xy, at the row end for yx.
    routes = {name: re.search(r'^    - initiator: i00\n      target: t22\n      request: \[(.*)\]$',
                              (work / f'helper_{name}' / f'{name}.yaml').read_text(), re.M).group(1)
              for name in ('mesh_axi', 'mesh_axi_yx')}
    assert routes == {
        'mesh_axi': 'mesh_r0_c0, mesh_r0_c1, mesh_r0_c2, mesh_r1_c2, mesh_r2_c2',
        'mesh_axi_yx': 'mesh_r0_c0, mesh_r1_c0, mesh_r2_c0, mesh_r2_c1, mesh_r2_c2'}, routes



if __name__ == '__main__':
    main()
