#!/usr/bin/env python3
"""Compare 32-byte paths, 128-byte paths and 4x independent 32-byte ports.

1. Single-pair streaming benchmark (wide_words_rate): one 1024-bit AXI4 initiator
   streaming INCR reads and writes to one 1024-bit AXI4 target over a 32-byte path
   and over a 128-byte path. Checks exact agreement with `nocloom loads` for
   512-byte full-beat bursts (4x bytes/cycle on 128B vs 32B) and measures 64-byte
   narrow bursts (2x bytes/cycle on 128B vs 32B; rejected by `nocloom loads` as
   sub-beat narrow traffic).
2. 2.048 TB/s offered load across 16 source groups in a 1 GHz comparison via `nocloom loads` and
   `nocloom generate`: 32-byte 4x4 mesh, 128-byte 4x4 mesh, and 4x independent
   32-byte meshes (64 x 256-bit ports).
3. Reduced 4-source, 4-memory 2x2 mesh RTL simulation in Icarus Verilog comparing
   aggregate sustained bytes/cycle across 32-byte, 128-byte, and 4x independent
   32-byte ports.
"""

import argparse
import json
import math
import re
import subprocess
import sys
import tempfile
from fractions import Fraction
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from cross_hardware_sim import simulate  # noqa: E402
from sim_engine import generated_rtl  # noqa: E402


def _pair_config(word_bytes):
    return {
        "schema_version": 10,
        "name": f"wide_rate_{word_bytes}",
        "address_width": 32,
        "clock_gating": False,
        "read_write": "separate",
        "reset_ports": [{"name": "reset_n"}],
        "clock_domains": [
            {"name": "main", "clock_port": "clk_main", "reset_port": "reset_n"}
        ],
        "initiators": [
            {"name": "s0", "clock_domain": "main", "protocol": "axi4", "data_width": 1024,
             "id_width": 4, "len_width": 8, "max_outstanding": 16}
        ],
        "targets": [
            {"name": "t0", "clock_domain": "main", "protocol": "axi4", "data_width": 1024,
             "len_width": 8, "max_outstanding": 16, "attributes": "amba",
             "mappings": [{"base": "0x0", "size": "0x100000"}]}
        ],
        "connectivity": "all",
        "topology": {
            "request": {
                "nodes": [
                    {"name": "q0", "clock_domain": "main", "transport_word_bytes": word_bytes},
                    {"name": "q1", "clock_domain": "main", "transport_word_bytes": word_bytes},
                ],
                "links": [{"from": "q0", "to": "q1", "pipeline": {"slice": "forward"}}],
                "entries": [{"endpoint": "s0", "node": "q0"}],
                "exits": [{"endpoint": "t0", "node": "q1"}],
            },
            "response": "mirror",
        },
        "output": {"backend": "verilog", "language": "verilog_2001"},
    }


def _pair_traffic(burst_bytes, rate_gbs):
    return {
        "traffic_version": 1,
        "flows": [
            {"name": "s0_w", "initiator": "s0", "direction": "write",
             "rate": f"{rate_gbs} GB/s", "bytes": burst_bytes, "alignment": burst_bytes,
             "addresses": [{"base": "0x0", "size": "0x40000"}]},
            {"name": "s0_r", "initiator": "s0", "direction": "read",
             "rate": f"{rate_gbs} GB/s", "bytes": burst_bytes, "alignment": burst_bytes,
             "addresses": [{"base": "0x40000", "size": "0x40000"}]},
        ],
        "targets": [{"name": "t0", "occupancy_ns": 20, "responses": "contiguous"}],
        "clocks": [{"clock_domain": "main", "period_ps": 1000}],
    }


def _mesh_xy_route(r0, c0, r1, c1, prefix):
    path = [f"{prefix}_{r0}_{c0}"]
    c = c0
    while c != c1:
        c += 1 if c1 > c else -1
        path.append(f"{prefix}_{r0}_{c}")
    r = r0
    while r != r1:
        r += 1 if r1 > r else -1
        path.append(f"{prefix}_{r}_{c}")
    return path


