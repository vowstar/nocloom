"""Exercise the late D handshake with one or two target contexts."""

import argparse
import json
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import sim_engine


BENCH = r"""
`timescale 1ns/1ps
module tb;
@PORTS@
nocloom_tilelink_fields dut(.*);
always #5 clk = ~clk;

task automatic request;
  nl_i_s_a_valid = 1;
  @(posedge clk);
  while (!nl_i_s_a_ready) @(posedge clk);
  @(negedge clk);
  nl_i_s_a_valid = 0;
  @(posedge clk);
  while (!nl_t_t_a_valid) @(posedge clk);
  if (nl_t_t_a_opcode !== 3'd4 || nl_t_t_a_size !== 2'd2 ||
      nl_t_t_a_address !== 'h40 || nl_t_t_a_mask !== 4'hf)
    $fatal(1, "CHECK_FAIL TARGET_REQUEST");
  @(negedge clk);
endtask

task automatic answer;
  nl_t_t_d_valid = 1;
  @(posedge clk);
  while (!nl_t_t_d_ready) @(posedge clk);
  @(negedge clk);
  nl_t_t_d_valid = 0;
endtask

task automatic reset;
  reset_n = 0;
  repeat (5) @(negedge clk);
  reset_n = 1;
  repeat (10) @(negedge clk);
  if (nl_t_t_timed_out !== 1'b0)
    $fatal(1, "CHECK_FAIL RESET_STATUS");
endtask

task automatic response;
  @(posedge clk);
  while (!nl_i_s_d_valid) @(posedge clk);
  if (nl_i_s_d_opcode !== 3'd1 || nl_i_s_d_size !== 2'd2 ||
      nl_i_s_d_source !== 4'd3 || nl_i_s_d_denied || nl_i_s_d_corrupt ||
      nl_i_s_d_data !== 32'h902a5e71)
    $fatal(1, "CHECK_FAIL SOURCE_RESPONSE");
  @(negedge clk);
endtask

initial begin
  nl_i_s_a_opcode = 4;
  nl_i_s_a_size = 2;
  nl_i_s_a_source = 3;
  nl_i_s_a_address = 'h40;
  nl_i_s_a_mask = 'hf;
  nl_i_s_d_ready = 1;
  nl_t_t_a_ready = 1;
  nl_t_t_d_opcode = 1;
  nl_t_t_d_size = 2;
  nl_t_t_d_data = 'h902a5e71;

  reset();
  request();
  answer();
  response();
  if (nl_t_t_timed_out !== 1'b0)
    $fatal(1, "CHECK_FAIL ON_TIME_STATUS");

  reset();
  request();
  repeat (32) @(negedge clk);
  if (nl_t_t_timed_out !== 1'b1 || nl_i_s_d_valid !== 1'b0)
    $fatal(1, "CHECK_FAIL EXPIRED_STATUS");
  answer();
  if (@POOLED@) begin
    response();
    request();
    answer();
    response();
  end
  repeat (32) begin
    @(posedge clk);
    if (nl_i_s_d_valid !== 1'b0)
      $fatal(1, "CHECK_FAIL UNEXPECTED_RESPONSE");
    if (nl_t_t_timed_out !== 1'b1)
      $fatal(1, "CHECK_FAIL STICKY_STATUS");
  end
  @(negedge clk);
  reset();
  request();
  answer();
  response();
  $display("CHECK_PASS TL_UL_TIMEOUT");
  $finish;
end

initial #3000 $fatal(1, "CHECK_FAIL BENCH_TIMEOUT");
endmodule
"""


def check(cli, work, cfg, capacity):
    definition = work / "definition.yaml"
    definition.write_text(json.dumps(cfg))
    generated = work / "generated"
    subprocess.run([cli, "generate", definition, "--out-dir", generated], check=True, timeout=20)
    mapping = json.loads((generated / "nocloom_tilelink_fields.map.json").read_text())
    ports = []
    for port in mapping["ports"]:
        width, name = port["width"], port["name"]
        direction = "reg" if port["direction"] == "input" else "wire"
        initial = " = 0" if direction == "reg" else ""
        ports.append(f"{direction} [{width - 1}:0] {name}{initial};")
    bench = BENCH.replace("@PORTS@", "\n".join(ports)).replace("@POOLED@", str(int(capacity > 1)))
    (work / "tb.sv").write_text(bench)
    (work / "network.v").write_text(sim_engine.generated_rtl(generated / "nocloom_tilelink_fields.v"))
    result = sim_engine.Simulation(work, "network.v", compile_timeout=30, run_timeout=10).run()
    print(result.stdout, end="")
    assert result.returncode == 0, work


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--case", type=Path, required=True)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    configuration = runpy.run_path(str(args.case))["configuration"]
    for contexts in (1, 2):
        work = Path(tempfile.mkdtemp(prefix=f"contexts-{contexts}-", dir=args.work))
        check(args.cli, work, configuration(contexts), contexts)
