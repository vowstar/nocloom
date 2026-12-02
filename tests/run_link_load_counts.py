"""Generate an example with its link load report and count its link transfers in simulation.

--gaps reports the matrix with read responses that can have gaps, and runs a target that pauses
read data and fails one beat. --repeat issues each start address that many times, with the IDs in
turn: a multiple of the IDs of an initiator splits each start over its route classes as the report
does.
"""
import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile


def run(argv, log, timeout=900):
    result = subprocess.run([str(a) for a in argv], capture_output=True, text=True,
                            timeout=timeout)
    log.write_text(result.stdout + result.stderr)
    assert result.returncode == 0, (argv, result.stdout[-4000:], result.stderr[-4000:])


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--cli', required=True)
    p.add_argument('--definition', required=True)
    p.add_argument('--traffic', required=True)
    p.add_argument('--case', required=True)
    p.add_argument('--work', required=True)
    p.add_argument('--gaps', action='store_true')
    p.add_argument('--positions', type=int, required=True)
    p.add_argument('--repeat', type=int, default=1)
    args = p.parse_args()
    root = Path(args.work)
    root.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='run-', dir=root))
    generated, loads = work / 'generated', work / 'loads'
    run([args.cli, 'generate', args.definition, '--out-dir', generated, '--path-report'],
        work / 'generate.log')
    traffic = Path(args.traffic).read_text()
    if args.gaps:
        assert 'responses: contiguous' in traffic or 'responses: gaps' in traffic, 'RESPONSES'
        traffic = traffic.replace('responses: contiguous', 'responses: gaps')
    else:
        traffic = traffic.replace('responses: gaps', 'responses: contiguous')
    matrix = work / 'matrix.traffic.yaml'
    matrix.write_text(traffic)
    run([args.cli, 'loads', args.definition, '--traffic', matrix, '--out-dir', loads,
         '--format', 'json', '--contributor-limit', '0'], work / 'loads.log')
    report = next(loads.glob('*.link_loads.json'))
    summary = work / 'summary.json'
    driver = Path(__file__).parent / 'verif/nlverif/run.py'
    run([sys.executable, driver, '--case', args.case, '--work', work / 'simulation', '--cli',
         args.cli, '--param', f'generated={generated}', '--param',
         f'definition={args.definition}', '--param', f'traffic={matrix}', '--param',
         f'report={report}', '--param', f'summary={summary}', '--param',
         f'gaps={int(args.gaps)}', '--param', f'repeat={args.repeat}'], work / 'simulation.log')
    result = json.loads(summary.read_text())
    assert not result['failures'], result
    assert result['positions'] == args.positions, result
    assert (result['bounded'] > 0) == args.gaps, result
    print(f"PASS {result['positions']} positions, {result['bounded']} bounded, "
          f"{result['transactions']} transactions")


if __name__ == '__main__':
    main()