def _mesh_config(name, grid, word_bytes, endpoint_bits, planes=1, outstanding=8):
    """Build `planes` parallel grid x grid meshes with XY routing (diagonal pairing)."""
    initiators, targets, nodes, links, entries, exits, routes = [], [], [], [], [], [], []
    conn = {}
    used_links = set()
    for p in range(planes):
        pfx = f"p{p}"
        for r in range(grid):
            for c in range(grid):
                nodes.append({"name": f"{pfx}_{r}_{c}", "clock_domain": "main",
                              "transport_word_bytes": word_bytes})
                sname = f"s{p}_{r}_{c}"
                tname = f"m{p}_{r}_{c}"
                initiators.append({
                    "name": sname, "clock_domain": "main", "protocol": "axi4",
                    "data_width": endpoint_bits, "id_width": 2, "len_width": 8,
                    "max_outstanding": outstanding,
                })
                base = ((p * grid * grid) + (r * grid + c)) * 0x10000
                targets.append({
                    "name": tname, "clock_domain": "main", "protocol": "axi4",
                    "data_width": endpoint_bits, "len_width": 8,
                    "max_outstanding": outstanding, "attributes": "amba",
                    "mappings": [{"base": hex(base), "size": "0x10000"}],
                })
                entries.append({"endpoint": sname, "node": f"{pfx}_{r}_{c}"})
                exits.append({"endpoint": tname, "node": f"{pfx}_{r}_{c}"})
        for r in range(grid):
            for c in range(grid):
                tr, tc = grid - 1 - r, grid - 1 - c
                sname = f"s{p}_{r}_{c}"
                tname = f"m{p}_{tr}_{tc}"
                conn[sname] = [tname]
                req = _mesh_xy_route(r, c, tr, tc, pfx)
                rsp = list(reversed(req))
                for a, b in zip(req, req[1:]):
                    used_links.add((a, b))
                routes.append({"initiator": sname, "target": tname,
                               "request": req, "response": rsp})
    for a, b in sorted(used_links):
        links.append({"from": a, "to": b, "pipeline": {"slice": "forward"}})
    return {
        "schema_version": 10,
        "name": name,
        "address_width": 32,
        "clock_gating": False,
        "read_write": "separate",
        "reset_ports": [{"name": "reset_n"}],
        "clock_domains": [
            {"name": "main", "clock_port": "clk_main", "reset_port": "reset_n"}
        ],
        "initiators": initiators,
        "targets": targets,
        "connectivity": conn,
        "topology": {
            "request": {"nodes": nodes, "links": links, "entries": entries, "exits": exits},
            "response": "mirror",
            "routes": routes,
        },
        "output": {"backend": "verilog", "language": "verilog_2001"},
    }


def _mesh_traffic(grid, planes, per_group_dir_gbs, burst_bytes):
    flows = []
    targets = []
    rate_each = Fraction(per_group_dir_gbs, planes)
    rate_str = f"{float(rate_each):.6g} GB/s"
    for p in range(planes):
        for r in range(grid):
            for c in range(grid):
                tr, tc = grid - 1 - r, grid - 1 - c
                sname = f"s{p}_{r}_{c}"
                tname = f"m{p}_{tr}_{tc}"
                base = ((p * grid * grid) + (tr * grid + tc)) * 0x10000
                flows.append({
                    "name": f"{sname}_w", "initiator": sname, "direction": "write",
                    "rate": rate_str, "bytes": burst_bytes, "alignment": burst_bytes,
                    "addresses": [{"base": hex(base), "size": "0x8000"}],
                })
                flows.append({
                    "name": f"{sname}_r", "initiator": sname, "direction": "read",
                    "rate": rate_str, "bytes": burst_bytes, "alignment": burst_bytes,
                    "addresses": [{"base": hex(base + 0x8000), "size": "0x8000"}],
                })
                targets.append({"name": tname, "occupancy_ns": 50, "responses": "contiguous"})
    return {
        "traffic_version": 1,
        "flows": flows,
        "targets": targets,
        "clocks": [{"clock_domain": "main", "period_ps": 1000}],
    }


def _run_cli_gen(cli, cfg, out_dir):
    out_dir.mkdir(parents=True, exist_ok=True)
    y = out_dir / "input.yaml"
    y.write_text(json.dumps(cfg, indent=1) + "\n", encoding="utf-8")
    gen_dir = out_dir / "gen"
    res = subprocess.run([str(cli), "generate", str(y), "--out-dir", str(gen_dir)],
                         capture_output=True, text=True, timeout=300)
    assert res.returncode == 0, res.stderr
    mapping = json.loads(next(gen_dir.glob("*.map.json")).read_text(encoding="utf-8"))
    vpath = next(gen_dir.glob(f"{mapping['module']}.v"))
    return y, mapping, vpath


