"""Check which target response failures reach the error log's APB registers."""

import argparse
from pathlib import Path
import subprocess
import tempfile

from error_logger import keep_definition, offsets
from cross_hardware_sim import simulate
from sim_engine import generated_rtl


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="run-", dir=args.work))
    source = work / "network.yaml"
    # The register window installs its own APB target.
    definition = keep_definition().replace("max_outstanding: 2, user_width:",
                                           "max_outstanding: 4, user_width:")
    definition = "\n".join(line for line in definition.splitlines()
                           if not line.startswith("  - {name: csr,"))
    source.write_text(definition + """
error_logging:
  registers: {name: csr, base: '0x100000', size: '0x100000', clock_domain: main}
  logs:
    - name: errors
      watch: [ram, aux]
      whole_record: true
      loggers: [{}]
""")
    generated = work / "generated"
    subprocess.run([args.cli, "generate", str(source), "--out-dir", str(generated)],
                   check=True, timeout=60)
    bench = Path(__file__).parent / "sv/nlv_keep_logger_tb.sv"
    macros = offsets(generated / "nocloom_kept.map.json")
    (work / "tb.sv").write_text("`define TRIMMED_RECORD 0\n" + macros + bench.read_text())
    (work / "network.v").write_text(generated_rtl(generated / "nocloom_kept.v"))
    assert simulate(work, work / "cache", ("+response_segments",)) == 0, (
        work / "simulation.log").read_text()


if __name__ == "__main__":
    main()
