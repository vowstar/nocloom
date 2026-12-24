#!/usr/bin/env python3
"""Check that local answers of an AXI4 target outlet never starve the target's responses.

A stream of requests outside the outlet's mapping keeps local answers pending while the target
holds a B (or an R beat) valid. The target's response must be taken within a bounded number of
cycles, and every request must be answered with the right result in its ID order.
"""

import argparse
import json
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import sim_engine


# Name, fixture parameters. Engine outlets (up to 16 entries) and compact ones, each with and
# without interleaved responses, and each with a response timeout.
LAYOUTS = (
    ("engine", dict(capacity="16", compact="0", interleave="0")),
    ("engine_ilv", dict(capacity="16", compact="0", interleave="1")),
    ("compact", dict(capacity="8", compact="1", interleave="0")),
    ("compact_ilv", dict(capacity="8", compact="1", interleave="1")),
    ("engine_timeout", dict(capacity="16", compact="0", interleave="0", timeout_cycles="16")),
    ("compact_timeout", dict(capacity="8", compact="1", interleave="0", timeout_cycles="16")),
)
OPS = 720
# Every TARGET_EVERY-th request is mapped; the rest miss the mapping and answer locally. A missed
# write has two beats, so that it takes an entry rather than being refused as it enters.
TARGET_EVERY = 12
# A target B waits at most this many cycles, counted while the network takes responses. An R beat
# also waits for the local answers of older reads, at most one per other entry.
BOUND = 4
# With a timeout the network takes a response on every cycle and the target holds each B for
# longer than the timeout (yet answers faster than mapped writes arrive). The B timer runs only while no local answer waits, so the steady local
# answers keep it from expiring up to the last target B. At the end the target withholds the
# response to one more mapped request, which must then time out and be answered with an error.
TIMEOUT_B_DELAY = 20


