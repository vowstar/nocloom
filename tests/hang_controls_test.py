#!/usr/bin/env python3
"""Tie the two hang controls together. Writes only to a new directory under --work.

tests/run_liveness_formal.py injects one fault into the RTL of its hang cases: response grants end
a segment only at the last word. In the Lean model this is the `holding` release policy, which no
graph can certify (Wormhole.TwoTargets.holding_unprovable). Here the same fault is applied to the
dependency graph of each hang case's shape: the graph must report a cycle and the Lean importer
must refuse it, while the shape without the fault has no cycle and converts. Where the liveness
test expects progress under the fault (a source that one target answers at a time), the graph with
the fault must have no cycle either.
"""
import argparse
import json
import subprocess
import sys
import tempfile
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, required=True)
    parser.add_argument('--fixture', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    args = parser.parse_args()
    source = args.source.resolve()
    sys.path.insert(0, str(source / 'tests'))
    import run_liveness_formal as live
    holding = (source / 'formal/lean/GenericNoC/Instances/TwoTargets.lean').read_text()
    if 'theorem holding_unprovable' not in holding:
        sys.exit('FAIL the Lean side of the control, holding_unprovable, is missing')
    wanted = {}
    for case in live.CASES:
        if case[2] is True and wanted.setdefault(case[1], case[6]) != case[6]:
            sys.exit(f'FAIL the liveness test expects two results of the fault on {case[1]}')
    shapes = sorted(wanted)
    if live.CEX not in wanted.values() or live.PASS not in wanted.values():
        sys.exit('FAIL the liveness test needs a hang case and a case that keeps progress')
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='run-', dir=args.work.resolve()))
    failures = []
    for name in shapes:
        config = work / (name + '.yaml')
        config.write_text(json.dumps(live.SHAPES[name]['config']), encoding='utf-8')
        out = work / name
        made = subprocess.run([str(args.fixture.resolve()), str(config), str(out), 'held'],
                              capture_output=True, text=True)
        if made.returncode:
            failures.append(f'{name}: fixture failed: {made.stderr}')
            continue
        status = {}
        for graph in ('ordinary', 'held'):
            data = json.loads((out / (graph + '.json')).read_text())
            status[graph] = data['result']['status']
            converted = subprocess.run(
                [sys.executable, str(source / 'formal/lean/tools/gen_instance.py'),
                 str(out / (graph + '.json')), 'H', str(out / (graph + '.lean')), '--graph-only'],
                capture_output=True, text=True)
            status[graph + '_import'] = converted.returncode
        hangs = wanted[name] == live.CEX
        good = status == {'ordinary': 'no_cycle', 'ordinary_import': 0,
                          'held': 'cycle' if hangs else 'no_cycle',
                          'held_import': 3 if hangs else 0}
        print(f'{"PASS" if good else "FAIL"} {name}: {status}')
        if not good:
            failures.append(f'{name}: {status}')
    if failures:
        sys.exit('FAIL ' + '; '.join(failures))
    hangs = sum(result == live.CEX for result in wanted.values())
    print(f'PASS the RTL hang fault is a graph cycle on {hangs} shapes and none on '
          f'{len(shapes) - hangs}')


if __name__ == '__main__':
    main()
