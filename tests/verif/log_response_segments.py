"""Check which target response failures reach the error log's APB registers."""

import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile

from error_logger import keep_definition, offsets
from cross_hardware_sim import simulate
from sim_engine import generated_rtl


def monitors(rtl, signals):
    """Check the generated probe and outlet on the AXI4 transaction trace."""
    wire = r"nl_internal_v\d+"
    assignments = dict(re.findall(rf"^assign ({wire}) = (.*);$", rtl, re.M))
    next_value = dict(re.findall(rf"^    ({wire}) <= ({wire});$", rtl, re.M))
    widths = {name: width for width, name in
              re.findall(rf"^reg (\[\d+:0\] )?({wire});$", rtl, re.M)}

    def signal(name):
        return f"nl_internal_v{signals[name]}"

    def binary(lhs, op):
        match = re.fullmatch(rf"\(({wire}) {re.escape(op)} ({wire})\)", assignments[lhs])
        assert match, (lhs, assignments[lhs])
        return match.groups()

    checks = []
    for probe in range(2):
        prefix = f"observe/errors/probe{probe}."
        pending = signal(prefix + "pending")
        accepted = signal(f"observe/errors/event{probe}.accepted")
        fields = [name for name in signals if name.startswith(prefix) and
                  name[len(prefix):] not in ("pending", "tracking", "overflow")]
        assert len(fields) == 9, fields
        for name in fields:
            payload = signal(name)
            match = re.fullmatch(rf"\({wire} \? ({wire}) : {payload}\)",
                                 assignments[next_value[payload]])
            assert match, name
            incoming = match[1]
            label = name[len(prefix):]
            shadow = f"accepted_{probe}_{label}"
            checks.append(f"""
  reg {widths[payload]}{shadow};
  always @(posedge clk or negedge rst_n)
    if (!rst_n) {shadow} <= '0;
    else if (dut.{accepted}) {shadow} <= dut.{incoming};
  always @(posedge clk)
    if (rst_n && dut.{pending} && dut.{payload} !== {shadow})
      $fatal(1, "CHECK_FAIL pending probe {probe} {label}");
""")

    # The two-slot outlet's delayed credits also include a partially accepted write head.
    valid = [signal(f"observe/ram/context{slot}.valid") for slot in range(2)]
    allocate, _ = binary(next_value[valid[0]], "|")
    head, _ = binary(allocate, "&")
    outlet = "burst_service/ram/"
    count, read_release, write_release, write_beat, write_head = (
        signal(outlet + field) for field in ("pool.count", "pool.read_release", "pool.write_release",
                                            "w.head_beat_in", "w.head_pending")
    )
    checks.append(f"""
  always @(posedge clk) begin
    if (rst_n) begin
      if (dut.{valid[0]} && dut.{valid[1]}) begin
        saw_full_pool <= 1;
        if (dut.{head}) $fatal(1, "CHECK_FAIL request head while log contexts are full");
      end
      if (int'(dut.{count}) !== int'(dut.{valid[0]}) + int'(dut.{valid[1]})
          + int'(dut.{read_release}) + int'(dut.{write_release})
          + int'(dut.{write_beat} | dut.{write_head}))
        $fatal(1, "CHECK_FAIL log context accounting");
    end
  end
""")
    return "\n".join(checks)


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
    subprocess.run([args.cli, "generate", str(source), "--out-dir", str(generated),
                    "--verify-manifest"],
                   check=True, timeout=60)
    bench = Path(__file__).parent / "sv/nlv_keep_logger_tb.sv"
    macros = offsets(generated / "nocloom_kept.map.json")
    signals = json.loads((generated / "nocloom_kept.verify_manifest.json").read_text())["signals"]
    rtl = generated_rtl(generated / "nocloom_kept.v")
    tb, end = bench.read_text().rsplit("endmodule", 1)
    (work / "tb.sv").write_text("`define TRIMMED_RECORD 0\n`define LOG_RESPONSE_MONITORS\n" +
                                macros + tb + monitors(rtl, signals) + "endmodule" + end)
    (work / "network.v").write_text(rtl)
    assert simulate(work, work / "cache", ("+response_segments",)) == 0, (
        work / "simulation.log").read_text()


if __name__ == "__main__":
    main()