def _run_cli_loads(cli, yaml_path, traffic_cfg, out_dir, expect_rc=0):
    out_dir.mkdir(parents=True, exist_ok=True)
    tpath = out_dir / "traffic.yaml"
    tpath.write_text(json.dumps(traffic_cfg, indent=1) + "\n", encoding="utf-8")
    ldir = out_dir / "loads"
    res = subprocess.run(
        [str(cli), "loads", str(yaml_path), "--traffic", str(tpath), "--out-dir", str(ldir)],
        capture_output=True, text=True, timeout=300,
    )
    assert res.returncode == expect_rc, f"rc={res.returncode} want={expect_rc}\n{res.stderr}"
    if expect_rc != 0:
        return res.stderr
    return json.loads(next(ldir.glob("*.link_loads.json")).read_text(encoding="utf-8"))


def _streaming_tb(mapping, pairs, burst_bytes, burst_size, bursts):
    """Build a zero-stall streaming SV bench measuring sustained W and R bytes/cycle."""
    ports = mapping["ports"]
    beats = burst_bytes // (1 << burst_size)
    assert beats >= 1 and beats * (1 << burst_size) == burst_bytes
    lines = ["`timescale 1ns/1ps", "module tb;", "reg clk_main = 0, reset_n = 0;",
             "always #0.5 clk_main = ~clk_main;"]
    for p in ports:
        if p["name"] in ("clk_main", "reset_n"):
            continue
        w = "" if p["width"] == 1 else f"[{p['width'] - 1}:0] "
        if p["direction"] == "input":
            lines.append(f"reg {w}{p['name']} = 0;")
        else:
            lines.append(f"wire {w}{p['name']};")
    lines.append(
        f"{mapping['module']} dut(" + ", ".join(f".{p['name']}({p['name']})" for p in ports) + ");"
    )
    lines.append("reg start = 0; integer cyc = 0, data_err = 0;")
    lines.append("always @(posedge clk_main) if (reset_n) cyc <= cyc + 1;")

    s_done_terms = []
    w_first_terms, w_last_terms = [], []
    r_first_terms, r_last_terms = [], []

    for idx, (sname, tname, base, width) in enumerate(pairs):
        pre_s = f"nl_i_{sname}_"
        pre_t = f"nl_t_{tname}_"
        strb_w = width // 8
        words32 = width // 32
        s_done_terms.append(f"({sname}_bdone == {bursts} && {sname}_rdone == {bursts})")
        w_first_terms.append(f"{sname}_wf")
        w_last_terms.append(f"{sname}_wl")
        r_first_terms.append(f"{sname}_rf")
        r_last_terms.append(f"{sname}_rl")
        # Initiator: streams `bursts` back-to-back writes and reads concurrently.
        beat_bytes = 1 << burst_size
        narrow_64_on_128 = (beat_bytes == 64 and strb_w == 128)
        wstrb_init = "128'h0000000000000000ffffffffffffffff" if narrow_64_on_128 else f"{{{strb_w}{{1'b1}}}}"
        wstrb_next = (
            f"((({sname}_w_i + 1) & 1) ? 128'hffffffffffffffff0000000000000000 : "
            f"128'h0000000000000000ffffffffffffffff)"
            if narrow_64_on_128
            else f"{{{strb_w}{{1'b1}}}}"
        )
        rdata_word = (
            f"(({sname}_rbeats & 1) ? {pre_s}rdata[543:512] : {pre_s}rdata[31:0])"
            if narrow_64_on_128
            else f"{pre_s}rdata[31:0]"
        )
        lines.append(f"""
integer {sname}_aw_i = 0, {sname}_w_i = 0, {sname}_w_b = 0, {sname}_ar_i = 0;
integer {sname}_bdone = 0, {sname}_rdone = 0, {sname}_rbeats = 0;
integer {sname}_wf = -1, {sname}_wl = -1, {sname}_rf = -1, {sname}_rl = -1;
wire [15:0] {sname}_wnext_beat = (({sname}_w_i[7:0] << 8) + {sname}_w_b[7:0] + 16'd1);
wire [15:0] {sname}_wnext_burst = (({sname}_w_i[7:0] + 8'd1) << 8);
always @(posedge clk_main) begin
  if (!reset_n) begin
    {pre_s}awvalid <= 0; {pre_s}wvalid <= 0; {pre_s}bready <= 1;
    {pre_s}arvalid <= 0; {pre_s}rready <= 1;
    {sname}_aw_i <= 0; {sname}_w_i <= 0; {sname}_w_b <= 0; {sname}_ar_i <= 0;
    {sname}_bdone <= 0; {sname}_rdone <= 0; {sname}_rbeats <= 0;
    {sname}_wf <= -1; {sname}_wl <= -1; {sname}_rf <= -1; {sname}_rl <= -1;
  end else if (start) begin
    {pre_s}bready <= 1; {pre_s}rready <= 1;
    // AW channel
    if ({pre_s}awvalid && {pre_s}awready) begin
      if ({sname}_aw_i + 1 < {bursts}) begin
        {sname}_aw_i <= {sname}_aw_i + 1;
        {pre_s}awaddr <= 32'h{base:x} + (({sname}_aw_i + 1) * {burst_bytes});
        {pre_s}awid <= ({sname}_aw_i + 1) & 3;
      end else {pre_s}awvalid <= 0;
    end else if (!{pre_s}awvalid && {sname}_aw_i == 0) begin
      {pre_s}awvalid <= 1; {pre_s}awaddr <= 32'h{base:x}; {pre_s}awlen <= {beats - 1};
      {pre_s}awsize <= {burst_size}; {pre_s}awburst <= 2'b01; {pre_s}awcache <= 4'b0011; {pre_s}awid <= 0;
    end
    // W channel
    if ({pre_s}wvalid && {pre_s}wready) begin
      if ({sname}_wf < 0) {sname}_wf <= cyc;
      {sname}_wl <= cyc;
      if ({sname}_w_b + 1 < {beats}) begin
        {sname}_w_b <= {sname}_w_b + 1;
        {pre_s}wlast <= ({sname}_w_b + 2 == {beats});
        {pre_s}wdata <= {{{words32}{{16'h{0xA000 + idx:04x}, {sname}_wnext_beat}}}};
      end else if ({sname}_w_i + 1 < {bursts}) begin
        {sname}_w_i <= {sname}_w_i + 1;
        {sname}_w_b <= 0;
        {pre_s}wlast <= ({beats} == 1);
        {pre_s}wstrb <= {wstrb_next};
        {pre_s}wdata <= {{{words32}{{16'h{0xA000 + idx:04x}, {sname}_wnext_burst}}}};
      end else {pre_s}wvalid <= 0;
    end else if (!{pre_s}wvalid && {sname}_w_i == 0 && {sname}_w_b == 0) begin
      {pre_s}wvalid <= 1; {pre_s}wlast <= ({beats} == 1);
      {pre_s}wstrb <= {wstrb_init};
      {pre_s}wdata <= {{{words32}{{32'h{0xA000 + idx:04x}0000}}}};
    end
    // B channel
    if ({pre_s}bvalid && {pre_s}bready) begin
      if ({pre_s}bresp != 2'b00) data_err <= data_err + 1;
      {sname}_bdone <= {sname}_bdone + 1;
    end
    // AR channel
    if ({pre_s}arvalid && {pre_s}arready) begin
      if ({sname}_ar_i + 1 < {bursts}) begin
        {sname}_ar_i <= {sname}_ar_i + 1;
        {pre_s}araddr <= 32'h{base + 0x8000:x} + (({sname}_ar_i + 1) * {burst_bytes});
        {pre_s}arid <= ({sname}_ar_i + 1) & 3;
      end else {pre_s}arvalid <= 0;
    end else if (!{pre_s}arvalid && {sname}_ar_i == 0) begin
      {pre_s}arvalid <= 1; {pre_s}araddr <= 32'h{base + 0x8000:x}; {pre_s}arlen <= {beats - 1};
      {pre_s}arsize <= {burst_size}; {pre_s}arburst <= 2'b01; {pre_s}arcache <= 4'b0011; {pre_s}arid <= 0;
    end
    // R channel
    if ({pre_s}rvalid && {pre_s}rready) begin
      if ({sname}_rf < 0) {sname}_rf <= cyc;
      {sname}_rl <= cyc;
      if ({pre_s}rresp != 2'b00) data_err <= data_err + 1;
      if ({rdata_word} !== (32'h{0xC000 + idx:04x}0000 | {sname}_rbeats[15:0]))
        data_err <= data_err + 1;
      {sname}_rbeats <= {sname}_rbeats + 1;
      if ({pre_s}rlast) {sname}_rdone <= {sname}_rdone + 1;
    end
  end
end

// Zero-wait AXI4 target responder with FIFO queues for AW and AR.
reg [31:0] {tname}_awq [0:31];
integer {tname}_awh = 0, {tname}_awt = 0, {tname}_bpend = 0;
reg [31:0] {tname}_arq_id [0:31];
reg [7:0] {tname}_arq_len [0:31];
integer {tname}_arh = 0, {tname}_art = 0, {tname}_rcnt = 0, {tname}_rseq = 0;
wire [15:0] {tname}_rseq_next = {tname}_rseq[15:0] + 16'd1;
always @(posedge clk_main) begin
  if (!reset_n) begin
    {pre_t}awready <= 1; {pre_t}wready <= 1; {pre_t}bvalid <= 0; {pre_t}bresp <= 0; {pre_t}bid <= 0;
    {pre_t}arready <= 1; {pre_t}rvalid <= 0; {pre_t}rresp <= 0; {pre_t}rlast <= 0; {pre_t}rid <= 0;
    {pre_t}rdata <= 0;
    {tname}_awh <= 0; {tname}_awt <= 0; {tname}_bpend <= 0;
    {tname}_arh <= 0; {tname}_art <= 0; {tname}_rcnt <= 0; {tname}_rseq <= 0;
  end else begin
    {pre_t}awready <= 1; {pre_t}wready <= 1; {pre_t}arready <= 1;
    if ({pre_t}awvalid && {pre_t}awready) begin
      {tname}_awq[{tname}_awt & 31] <= {pre_t}awid;
      {tname}_awt <= {tname}_awt + 1;
    end
    if ({pre_t}wvalid && {pre_t}wready && {pre_t}wlast)
      {tname}_bpend <= {tname}_bpend + 1;
    if ({pre_t}bvalid && {pre_t}bready) begin
      if (({tname}_bpend > (({pre_t}wvalid && {pre_t}wready && {pre_t}wlast) ? 0 : 1))
          && ({tname}_awh + 1 < {tname}_awt)) begin
        {pre_t}bid <= {tname}_awq[({tname}_awh + 1) & 31];
        {tname}_awh <= {tname}_awh + 1;
        {tname}_bpend <= {tname}_bpend - 1 + (({pre_t}wvalid && {pre_t}wready && {pre_t}wlast) ? 1 : 0);
      end else begin
        {pre_t}bvalid <= 0;
        {tname}_awh <= {tname}_awh + 1;
        {tname}_bpend <= {tname}_bpend - 1 + (({pre_t}wvalid && {pre_t}wready && {pre_t}wlast) ? 1 : 0);
      end
    end else if (!{pre_t}bvalid && ({tname}_bpend > 0) && ({tname}_awh < {tname}_awt)) begin
      {pre_t}bvalid <= 1; {pre_t}bresp <= 2'b00; {pre_t}bid <= {tname}_awq[{tname}_awh & 31];
    end
    if ({pre_t}arvalid && {pre_t}arready) begin
      {tname}_arq_id[{tname}_art & 31] <= {pre_t}arid;
      {tname}_arq_len[{tname}_art & 31] <= {pre_t}arlen;
      {tname}_art <= {tname}_art + 1;
    end
    if ({pre_t}rvalid && {pre_t}rready) begin
      {tname}_rseq <= {tname}_rseq + 1;
      if ({pre_t}rlast) begin
        if ({tname}_arh + 1 < {tname}_art) begin
          {tname}_arh <= {tname}_arh + 1;
          {tname}_rcnt <= 0;
          {pre_t}rid <= {tname}_arq_id[({tname}_arh + 1) & 31];
          {pre_t}rlast <= ({tname}_arq_len[({tname}_arh + 1) & 31] == 0);
          {pre_t}rdata <= {{{words32}{{16'h{0xC000 + idx:04x}, {tname}_rseq_next}}}};
        end else begin
          {pre_t}rvalid <= 0;
          {tname}_arh <= {tname}_arh + 1;
        end
      end else begin
        {tname}_rcnt <= {tname}_rcnt + 1;
        {pre_t}rlast <= ({tname}_rcnt + 1 == {tname}_arq_len[{tname}_arh & 31]);
        {pre_t}rdata <= {{{words32}{{16'h{0xC000 + idx:04x}, {tname}_rseq_next}}}};
      end
    end else if (!{pre_t}rvalid && ({tname}_arh < {tname}_art)) begin
      {pre_t}rvalid <= 1; {pre_t}rresp <= 2'b00; {tname}_rcnt <= 0;
      {pre_t}rid <= {tname}_arq_id[{tname}_arh & 31];
      {pre_t}rlast <= ({tname}_arq_len[{tname}_arh & 31] == 0);
      {pre_t}rdata <= {{{words32}{{16'h{0xC000 + idx:04x}, {tname}_rseq[15:0]}}}};
    end
  end
end
""")

    done_expr = " && ".join(s_done_terms)
    wf_min = f"{pairs[0][0]}_wf"
    wl_max = f"{pairs[0][0]}_wl"
    rf_min = f"{pairs[0][0]}_rf"
    rl_max = f"{pairs[0][0]}_rl"
    agg_lines = []
    for sname, _, _, _ in pairs[1:]:
        agg_lines.append(f"  if ({sname}_wf < wf_lo) wf_lo = {sname}_wf;")
        agg_lines.append(f"  if ({sname}_wl > wl_hi) wl_hi = {sname}_wl;")
        agg_lines.append(f"  if ({sname}_rf < rf_lo) rf_lo = {sname}_rf;")
        agg_lines.append(f"  if ({sname}_rl > rl_hi) rl_hi = {sname}_rl;")
    agg_code = "\n".join(agg_lines)
    lines.append(f"""
integer guard = 0, wf_lo, wl_hi, rf_lo, rl_hi, w_span, r_span;
initial begin
  reset_n = 0; repeat (6) @(posedge clk_main);
  reset_n = 1; repeat (4) @(posedge clk_main);
  start = 1;
  while (!({done_expr})) begin
    @(posedge clk_main);
    guard = guard + 1;
    if (guard > 200000) begin $display("RATE_TIMEOUT"); $fatal(1); end
  end
  repeat (4) @(posedge clk_main);
  if (data_err != 0) begin $display("RATE_DATA_ERR=%0d", data_err); $fatal(1); end
  wf_lo = {wf_min}; wl_hi = {wl_max}; rf_lo = {rf_min}; rl_hi = {rl_max};
{agg_code}
  w_span = wl_hi - wf_lo + 1;
  r_span = rl_hi - rf_lo + 1;
  $display("NOCLOOM_PASS RATE_PASS bursts=%0d bytes=%0d w_span=%0d r_span=%0d", {bursts}, {burst_bytes}, w_span, r_span);
  $finish;
end
endmodule
""")
    return "\n".join(lines) + "\n"