def operations(direction, timeout):
    ops = []
    for i in range(OPS + int(timeout)):
        if i == OPS:
            ops.append((0x0100, 4, 1, 1))
            continue
        # With a timeout the last requests all answer locally until the last target B is taken.
        mapped = i % TARGET_EVERY == 1 and not (timeout and i >= OPS - 3 * TARGET_EVERY)
        beats = 2 if direction == "write" and not mapped else 1
        ops.append((0x0100 + 16 * (i % 64) if mapped else 0x8000 + 16 * (i % 64),
                    4 + (i // TARGET_EVERY) % 4 if mapped else i % 4, int(not mapped), beats))
    return ops


def render(component, direction, bound, timeout):
    decls, conns = [], []
    for port in component["ports"]:
        name, width = port["name"], port["width"]
        kind = "reg" if port["input"] else "wire"
        span = f"[{width - 1}:0] " if width > 1 else ""
        decls.append(f"  {kind} {span}{name}{' = 0' if kind == 'reg' else ''};")
        conns.append(f".{name}({name})")
    names = {port["name"] for port in component["ports"]}
    ops = operations(direction, timeout)
    total = len(ops)
    delay = TIMEOUT_B_DELAY if timeout and direction == "write" else 3
    ready = ("1" if timeout else
             "tick % 128 >= 24 && (tick % 256 >= 128 ? tick % 2 == 0 : tick % 3 == 0)")
    timed_out = "nl_status_timed_out" if timeout else "1'b0"
    rom = "\n".join(f"    op_addr[{i}] = 32'h{a:08x}; op_id[{i}] = 3'd{d}; op_miss[{i}] = 1'b{m}; "
                    f"op_beats[{i}] = {b};" for i, (a, d, m, b) in enumerate(ops))
    req = "wreq" if direction == "write" else "rreq"
    rsp = "wrsp" if direction == "write" else "rrsp"
    sets = {"write": int(direction == "write"), "size": 2,
            "burst": 1, "count": 4, "cache": 3, "source": int(direction == "read"), "be": 15}
    fixed = "\n".join(f"      nl_{req}_{field} <= {value};" for field, value in sets.items()
                      if f"nl_{req}_{field}" in names)
    if direction == "write":
        target = f"""
  // The target takes every AW and W and answers each write after a short delay, holding BVALID
  // with its BID until BREADY.
  always @(posedge nl_clk) begin
    if (!nl_reset_n) begin
      nl_axi_awready <= 1; nl_axi_wready <= 1; nl_axi_bvalid <= 0; nl_axi_arready <= 1;
      a_head <= 0; a_tail <= 0; w_done <= 0; delay <= {delay};
    end else begin
      if (nl_axi_awvalid && nl_axi_awready) begin
        a_id[a_tail & 15] <= nl_axi_awid; a_tail <= a_tail + 1;
      end
      if (nl_axi_wvalid && nl_axi_wready && nl_axi_wlast) w_done <= w_done + 1;
      if (nl_axi_bvalid && nl_axi_bready) begin
        nl_axi_bvalid <= 0; a_head <= a_head + 1; delay <= {delay};
      end else if (!hold && !nl_axi_bvalid && a_head < w_done && a_head < a_tail) begin
        if (delay == 0) begin
          nl_axi_bvalid <= 1; nl_axi_bid <= a_id[a_head & 15]; nl_axi_bresp <= 0;
        end else delay <= delay - 1;
      end
    end
  end
  wire t_valid = nl_axi_bvalid, t_take = nl_axi_bvalid && nl_axi_bready;
  wire t_leak = nl_axi_awvalid && nl_axi_awready && nl_axi_awaddr >= 16'h8000;"""
    else:
        target = f"""
  // The target takes every AR and answers each read with one beat after a short delay, holding
  // RVALID with its RID until RREADY.
  always @(posedge nl_clk) begin
    if (!nl_reset_n) begin
      nl_axi_awready <= 1; nl_axi_wready <= 1; nl_axi_arready <= 1; nl_axi_rvalid <= 0;
      a_head <= 0; a_tail <= 0; delay <= {delay};
    end else begin
      if (nl_axi_arvalid && nl_axi_arready) begin
        a_id[a_tail & 15] <= nl_axi_arid; a_tail <= a_tail + 1;
      end
      if (nl_axi_rvalid && nl_axi_rready) begin
        nl_axi_rvalid <= 0; a_head <= a_head + 1; delay <= {delay};
      end else if (!hold && !nl_axi_rvalid && a_head < a_tail) begin
        if (delay == 0) begin
          nl_axi_rvalid <= 1; nl_axi_rid <= a_id[a_head & 15]; nl_axi_rresp <= 0;
          nl_axi_rlast <= 1; nl_axi_rdata <= 32'h5a5a0000 | a_head;
        end else delay <= delay - 1;
      end
    end
  end
  wire t_valid = nl_axi_rvalid, t_take = nl_axi_rvalid && nl_axi_rready;
  wire t_leak = nl_axi_arvalid && nl_axi_arready && nl_axi_araddr >= 16'h8000;"""
    return f"""`timescale 1ns/1ps
module tb;
{chr(10).join(decls)}
  {component['module']} dut({", ".join(conns)});
  always #5 nl_clk = ~nl_clk;

  reg [31:0] op_addr [0:{total - 1}];
  reg [2:0] op_id [0:{total - 1}];
  reg op_miss [0:{total - 1}];
  integer op_beats [0:{total}];
  reg exp_miss [0:7][0:255];
  integer exp_head [0:7], exp_tail [0:7];
  reg [7:0] a_id [0:15];
  integer a_head, a_tail, w_done, delay, sent, beat, answered, cyc, wait_now, wait_max, k;
  integer next_sent, next_beat, tick;
  // After the first {OPS} requests are answered the target withholds its responses.
  wire hold = answered >= {OPS};
  // The request word after this cycle: the next beat, or the first beat of the next request.
  wire taken = nl_{req}_valid && nl_{req}_ready;
  wire done = taken && beat == op_beats[sent] - 1;
  always @* begin
    next_sent = done ? sent + 1 : sent;
    next_beat = done ? 0 : taken ? beat + 1 : beat;
  end
{target}

  // Request words one per cycle while taken. Responses wait for 24 of every 128 cycles, so that
  // local answers queue up, and are then taken on every third or every second cycle, by turns.
  always @(posedge nl_clk) begin
    if (!nl_reset_n) begin
      sent <= 0; beat <= 0; answered <= 0; wait_now <= 0; wait_max <= 0; tick <= 0;
      nl_{req}_valid <= 0; nl_{rsp}_ready <= 1;
{fixed}
      for (k = 0; k < 8; k = k + 1) begin exp_head[k] <= 0; exp_tail[k] <= 0; end
    end else begin
      if (t_leak) begin
        $display("ASSERT_FAIL: {direction} outside the mapping reached the target");
        $finish(1);
      end
      if (done) begin
        exp_miss[nl_{req}_id][exp_tail[nl_{req}_id] & 255] <= op_miss[sent];
        exp_tail[nl_{req}_id] <= exp_tail[nl_{req}_id] + 1;
      end
      sent <= next_sent;
      beat <= next_beat;
      if (next_sent < {OPS} || (next_sent < {total} && hold)) begin
        nl_{req}_valid <= 1;
        nl_{req}_address <= op_addr[next_sent];
        nl_{req}_id <= op_id[next_sent];
        nl_{req}_length <= op_beats[next_sent] - 1;
        nl_{req}_first <= next_beat == 0;
        nl_{req}_last <= next_beat == op_beats[next_sent] - 1;
      end else nl_{req}_valid <= 0;
      tick <= tick + 1;
      nl_{rsp}_ready <= {ready};
      if ({timed_out} && !hold) begin
        $display("ASSERT_FAIL: {direction} timed out at cycle %0d", tick);
        $finish(1);
      end
      if (nl_{rsp}_valid && nl_{rsp}_ready) begin
        if (exp_head[nl_{rsp}_id] >= exp_tail[nl_{rsp}_id]) begin
          $display("ASSERT_FAIL: {direction} answer with no request id=%0d", nl_{rsp}_id);
          $finish(1);
        end
        if ((nl_{rsp}_result != 0) !== exp_miss[nl_{rsp}_id][exp_head[nl_{rsp}_id] & 255]) begin
          $display("ASSERT_FAIL: {direction} result=%0d id=%0d answer=%0d",
                   nl_{rsp}_result, nl_{rsp}_id, exp_head[nl_{rsp}_id]);
          $finish(1);
        end
        exp_head[nl_{rsp}_id] <= exp_head[nl_{rsp}_id] + 1;
        answered <= answered + 1;
      end
      // A target response held while the network takes responses counts toward the bound.
      if (t_valid && !t_take) begin
        if (nl_{rsp}_ready) wait_now <= wait_now + 1;
        if (nl_{rsp}_ready && wait_now + 1 > wait_max) wait_max <= wait_now + 1;
        if (nl_{rsp}_ready && wait_now + 1 > {bound}) begin
          $display("ASSERT_FAIL: {direction} target response starved for %0d cycles at cycle %0d",
                   wait_now + 1, tick);
          $finish(1);
        end
      end else wait_now <= 0;
    end
  end

  initial begin
{rom}
    op_beats[{total}] = 1;
    nl_reset_n = 0;
    cyc = 0;
    repeat (6) @(posedge nl_clk);
    nl_reset_n = 1;
    while (answered < {total} && cyc < 40000) begin
      @(posedge nl_clk);
      cyc = cyc + 1;
    end
    if (answered != {total}) begin
      $display("ASSERT_FAIL: {direction} answered %0d of {total}", answered);
      $finish(1);
    end
    if ({total} > {OPS} && !{timed_out}) begin
      $display("ASSERT_FAIL: {direction} withheld response did not time out");
      $finish(1);
    end
    $display("FAIRNESS_PASS {direction} cycles=%0d wait_max=%0d", cyc, wait_max);
    $finish(0);
  end
endmodule
"""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--fixture", type=Path, required=True)
    ap.add_argument("--work", type=Path, required=True)
    sim_engine.add_arguments(ap)
    args = ap.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="run-", dir=args.work)).resolve()
    (args.work / "latest.txt").write_text(f"{work}\n", encoding="utf-8")
    failed = 0
    for layout, params in LAYOUTS:
        sub = work / layout
        sub.mkdir()
        argv = [str(args.fixture.resolve()), "target_capacity_formal", str(sub)]
        for key, value in dict(params, windowed="1", id_bits="3", data_bits="32",
                               packet_len_bits="4").items():
            argv += ["--param", f"{key}={value}"]
        gen = subprocess.run(argv, capture_output=True, text=True, timeout=120, check=False)
        assert gen.returncode == 0, f"fixture {layout}: {gen.stderr}{gen.stdout}"
        component = json.loads((sub / "ports.json").read_text(encoding="utf-8"))[0]
        for direction in ("write", "read"):
            case = sub / direction
            case.mkdir()
            (case / "network.v").write_bytes((sub / "network.v").read_bytes())
            bound = BOUND + (int(params["capacity"]) if direction == "read" else 0)
            timeout = "timeout_cycles" in params
            (case / "tb.sv").write_text(render(component, direction, bound, timeout),
                                        encoding="utf-8")
            start = time.monotonic()
            res = sim_engine.Simulation(case, "network.v", engine=args.sim,
                                        config=args.sim_config,
                                        success=("FAIRNESS_PASS",)).run()
            print(f"[{layout}/{direction}] rc={res.returncode} "
                  f"elapsed={time.monotonic() - start:.2f}s\n{res.stdout.strip()}", flush=True)
            if res.returncode != 0:
                failed += 1
                if res.stderr:
                    print(res.stderr[-2000:], file=sys.stderr, flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
