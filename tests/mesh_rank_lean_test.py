#!/usr/bin/env python3
"""Check that MeshRank.path in formal/lean equals the routes of the C++ mesh helper.

The table tool prints the helper routes of a grid as Lean theorems, one per order and first cell,
that compare them with MeshRank.path by `decide +kernel`. The table takes the routes of all four
order pairs. The 3 by 3, 8 by 16 and 16 by 8 grids must pass.
A 3 by 3 table with one route of the other order must fail on that theorem. Lean is required: a
missing tool or another version fails the test.
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


def run(argv, cwd, log, env=None, timeout=600):
    result = subprocess.run([str(a) for a in argv], cwd=cwd, capture_output=True, text=True,
                            timeout=timeout, env=env)
    Path(log).write_text(result.stdout + result.stderr)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, required=True)
    parser.add_argument('--table', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    args = parser.parse_args()
    assert shutil.which('lean'), 'lean is required for the mesh rank check'
    lean_dir = args.source.resolve() / 'formal/lean'
    pinned = (lean_dir / 'lean-toolchain').read_text().strip().rsplit(':v', 1)[-1]
    base = args.work.resolve()
    base.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='mesh-rank-', dir=base))
    (base / 'latest.txt').write_text(str(work) + '\n')
    version = run(['lean', '--version'], work, work / 'version.log')
    assert version.returncode == 0 and f'version {pinned},' in version.stdout, (
        f'Lean {pinned} is required: {version.stdout}{version.stderr}')
    # MeshRank.lean imports nothing, so it compiles on its own.
    olean = work / 'olean/GenericNoC'
    olean.mkdir(parents=True)
    built = run(['lean', f'--root={lean_dir}', lean_dir / 'GenericNoC/MeshRank.lean',
                 '-o', olean / 'MeshRank.olean'], work, work / 'mesh-rank.log')
    assert built.returncode == 0, built.stdout + built.stderr
    env = dict(os.environ, LEAN_PATH=str(work / 'olean'))
    tables = {}
    for rows, columns in ((3, 3), (8, 16), (16, 8)):
        name = f'{rows}x{columns}'
        printed = subprocess.run([str(args.table), str(rows), str(columns)], capture_output=True,
                                 text=True, timeout=300)
        assert printed.returncode == 0, printed.stderr
        tables[name] = printed.stdout
        (work / f'table_{name}.lean').write_text(printed.stdout)
        # Both orders from every cell, each theorem with a route to every cell.
        theorems = re.findall(r'^theorem (\w+) : routes \.\w+ \d+ = \[(.*)\] := by decide \+kernel$',
                              printed.stdout, re.M)
        assert len(theorems) == 2 * rows * columns, (name, len(theorems))
        assert all(len(t[1].split(', ')) == rows * columns for t in theorems), name
    # Negative: the X-then-Y route from cell 0 to cell 8 (cells 0 1 2 5 8) takes the cells of the
    # Y-then-X route (0 3 6 7 8), as a route of the wrong order would.
    wrong = tables['3x3']
    assert wrong.count(', 0x0906030201,') + wrong.count(', 0x0906030201]') == 1, 'NO_TURN_ROUTE'
    wrong = re.sub(r'0x0906030201(?=[,\]])', '0x0908070401', wrong, count=1)
    (work / 'table_wrong.lean').write_text(wrong)
    line = 1 + next(i for i, text in enumerate(wrong.splitlines())
                    if text.startswith('theorem xThenY_0 :'))
    for name, valid in (('3x3', True), ('8x16', True), ('16x8', True), ('wrong', False)):
        checked = run(['lean', work / f'table_{name}.lean'], work, work / f'lean-{name}.log',
                      env=env, timeout=1200)
        text = checked.stdout + checked.stderr
        assert 'sorry' not in text, (name, text[-2000:])
        if valid:
            assert checked.returncode == 0 and not text.strip(), (name, text[-2000:])
        else:
            # The failure is the decide of that theorem and nothing else.
            assert checked.returncode != 0, 'WRONG_TABLE_ACCEPTED'
            errors = re.findall(r'table_wrong\.lean:(\d+):\d+: error', text)
            assert errors == [str(line)] and 'decide' in text, text[-2000:]
        print(f'{name}: {"passed" if valid else "rejected"}')


if __name__ == '__main__':
    main()