def _sim_rate(case_dir, compiled_dir, mapping, vpath, pairs, burst_bytes, burst_size, bursts):
    case_dir.mkdir(parents=True, exist_ok=True)
    (case_dir / "network.v").write_text(generated_rtl(vpath), encoding="utf-8")
    (case_dir / "tb.sv").write_text(
        _streaming_tb(mapping, pairs, burst_bytes, burst_size, bursts), encoding="utf-8"
    )
    rc = simulate(case_dir, compiled_dir)
    log = (case_dir / "simulation.log").read_text(encoding="utf-8")
    m = re.search(r"RATE_PASS bursts=(\d+) bytes=(\d+) w_span=(\d+) r_span=(\d+)", log)
    assert rc == 0 and m, log[-3000:]
    b_cnt, b_sz, w_span, r_span = map(int, m.groups())
    total_bytes = b_cnt * b_sz
    return {
        "w_span": w_span,
        "r_span": r_span,
        "w_bytes_per_cycle": round(total_bytes / w_span, 3),
        "r_bytes_per_cycle": round(total_bytes / r_span, 3),
    }


def _storage_summary(mapping):
    net = mapping["network"]
    storage = net.get("storage", [])
    adapters = net.get("adapters", [])
    graphs = {key: set(net.get(key, [])) for key in
              ("request_nodes", "response_nodes", "read_request_nodes", "read_response_nodes")}
    switches = set().union(*graphs.values())
    return {
        "switches": len(switches),
        "switches_by_graph": {key: len(nodes) for key, nodes in graphs.items()},
        "adapters": len(adapters),
        "storage_resources": len(storage),
        "ports": len(mapping.get("ports", [])),
    }


