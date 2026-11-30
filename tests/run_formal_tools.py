#!/usr/bin/env python3
"""Self-checks of the formal helper tools that no other test runs.

scale: formal/lean/tools/gen_scale.py and gen_scale_aux.py write synthetic
dependency graphs of a chosen size, the inputs for timing the Lean checks at
scale. The check runs each twice at a small size. It needs equal bytes, the
documented node and edge counts, a rank that rises along every edge and a
graph that gen_instance.py converts.

margins: check_formal_margins.py reports the wall time of each formal test and
SBY task against its limit. The check feeds it a saved CTest plan, a JUnit
file and one SBY task directory, then compares the rows.
"""
import argparse
import json
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOOLS = HERE.parent / 'formal/lean/tools'


def run(*command):
    done = subprocess.run([sys.executable, *map(str, command)], text=True, capture_output=True)
    if done.returncode != 0:
        raise SystemExit(f"{command[0]} failed: {done.stdout}{done.stderr}")
    return done.stdout


def scale(work):
    n, fanout = 3, 2
    shapes = {
        'direct': ([TOOLS / 'gen_scale.py', n], True, 2 * n * n, n * n * (n - 1)),
        'rows': ([TOOLS / 'gen_scale.py', n], True, 5 * n * n, None),
        'aux': ([TOOLS / 'gen_scale_aux.py', n, fanout], False, 3 * n * n, 2 * n * n * fanout),
    }
    for name, (command, model, nodes, edges) in shapes.items():
        texts = []
        for turn in ('a', 'b'):
            graph = work / f'{name}_{turn}.graph.json'
            files = [graph, work / f'{name}_{turn}.model.json'] if model else [graph]
            run(*command, *files, *(['--rows'] if name == 'rows' else []))
            texts.append([f.read_bytes() for f in files])
        if texts[0] != texts[1]:
            raise SystemExit(f"{name}: two runs differ")
        graph = json.loads(texts[0][0])
        rank = [node['rank'] for node in graph['nodes']]
        if len(rank) != nodes or (edges is not None and len(graph['edges']) != edges):
            raise SystemExit(f"{name}: {len(rank)} nodes and {len(graph['edges'])} edges")
        falling = [e for e in graph['edges'] if rank[e[0]] >= rank[e[1]]]
        if falling:
            raise SystemExit(f"{name}: the rank does not rise along edge {falling[0]}")
        convert = [TOOLS / 'gen_instance.py', work / f'{name}_a.graph.json', 'Network',
                   work / f'{name}.lean']
        run(*convert, *(['--model', work / f'{name}_a.model.json'] if model else []))
        if 'theorem acyclic' not in (work / f'{name}.lean').read_text():
            raise SystemExit(f"{name}: the converted file has no acyclic theorem")
    # The row form reaches the same waits with fewer edges than the cube of a larger size.
    counts = []
    for rows in (False, True):
        graph = work / f'size8_{int(rows)}.graph.json'
        run(TOOLS / 'gen_scale.py', 8, graph, work / f'size8_{int(rows)}.model.json',
            *(['--rows'] if rows else []))
        counts.append(len(json.loads(graph.read_text())['edges']))
    if not counts[1] < counts[0]:
        raise SystemExit(f"rows: {counts[1]} edges against {counts[0]} direct edges")


def margins(work):
    task = work / 'proofs' / 'run-1' / 'adapter' / 'prove'
    task.mkdir(parents=True)
    (task / 'config.sby').write_text('[options]\nmode prove\ntimeout 100\n')
    (task / 'logfile.txt').write_text(
        'SBY summary: Elapsed clock time [H:MM:SS (secs)]: 0:00:25 (25)\n')
    (task / 'status').write_text('PASS 0 25\n')
    plan = {'tests': [
        {'name': 'proof_case', 'command': ['driver', '--work', str(work / 'proofs')],
         'properties': [{'name': 'LABELS', 'value': ['formal']}, {'name': 'TIMEOUT', 'value': 60}]},
        {'name': 'skipped_case', 'command': ['driver'],
         'properties': [{'name': 'LABELS', 'value': ['formal']}, {'name': 'TIMEOUT', 'value': 30}]},
        {'name': 'other_case', 'command': ['driver'],
         'properties': [{'name': 'LABELS', 'value': ['unit']}, {'name': 'TIMEOUT', 'value': 30}]}]}
    (work / 'plan.json').write_text(json.dumps(plan))
    (work / 'junit.xml').write_text(
        '<testsuite><testcase name="proof_case" time="30.0"/>'
        '<testcase name="skipped_case" time="0.0"><skipped/></testcase>'
        '<testcase name="other_case" time="1.0"/></testsuite>')
    run(HERE / 'check_formal_margins.py', work, '--junit', work / 'junit.xml',
        '--plan', work / 'plan.json', '--json', work / 'rows.json')
    rows = {(r['kind'], r['task']): r for r in json.loads((work / 'rows.json').read_text())}
    want = {
        ('ctest', 'proof_case'): ('PASS', 30.0, 60, 30.0),
        ('ctest', 'skipped_case'): ('NOT_RUN', None, 30, None),
        ('sby', 'run-1/adapter/prove'): ('PASS', 25, 100, 75),
    }
    got = {key: (r['status'], r['seconds'], r['limit'], r['margin_seconds'])
           for key, r in rows.items()}
    if got != want:
        raise SystemExit(f"margins: {got}")
    half = run(HERE / 'check_formal_margins.py', work, '--junit', work / 'junit.xml',
               '--plan', work / 'plan.json', '--over-half').splitlines()
    if [line.split('\t')[2] for line in half[1:]] != ['skipped_case']:
        raise SystemExit(f"margins: rows over half are {half[1:]}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--case', choices=('scale', 'margins'), required=True)
    parser.add_argument('--work', type=Path, required=True)
    args = parser.parse_args()
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    stamp = 0
    while (work / f'run-{stamp}').exists():
        stamp += 1
    run_dir = work / f'run-{stamp}'
    run_dir.mkdir()
    {'scale': scale, 'margins': margins}[args.case](run_dir)
    print(f'formal_tools {args.case}: PASS')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
