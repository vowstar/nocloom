#!/usr/bin/env python3
"""Check the dependency coverage matrix definitions and their Lean certificates."""
import argparse
import json
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

EXPECTED_CASES = (
    'mesh_mixed_turns_4x4',
    'mesh_xy_4x4',
    'mesh_xy_all',
    'mesh_xy_cdc',
    'mesh_xy_packet',
    'mesh_xy_pipe',
    'mesh_xy_width',
    'mesh_yx_4x4',
    'route_path0',
    'route_path1',
)


def run(command, cwd, timeout):
    return subprocess.run(command, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, timeout=timeout)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, required=True)
    parser.add_argument('--cli', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--case', choices=('import', 'proof'), required=True)
    args = parser.parse_args()
    source = args.source.resolve()
    matrix_dir = source / 'tests/data/dependency_matrix'
    inputs = sorted(matrix_dir.glob('*.yaml'))
    names = tuple(p.stem for p in inputs)
    if names != EXPECTED_CASES:
        sys.exit(f'FAIL unexpected matrix set: got {names}, expected {EXPECTED_CASES}')
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='run-', dir=args.work.resolve()))
    (args.work / 'latest.txt').write_text(str(work) + '\n', encoding='utf-8')
    package = None
    checks = None
    if args.case == 'proof':
        sys.path.insert(0, str(source / 'formal/lean/tools'))
        import run_checks as checks_mod
        checks = checks_mod
        for tool in ('lean', 'lake'):
            if shutil.which(tool) is None:
                sys.exit(f'FAIL {tool} is not on PATH')
        package = checks.copy_sources(work / 'package')
        pinned = (package / 'lean-toolchain').read_text(encoding='utf-8').strip().rsplit(':v', 1)[-1]
        version = run(['lean', '--version'], package, 60)
        if version.returncode or f'version {pinned},' not in version.stdout:
            sys.exit(f'FAIL Lean {pinned} is required: {version.stdout}')
        built = run(['lake', 'build'], package, 1800)
        if built.returncode:
            sys.exit(f'FAIL lake build: {built.stdout[-2000:]}')
    gen_tool = (package / 'tools/gen_instance.py') if package else (source / 'formal/lean/tools/gen_instance.py')
    failures = []
    for path in inputs:
        name = path.stem
        begin = time.monotonic()
        gen = work / name
        made = run([str(args.cli.resolve()), 'generate', str(path), '--out-dir', str(gen)], work, 600)
        artifact = next(gen.glob('*.dependency.json'), None) if made.returncode == 0 else None
        if artifact is None:
            failures.append(f'{name}: generation failed: {made.stdout[-500:]}')
            continue
        data = json.loads(artifact.read_text(encoding='utf-8'))
        status = data.get('result', {}).get('status')
        nonzero = sum(1 for e in data.get('edges', []) if e[3] != 0)
        if status != 'no_cycle' or nonzero != 0 or data.get('model') is None:
            failures.append(f'{name}: bad artifact status={status} nonzero={nonzero} model={data.get("model") is not None}')
            continue
        if name == 'mesh_xy_all':
            kinds = {n['kind'] for n in data['nodes']}
            for needed in ('occupancy.pipe', 'occupancy.adapter', 'occupancy.crossing'):
                if needed not in kinds:
                    failures.append(f'{name}: missing {needed} stage nodes')
        lean = work / (name + '.lean')
        instance = 'M_' + re.sub(r'\W', '_', name)
        cwd = package if package else work
        converted = run([sys.executable, str(gen_tool), str(artifact), instance, str(lean)], cwd, 600)
        if converted.returncode != 0 or not lean.is_file():
            failures.append(f'{name}: conversion failed: {converted.stdout}')
            continue
        first = lean.read_bytes()
        again = run([sys.executable, str(gen_tool), str(artifact), instance, str(lean)], cwd, 600)
        if again.returncode != 0 or lean.read_bytes() != first:
            failures.append(f'{name}: conversion not deterministic')
            continue
        if args.case == 'import':
            print(f'PASS {name}: no_cycle, nodes={len(data["nodes"])}, edges={len(data["edges"])}, '
                  f'{time.monotonic() - begin:.1f} s', flush=True)
            continue
        result = run(['lake', 'env', 'lean', str(lean)], package, 3600)
        (work / (name + '.log')).write_text(result.stdout, encoding='utf-8')
        theorems, absent = checks.expected_theorems(lean)
        listed = checks.listed(result.stdout)
        wanted = {f'Generated.{instance}.{t}' for t in theorems}
        unwanted = {f'Generated.{instance}.{t}' for t in absent}
        native = 'native_decide' in lean.read_text(encoding='utf-8')
        bad = checks.check_axioms(name, result.stdout, checks.NATIVE if native else ())
        good = (result.returncode == 0 and 'sorry' not in result.stdout and not wanted - listed
                and not unwanted & listed and not bad and 'structural_ok' in theorems)
        print(f'{"PASS" if good else "FAIL"} {name}: {"native_decide" if native else "kernel"}, '
              f'{time.monotonic() - begin:.1f} s', flush=True)
        if not good:
            failures.append(f'{name}: Lean check failed: {result.stdout[-1500:]} {bad}')
    if failures:
        print('\n'.join('FAIL ' + f for f in failures))
        sys.exit(1)
    print(f'PASS dependency matrix ({args.case}, {len(inputs)} definitions)')


if __name__ == '__main__':
    main()
