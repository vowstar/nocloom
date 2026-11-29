"""Check the target watchdog and the last APB answer it can accept."""

import argparse
import concurrent.futures
from pathlib import Path
import re
import subprocess
import tempfile

from sim_engine import Simulation, selection


BENCH = r"""
`timescale 1ns/1ps
module tb;
localparam integer CYCLES = @CYCLES@;
@DECLARATIONS@
@MODULE@ dut(@PORTS@);
always #5 nl_clk = ~nl_clk;
integer accesses = 0, accepted = 0;
reg stalled, watching = 0, expect_hang = 0, last_tick = 0;

always @(posedge nl_clk) begin
  if (!nl_reset_n) begin
    accesses = 0;
    accepted = 0;
  end else begin
    if (nl_rreq_valid && nl_rreq_ready) accepted = accepted + 1;
    if (nl_apb_psel && nl_apb_penable && nl_apb_pready) begin
      if (nl_apb_pwrite || nl_apb_paddr != 12'h004)
        $fatal(1, "CHECK_FAIL TARGET_REQUEST");
      accesses = accesses + 1;
    end
  end
end

always @(posedge nl_status_timed_out) begin
  if (watching && !last_tick)
    $fatal(1, "CHECK_FAIL EXPIRY_EDGE");
end

always @(posedge nl_rrsp_valid) begin
  if (watching && expect_hang)
    $fatal(1, "CHECK_FAIL EARLY_EXPIRY");
end

task automatic episode(input hang);
begin : pending_read
  @(negedge nl_clk); nl_reset_n = 0; nl_apb_pready = 0;
  watching = 0; expect_hang = hang; last_tick = 0;
  repeat (4) @(negedge nl_clk);
  nl_reset_n = 1;
  repeat (2) @(negedge nl_clk);
  nl_rreq_valid = 1;
  @(posedge nl_clk);
  if (!nl_rreq_ready) $fatal(1, "CHECK_FAIL REQUEST_READY");
  @(negedge nl_clk); nl_rreq_valid = 0;
  while (!(nl_apb_psel && nl_apb_penable)) @(negedge nl_clk);

  if (nl_status_timed_out || (hang && nl_rrsp_valid))
    $fatal(1, "CHECK_FAIL EARLY_EXPIRY");
  watching = 1;
  if (CYCLES > 1) begin
    #(64'd10 * (CYCLES - 1) - 64'd2);
    @(negedge nl_clk);
  end
  if (nl_status_timed_out || (hang && nl_rrsp_valid))
    $fatal(1, "CHECK_FAIL EARLY_EXPIRY");
  last_tick = 1;
  if (!hang)
    nl_apb_pready = 1;
  @(posedge nl_clk);
  if (nl_status_timed_out || (hang && nl_rrsp_valid))
    $fatal(1, "CHECK_FAIL EARLY_EXPIRY");
  #1;
  watching = 0;
  if (nl_status_timed_out !== hang)
    $fatal(1, "CHECK_FAIL EXPIRY_EDGE tick=%0d", CYCLES);
  @(negedge nl_clk);
  last_tick = 0;

  stalled = (accesses == 0);
  if (stalled !== hang || accepted != 1)
    $fatal(1, "CHECK_FAIL ACCESS_COUNT");
  repeat (12) begin
    if (nl_rrsp_valid) begin
      if (nl_rrsp_result !== (hang ? 2'd2 : 2'd0) ||
          nl_rrsp_data !== (hang ? 32'd0 : 32'h416c3492) || !nl_rrsp_last)
        $fatal(1, "CHECK_FAIL RESPONSE");
      disable pending_read;
    end
    @(negedge nl_clk);
  end
  $fatal(1, "CHECK_FAIL RESPONSE_TIMEOUT");
end
endtask

initial begin
  integer only_hang;
  nl_rrsp_ready = 0;
  nl_rreq_address = 'h1004;
  nl_rreq_size = 2;
  nl_rreq_burst = 1;
  nl_rreq_first = 1;
  nl_rreq_last = 1;
  nl_apb_prdata = 32'h416c3492;
  if ($value$plusargs("HANG=%d", only_hang)) begin
    episode(only_hang != 0);
  end else begin
    episode(0);
    episode(1);
  end
  $display("CHECK_PASS TIMEOUT_WINDOW cycles=%0d", CYCLES);
  $finish;
end
initial #(25 * CYCLES + 300) $fatal(1, "CHECK_FAIL TEST_TIMEOUT");
endmodule
"""


def prepare(fixture, root, cycles, split_episodes=False):
    root.mkdir()
    result = subprocess.run([fixture, root, 'apb4', str(cycles), 'error'],
                            capture_output=True, text=True, timeout=30)
    assert result.returncode == 0, result.stderr
    rtl = (root / 'outlet.v').read_text()
    module = re.search(r'^module (\w+)\s*\(', rtl, re.M)[1]
    declarations, connections = [], []
    count_width = None
    for line in (root / 'ports.tsv').read_text().splitlines():
        name, width, is_input = line.split('\t')
        kind = 'reg' if is_input == '1' else 'wire'
        span = f' [{int(width) - 1}:0]' if width != '1' else ''
        declarations.append(f'{kind}{span} {name}' + (' = 0;' if kind == 'reg' else ';'))
        connections.append(f'.{name}({name})')
        if name == 'nl_probe_timeout_count':
            count_width = int(width)
    assert count_width == (cycles - 1).bit_length(), count_width
    bench = BENCH.replace('@CYCLES@', str(cycles)).replace('@MODULE@', module).replace(
        '@DECLARATIONS@', '\n'.join(declarations)).replace('@PORTS@', ','.join(connections))
    tasks = []
    if split_episodes:
        tasks.append((root / 'normal-accept', rtl, bench, 'normal', ('+HANG=0',)))
        tasks.append((root / 'normal-hang', rtl, bench, 'normal', ('+HANG=1',)))
    else:
        tasks.append((root / 'normal', rtl, bench, 'normal', ()))
    if cycles == 17:
        width = (cycles - 1).bit_length()
        mutant, count = re.subn(rf"(^assign nl_internal_v\d+ = ){width}'d{cycles - 1};$",
                                rf"\g<1>{width}'d{cycles - 2};", rtl, flags=re.M)
        assert count == 1, count
        tasks.append((root / 'early', mutant, bench, 'early', ()))
    return tasks


def run_task(task):
    work, source, bench, mode, options = task
    work.mkdir()
    (work / 'rtl.v').write_text(source)
    (work / 'tb.sv').write_text(bench)
    result = Simulation(work, 'rtl.v').run(options)
    log = (work / 'simulation.log').read_text()
    if mode == 'normal':
        assert result.returncode == 0 and 'CHECK_PASS TIMEOUT_WINDOW' in log, log
    else:
        assert result.returncode != 0 and 'CHECK_FAIL EXPIRY_EDGE' in log, log


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--fixture', required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--jobs', type=int, default=1)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error('--jobs must be positive')
    args.work.mkdir(parents=True, exist_ok=True)
    base = Path(tempfile.mkdtemp(prefix='run-', dir=args.work))
    tasks = []
    for timeout in (1048576, 16, 17, 31, 1000):
        tasks.extend(prepare(args.fixture, base / str(timeout), timeout,
                             split_episodes=(args.jobs > 1 and timeout == 1048576
                                             and selection() != 'verilator')))
    if args.jobs == 1:
        for task in tasks:
            run_task(task)
    else:
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
            for future in [pool.submit(run_task, task) for task in tasks]:
                future.result()