def _peak_load(report):
    p = report["peak"]["load"]
    return float(p["decimal"] if p["status"] == "exact" else p["high_decimal"])


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--cli", required=True)
    ap.add_argument("--work", required=True)
    args = ap.parse_args()

    cli = Path(args.cli).resolve()
    base = Path(args.work).resolve()
    base.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="run-", dir=base))
    (base / "latest.txt").write_text(str(work) + "\n", encoding="utf-8")
    compiled = work / "compiled"

    results = {"pair_rates": {}, "mesh_16x16": {}, "mesh_4x4_sim": {}}

    # 1. Single 1024-bit initiator -> 1024-bit target over 32B vs 128B paths.
    for word in (32, 128):
        pdir = work / f"pair_{word}"
        y, mapping, vpath = _run_cli_gen(cli, _pair_config(word), pdir)
        # nocloom loads for 512-byte full-beat INCR at 128 GB/s per direction.
        rep512 = _run_cli_loads(cli, y, _pair_traffic(512, 128), pdir / "loads_512")
        # Confirm 64-byte narrow bursts on a 1024-bit initiator are rejected by nocloom loads.
        err64 = _run_cli_loads(cli, y, _pair_traffic(64, 64), pdir / "loads_64", expect_rc=1)
        assert "NCL_TRAFFIC_UNSUPPORTED" in err64, err64

        sim512 = _sim_rate(
            pdir / "sim_512", compiled, mapping, vpath, [("s0", "t0", 0, 1024)],
            burst_bytes=512, burst_size=7, bursts=24,
        )
        sim64 = _sim_rate(
            pdir / "sim_64", compiled, mapping, vpath, [("s0", "t0", 0, 1024)],
            burst_bytes=64, burst_size=6, bursts=32,
        )
        wlink = next(l for l in rep512["links"] if l["link"] == "wreq/wreq_node0>wreq_node1")
        link_cap_gbs = float(wlink["positions"][0]["byte_capacity"]["decimal"]) / 1e9
        assert abs(link_cap_gbs - float(word)) < 1e-6, (word, link_cap_gbs)
        results["pair_rates"][str(word)] = {
            "loads_512_peak": _peak_load(rep512),
            "loads_512_link_byte_capacity_gbs": link_cap_gbs,
            "sim_512": sim512,
            "sim_64": sim64,
            "storage": _storage_summary(mapping),
        }

    r32 = results["pair_rates"]["32"]
    r128 = results["pair_rates"]["128"]
    assert abs(r32["loads_512_peak"] - 4.0) < 1e-6, r32
    assert abs(r128["loads_512_peak"] - 1.0) < 1e-6, r128
    w_ratio_512 = r128["sim_512"]["w_bytes_per_cycle"] / r32["sim_512"]["w_bytes_per_cycle"]
    r_ratio_512 = r128["sim_512"]["r_bytes_per_cycle"] / r32["sim_512"]["r_bytes_per_cycle"]
    w_ratio_64 = r128["sim_64"]["w_bytes_per_cycle"] / r32["sim_64"]["w_bytes_per_cycle"]
    r_ratio_64 = r128["sim_64"]["r_bytes_per_cycle"] / r32["sim_64"]["r_bytes_per_cycle"]
    assert w_ratio_512 >= 3.8 and r_ratio_512 >= 3.8, (w_ratio_512, r_ratio_512, r32, r128)
    assert 1.85 <= w_ratio_64 <= 2.15 and 1.85 <= r_ratio_64 <= 2.15, (w_ratio_64, r_ratio_64, r32, r128)
    results["pair_ratios"] = {
        "full_512_write_ratio": round(w_ratio_512, 3),
        "full_512_read_ratio": round(r_ratio_512, 3),
        "narrow_64_write_ratio": round(w_ratio_64, 3),
        "narrow_64_read_ratio": round(r_ratio_64, 3),
    }

    # 2. Full 16x16 2 TB/s comparison (16 source groups x 64 GB/s W + 64 GB/s R = 2.048 TB/s total, 1 GHz).
    for label, word, ebits, planes in (
        ("mesh16_32B", 32, 1024, 1),
        ("mesh16_128B", 128, 1024, 1),
        ("mesh16_4x32B_ports", 32, 256, 4),
    ):
        mdir = work / label
        cfg = _mesh_config(label, grid=4, word_bytes=word, endpoint_bits=ebits, planes=planes)
        y, mapping, _ = _run_cli_gen(cli, cfg, mdir)
        rep = _run_cli_loads(cli, y, _mesh_traffic(4, planes, 64, 512), mdir / "loads")
        storage = _storage_summary(mapping)
        sources = len(cfg["initiators"])
        assert sources == 16 * planes
        assert list(storage["switches_by_graph"].values()) == [sources] * 4
        assert storage["switches"] == 4 * sources
        results["mesh_16x16"][label] = {
            "word_bytes": word,
            "endpoint_bits": ebits,
            "planes": planes,
            "peak_load": _peak_load(rep),
            "physical_sources": sources,
            "per_port_capacity_gbs": ebits // 8,
            "per_port_offered_gbs_per_direction": 64 // planes,
            "per_group_link_capacity_gbs": word * planes,
            "total_offered_gbs": 2 * sources * (64 // planes),
            "storage": storage,
        }

    assert abs(results["mesh_16x16"]["mesh16_32B"]["peak_load"] - 4.0) < 1e-6
    assert abs(results["mesh_16x16"]["mesh16_128B"]["peak_load"] - 1.0) < 1e-6
    assert abs(results["mesh_16x16"]["mesh16_4x32B_ports"]["peak_load"] - 1.0) < 1e-6

    # 3. Reduced 4x4 (2x2 mesh, 4 sources -> 4 memories) RTL simulation in Icarus Verilog.
    for label, word, ebits, planes in (
        ("mesh4_32B", 32, 1024, 1),
        ("mesh4_128B", 128, 1024, 1),
        ("mesh4_1of4_32B", 32, 256, 1),
    ):
        mdir = work / label
        cfg = _mesh_config(label, grid=2, word_bytes=word, endpoint_bits=ebits, planes=planes)
        y, mapping, vpath = _run_cli_gen(cli, cfg, mdir)
        pairs = []
        for r in range(2):
            for c in range(2):
                tr, tc = 1 - r, 1 - c
                base = (tr * 2 + tc) * 0x10000
                pairs.append((f"s0_{r}_{c}", f"m0_{tr}_{tc}", base, ebits))
        sz = int(math.log2(ebits // 8))
        sim = _sim_rate(mdir / "sim", compiled, mapping, vpath, pairs,
                        burst_bytes=512, burst_size=sz, bursts=16)
        # Scale aggregate across 4 pairs (and x4 planes for independent 32B ports).
        mult = 4 * (4 if label == "mesh4_1of4_32B" else 1)
        results["mesh_4x4_sim"][label] = {
            "per_pair": sim,
            "aggregate_w_bytes_per_cycle": round(sim["w_bytes_per_cycle"] * mult, 2),
            "aggregate_r_bytes_per_cycle": round(sim["r_bytes_per_cycle"] * mult, 2),
            "storage": _storage_summary(mapping),
        }

    m32 = results["mesh_4x4_sim"]["mesh4_32B"]["aggregate_w_bytes_per_cycle"]
    m128 = results["mesh_4x4_sim"]["mesh4_128B"]["aggregate_w_bytes_per_cycle"]
    m4x32 = results["mesh_4x4_sim"]["mesh4_1of4_32B"]["aggregate_w_bytes_per_cycle"]
    assert m128 / m32 >= 3.8, (m32, m128)
    assert abs(m128 - m4x32) / m128 < 0.05, (m128, m4x32)

    (work / "results.json").write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(results, indent=2))
    print("NOCLOOM_PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
