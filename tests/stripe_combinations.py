#!/usr/bin/env python3
"""Systematic RTL combination enumeration for striped address regions.

Exercises striped regions (page-level >= 4 KiB and subpage, whole-page and partial-page,
2 to 8 members) combined with direct slot tracking, multi-slot splitting, multi-flow targets,
multi-path responses and excluded flow pairs, error logging, AXI4/AXI3/AXI4-Lite protocols,
64-byte and 128-byte wide words, width conversion, network/target exclusive access, automatic
and named default targets, and unsupported combination rejections.

Every transaction test runs generated RTL through sim_engine.Simulation and compares source
and target beats against an independent Python address/memory model.
"""
from collections import Counter, defaultdict
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

from sim_engine import Simulation, generated_rtl
from stripe_bench import port_decls_and_conns


# ---------------------------------------------------------------------------
# Independent address/memory model and CLI helpers
# ---------------------------------------------------------------------------

def run_cli(cli, yaml_path, out_dir, extra=()):
    res = subprocess.run(
        [cli, "generate", str(yaml_path), "--out-dir", str(out_dir), *extra],
        capture_output=True, text=True, check=False,
    )
    if res.returncode != 0:
        raise AssertionError(f"nocloom generate failed:\n{res.stdout}\n{res.stderr}")


def expect_reject(cli, work, name, cfg, code, extra=()):
    d = work / name
    d.mkdir(parents=True, exist_ok=True)
    p = d / "design.yaml"
    p.write_text(json.dumps(cfg), encoding="utf-8")
    out = d / "out"
    cmd = [cli, "generate", str(p), "--out-dir", str(out), *extra]
    res = subprocess.run(cmd, capture_output=True, text=True, check=False)
    combined = res.stdout + "\n" + res.stderr
    assert res.returncode == 1, f"{name}: expected exit 1, got {res.returncode}\n{combined}"
    assert code in combined, f"{name}: expected diagnostic {code}, got:\n{combined}"
    assert not out.exists() or not any(out.iterdir()), f"{name}: unexpected output files"


def generate_design(cli, work, cfg, extra=()):
    work.mkdir(parents=True, exist_ok=True)
    p = work / "design.yaml"
    p.write_text(json.dumps(cfg), encoding="utf-8")
    out = work / "out"
    run_cli(cli, p, out, extra)
    mod = f"nocloom_{cfg['name']}"
    rtl = out / f"{mod}.v"
    (work / "network.v").write_text(generated_rtl(rtl), encoding="utf-8")
    m = json.loads((out / f"{mod}.map.json").read_text(encoding="utf-8"))
    return mod, rtl, m


def init_byte(target_idx, flow, local_addr):
    return (local_addr ^ (local_addr >> 8) ^ (53 * target_idx + 17 * flow + 91)) & 0xFF


def beat_word_hex(tx, beat, nbytes):
    """Deterministic nbytes-wide write payload matching TB 32-bit lane generator."""
    val = 0
    for w in range(nbytes // 4):
        lane = ((0xA51F3C00 ^ ((tx & 0xFFFF) << 12) ^ ((beat & 0xFF) << 4) ^ (w & 0xFF))
                + (w * 0x01010101 + tx * 0x10203 + beat * 0x101)) & 0xFFFFFFFF
        val |= lane << (32 * w)
    return val


def expand_burst(start, count, size_bytes, burst):
    """Return list of beat byte addresses per AXI INCR/WRAP/FIXED rules."""
    aligned = (start // size_bytes) * size_bytes
    if burst == 0:
        return [start] * count
    if burst == 2:
        span = count * size_bytes
        lo = (start // span) * span
        return [lo + ((aligned - lo + k * size_bytes) % span) for k in range(count)]
    return [start if k == 0 else aligned + k * size_bytes for k in range(count)]


class IndependentModel:
    """Independent address decoder and byte memory across ordinary and striped regions."""

    def __init__(self, cfg):
        self.targets = {t["name"]: i for i, t in enumerate(cfg["targets"])}
        self.ordinaries = []
        for i, t in enumerate(cfg["targets"]):
            for m in t.get("mappings", ()):
                self.ordinaries.append((
                    int(m["base"], 0),
                    int(m["size"], 0),
                    i,
                    int(m.get("flow", 0)),
                    int(m.get("local_address", "0x0"), 0),
                ))
        # Smaller overlapping ordinary mapping takes precedence.
        self.ordinaries.sort(key=lambda r: (r[1], r[0]))
        self.stripes = []
        for s in cfg.get("address_stripes", ()):
            members = [
                (self.targets[m["target"]], int(m.get("flow", 0)),
                 int(m.get("local_address", "0x0"), 0))
                for m in s["members"]
            ]
            self.stripes.append((
                int(s["base"], 0),
                int(s["size"], 0),
                int(s["stripe_bytes"]),
                members,
            ))
        self.mem = {}

    def decode(self, addr):
        for base, size, grain, members in self.stripes:
            if base <= addr < base + size:
                off = addr - base
                stripe_idx, lane = divmod(off, grain)
                row, h = divmod(stripe_idx, len(members))
                ti, flow, local_base = members[h]
                return ti, flow, local_base + row * grain + lane
        for base, size, ti, flow, local_base in self.ordinaries:
            if base <= addr < base + size:
                return ti, flow, local_base + (addr - base)
        return None

    def read_byte(self, ti, flow, local_addr):
        key = (ti, flow, local_addr)
        if key not in self.mem:
            return init_byte(ti, flow, local_addr)
        return self.mem[key]

    def write_byte(self, ti, flow, local_addr, val):
        self.mem[(ti, flow, local_addr)] = val & 0xFF


def parse_ports(rtl_path, mod):
    text = rtl_path.read_text(encoding="utf-8")
    m = re.search(rf"module\s+{re.escape(mod)}\s*\((.*?)\);", text, re.S)
    assert m, f"module {mod} not found"
    ports = {}
    for raw in m.group(1).split(","):
        line = raw.strip()
        if not line:
            continue
        pm = re.match(r"^(input|output)\s+wire\s+(?:\[(\d+):0\]\s+)?(\w+)$", line)
        assert pm, f"cannot parse port: {line}"
        direction, msb, name = pm.groups()
        ports[name] = (direction, int(msb) + 1 if msb is not None else 1)
    return ports


def target_mem_bounds(cfg, ti):
    """Compute per-flow [low, high) byte spans needed in a target BFM."""
    t = cfg["targets"][ti]
    flows = int(t.get("flows", 1))
    bounds = {}
    for f in range(flows):
        lo, hi = None, None
        for m in t.get("mappings", ()):
            if int(m.get("flow", 0)) == f:
                lb = int(m.get("local_address", "0x0"), 0)
                sz = int(m["size"], 0)
                lo = lb if lo is None else min(lo, lb)
                hi = lb + sz if hi is None else max(hi, lb + sz)
        for s in cfg.get("address_stripes", ()):
            n = len(s["members"])
            sz = int(s["size"], 0) // n
            for mem in s["members"]:
                if mem["target"] == t["name"] and int(mem.get("flow", 0)) == f:
                    lb = int(mem.get("local_address", "0x0"), 0)
                    lo = lb if lo is None else min(lo, lb)
                    hi = lb + sz if hi is None else max(hi, lb + sz)
        if lo is None:
            lo, hi = 0, 256
        bounds[f] = (lo, hi)
    return bounds


# ---------------------------------------------------------------------------
# Verilog-2001 / SV BFM generators (2-state safe)
# ---------------------------------------------------------------------------

def payload_func_sv(nbytes):
    w32 = nbytes // 4
    lines = [
        f"function [{nbytes * 8 - 1}:0] gen_payload_{nbytes};",
        "  input integer tx_i;",
        "  input integer beat_i;",
        "  integer w;",
        "  reg [31:0] lane;",
        f"  reg [{nbytes * 8 - 1}:0] acc;",
        "  begin",
        f"    acc = {nbytes * 8}'d0;",
        f"    for (w = 0; w < {w32}; w = w + 1) begin",
        "      lane = ((32'hA51F3C00 ^ ((tx_i & 32'hFFFF) << 12) ^ ((beat_i & 32'hFF) << 4) ^ (w & 32'hFF))",
        "              + (w * 32'h01010101 + tx_i * 32'h10203 + beat_i * 32'h101));",
        "      acc[w * 32 +: 32] = lane;",
        "    end",
        f"    gen_payload_{nbytes} = acc;",
        "  end",
        "endfunction",
    ]
    return "\n".join(lines)


def axi_full_target_bfm(name, ti, ports, dw, aw, lw, bounds, delay=1, seed="BEEF",
                        axi3=False, flows=1, err_lo=-1, err_hi=-1, excl_target=False,
                        log_trace=True):
    """Generic AXI4/AXI3 target BFM with per-flow byte memory, optional exclusive monitor,
    optional SLVERR window, WID check, and beat logging.
    """
    sb = dw // 8
    iw = ports[f"nl_t_{name}_arid"][1]
    flow_bits = (flows - 1).bit_length() if flows > 1 else 0
    lo = min(b[0] for b in bounds.values())
    hi = max(b[1] for b in bounds.values())
    # Cap simulation backing array while keeping compact mapped window; all tests here <= 512 KiB.
    span = max(hi - lo, sb)
    assert span <= 524288, f"{name}: target local span too large for flat BFM array: {span}"
    wid_chk = (
        f"if (nl_t_{name}_wid !== {name}_w_id) begin "
        f"$display(\"CHECK_FAIL: {name} WID mismatch\"); $finish(1); end"
        if axi3 else ""
    )
    has_lock = f"nl_t_{name}_arlock" in ports
    flow_expr_aw = f"nl_t_{name}_awid[{flow_bits - 1}:0]" if flow_bits else "0"
    flow_expr_ar = f"nl_t_{name}_arid[{flow_bits - 1}:0]" if flow_bits else "0"
    flow_expr_w = f"{name}_w_id[{flow_bits - 1}:0]" if flow_bits else "0"
    flow_expr_r = f"{name}_r_id[{flow_bits - 1}:0]" if flow_bits else "0"

    # Per-flow memory array indexing: [flow * span + (addr - lo)]
    total_bytes = flows * span
    init_code = f"""
  for ({name}_fi = 0; {name}_fi < {flows}; {name}_fi = {name}_fi + 1) begin
    for ({name}_bi = 0; {name}_bi < {span}; {name}_bi = {name}_bi + 1) begin
      {name}_mem[{name}_fi * {span} + {name}_bi] =
        (({name}_bi + {lo}) ^ (({name}_bi + {lo}) >> 8) ^ (53 * {ti} + 17 * {name}_fi + 91)) & 8'hFF;
    end
  end"""

    err_w_cond = (
        f"(w_addr >= {aw}'d{err_lo} && w_addr < {aw}'d{err_hi})"
        if err_lo >= 0 else "1'b0"
    )
    err_r_cond = (
        f"(r_addr >= {aw}'d{err_lo} && r_addr < {aw}'d{err_hi})"
        if err_lo >= 0 else "1'b0"
    )
    trace_w = (
        f'if (trace_on) $fdisplay(trace, "W %0d {ti} %0d %h %h %h", tx_id, {flow_expr_w}, '
        f'{name}_w_addr, nl_t_{name}_wstrb, nl_t_{name}_wdata);'
        if log_trace else ""
    )
    trace_r = (
        f'if (trace_on) $fdisplay(trace, "R %0d {ti} %0d %h", tx_id, {flow_expr_r}, {name}_r_addr);'
        if log_trace else ""
    )
    excl_decls = ""
    excl_rst = ""
    excl_ar = ""
    excl_aw = ""
    excl_w_gate = "1'b1"
    excl_r_resp = "2'b00"
    excl_b_resp = f"{name}_b_resp_q"
    if excl_target and has_lock:
        arlock_bit = (f"nl_t_{name}_arlock[0]" if ports[f"nl_t_{name}_arlock"][1] > 1
                      else f"nl_t_{name}_arlock")
        awlock_bit = (f"nl_t_{name}_awlock[0]" if ports[f"nl_t_{name}_awlock"][1] > 1
                      else f"nl_t_{name}_awlock")
        excl_decls = f"""
reg {name}_ex_valid;
reg [{aw - 1}:0] {name}_ex_addr;
reg [{iw - 1}:0] {name}_ex_id;
reg {name}_w_lock, {name}_r_lock, {name}_w_ex_ok;"""
        excl_rst = f"{name}_ex_valid <= 0; {name}_w_lock <= 0; {name}_r_lock <= 0; {name}_w_ex_ok <= 0;"
        excl_ar = f"""
      {name}_r_lock <= {arlock_bit};
      if ({arlock_bit}) begin
        {name}_ex_valid <= 1'b1;
        {name}_ex_addr <= nl_t_{name}_araddr & ~({aw}'d63);
        {name}_ex_id <= nl_t_{name}_arid;
      end"""
        excl_aw = f"""
      {name}_w_lock <= {awlock_bit};
      if ({awlock_bit}) begin
        if ({name}_ex_valid && {name}_ex_id == nl_t_{name}_awid &&
            {name}_ex_addr == (nl_t_{name}_awaddr & ~({aw}'d63))) begin
          {name}_w_ex_ok <= 1'b1;
          {name}_ex_valid <= 1'b0;
        end else begin
          {name}_w_ex_ok <= 1'b0;
        end
      end else begin
        {name}_w_ex_ok <= 1'b0;
        if ({name}_ex_valid && {name}_ex_addr == (nl_t_{name}_awaddr & ~({aw}'d63)))
          {name}_ex_valid <= 1'b0;
      end"""
        excl_w_gate = f"(!{name}_w_lock || {name}_w_ex_ok)"
        excl_r_resp = f"({name}_r_lock ? 2'b01 : 2'b00)"
        excl_b_resp = f"({name}_b_resp_q != 2'b00 ? {name}_b_resp_q : ({name}_w_lock ? ({name}_w_ex_ok ? 2'b01 : 2'b00) : 2'b00))"

    return f"""
// --- AXI target BFM {name} (ti={ti}, dw={dw}, aw={aw}, iw={iw}, flows={flows}) ---
reg [7:0] {name}_mem [0:{total_bytes - 1}];
integer {name}_fi, {name}_bi, {name}_aw_cnt, {name}_ar_cnt;
reg [15:0] {name}_lfsr;
reg {name}_aw_held, {name}_w_done, {name}_b_pend, {name}_r_active;
reg [{aw - 1}:0] {name}_w_addr, {name}_w_start, {name}_r_addr, {name}_r_start;
reg [{lw - 1}:0] {name}_w_len, {name}_w_cnt, {name}_r_len, {name}_r_cnt;
reg [2:0] {name}_w_size, {name}_r_size;
reg [1:0] {name}_w_burst, {name}_r_burst, {name}_b_resp_q;
reg [{iw - 1}:0] {name}_w_id, {name}_b_id_q, {name}_r_id;
integer {name}_b_timer, {name}_r_timer, {name}_delay_cfg;
integer {name}_last_r_send_cyc;
reg [{iw - 1}:0] {name}_last_ar_id;
{excl_decls}

function [{aw - 1}:0] {name}_next_addr;
  input [{aw - 1}:0] cur, start_a;
  input [2:0] sz;
  input [{lw - 1}:0] ln;
  input [1:0] bt;
  reg [{aw - 1}:0] stride, aligned, wrap_sz, wrap_base, nxt;
  begin
    stride = ({aw}'d1 << sz);
    aligned = (cur / stride) * stride;
    nxt = aligned + stride;
    if (bt == 2'd0) {name}_next_addr = cur;
    else if (bt == 2'd2) begin
      wrap_sz = stride * (ln + 1);
      wrap_base = (start_a / wrap_sz) * wrap_sz;
      {name}_next_addr = (nxt >= wrap_base + wrap_sz) ? wrap_base : nxt;
    end else {name}_next_addr = nxt;
  end
endfunction

initial begin
  {init_code}
  {name}_aw_cnt = 0; {name}_ar_cnt = 0;
  {name}_lfsr = 16'h{seed};
  {name}_delay_cfg = {delay};
  {name}_last_r_send_cyc = -1; {name}_last_ar_id = 0;
  {name}_aw_held = 0; {name}_w_done = 0; {name}_b_pend = 0; {name}_r_active = 0;
  {name}_b_timer = 0; {name}_r_timer = 0;
  nl_t_{name}_awready = 0; nl_t_{name}_wready = 0;
  nl_t_{name}_bvalid = 0; nl_t_{name}_bresp = 0; nl_t_{name}_bid = 0;
  nl_t_{name}_arready = 0;
  nl_t_{name}_rvalid = 0; nl_t_{name}_rdata = 0; nl_t_{name}_rresp = 0;
  nl_t_{name}_rlast = 0; nl_t_{name}_rid = 0;
end

always @(posedge clk_main) begin : blk_{name}
  integer bi, lane, fl, off_b;
  reg [{aw - 1}:0] w_addr, r_addr;
  reg [{dw - 1}:0] rword;
  reg [1:0] rresp_v;
  reg aw_fire, w_last_fire, b_fire, ar_fire, r_last_fire;
  if (!reset_n) begin
    {name}_aw_held <= 0; {name}_w_done <= 0; {name}_b_pend <= 0; {name}_r_active <= 0;
    {name}_b_timer <= 0; {name}_r_timer <= 0;
    nl_t_{name}_awready <= 0; nl_t_{name}_wready <= 0;
    nl_t_{name}_bvalid <= 0; nl_t_{name}_arready <= 0; nl_t_{name}_rvalid <= 0;
    {excl_rst}
  end else begin
    {name}_lfsr <= {{{name}_lfsr[14:0], {name}_lfsr[15] ^ {name}_lfsr[13] ^ {name}_lfsr[12] ^ {name}_lfsr[10]}};
    aw_fire = nl_t_{name}_awvalid && nl_t_{name}_awready;
    w_last_fire = {name}_aw_held && !{name}_w_done && nl_t_{name}_wvalid && nl_t_{name}_wready && ({name}_w_cnt == {name}_w_len);
    b_fire = nl_t_{name}_bvalid && nl_t_{name}_bready;
    ar_fire = nl_t_{name}_arvalid && nl_t_{name}_arready;
    r_last_fire = nl_t_{name}_rvalid && nl_t_{name}_rready && nl_t_{name}_rlast;

    if (aw_fire) begin
      {name}_aw_cnt = {name}_aw_cnt + 1;
      if (nl_t_{name}_awaddr < {aw}'d{lo} || nl_t_{name}_awaddr >= {aw}'d{hi}) begin
        $display("CHECK_FAIL: {name} AW local addr 0x%h out of [0x%h, 0x%h)",
                 nl_t_{name}_awaddr, {aw}'d{lo}, {aw}'d{hi});
        $finish(1);
      end
      {name}_aw_held <= 1;
      {name}_w_done <= 0;
      {name}_w_addr <= nl_t_{name}_awaddr;
      {name}_w_start <= nl_t_{name}_awaddr;
      {name}_w_len <= nl_t_{name}_awlen;
      {name}_w_cnt <= 0;
      {name}_w_size <= nl_t_{name}_awsize;
      {name}_w_burst <= nl_t_{name}_awburst;
      {name}_w_id <= nl_t_{name}_awid;
      {name}_b_resp_q <= 2'b00;
      {excl_aw}
    end

    if ({name}_aw_held && !{name}_w_done && nl_t_{name}_wvalid && nl_t_{name}_wready) begin
      {wid_chk}
      if (nl_t_{name}_wlast !== ({name}_w_cnt == {name}_w_len)) begin
        $display("CHECK_FAIL: {name} WLAST mismatch cnt=%0d len=%0d", {name}_w_cnt, {name}_w_len);
        $finish(1);
      end
      w_addr = {name}_w_addr;
      {trace_w}
      if ({err_w_cond}) begin
        {name}_b_resp_q <= 2'b10;
      end else if ({excl_w_gate}) begin
        fl = {flow_expr_w};
        off_b = (w_addr - {aw}'d{lo}) & ~({sb - 1});
        for (bi = 0; bi < {sb}; bi = bi + 1) begin
          if (nl_t_{name}_wstrb[bi]) begin
            lane = off_b + bi;
            if (lane >= 0 && lane < {span})
              {name}_mem[fl * {span} + lane] = nl_t_{name}_wdata[bi * 8 +: 8];
          end
        end
      end
      if ({name}_w_cnt == {name}_w_len) begin
        {name}_w_done <= 1;
        {name}_b_pend <= 1;
        {name}_b_id_q <= {name}_w_id;
        {name}_b_timer <= {name}_delay_cfg;
      end else begin
        {name}_w_cnt <= {name}_w_cnt + 1;
        {name}_w_addr <= {name}_next_addr(w_addr, {name}_w_start, {name}_w_size, {name}_w_len, {name}_w_burst);
      end
    end

    if (b_fire) begin
      nl_t_{name}_bvalid <= 0;
      {name}_aw_held <= 0;
      {name}_w_done <= 0;
    end else if ({name}_b_pend && !nl_t_{name}_bvalid) begin
      if ({name}_b_timer > 0) {name}_b_timer <= {name}_b_timer - 1;
      else begin
        nl_t_{name}_bvalid <= 1;
        nl_t_{name}_bid <= {name}_b_id_q;
        nl_t_{name}_bresp <= {excl_b_resp};
        {name}_b_pend <= 0;
      end
    end

    if (ar_fire) begin
      {name}_ar_cnt = {name}_ar_cnt + 1;
      {name}_last_ar_id <= nl_t_{name}_arid;
      if (nl_t_{name}_araddr < {aw}'d{lo} || nl_t_{name}_araddr >= {aw}'d{hi}) begin
        $display("CHECK_FAIL: {name} AR local addr 0x%h out of [0x%h, 0x%h)",
                 nl_t_{name}_araddr, {aw}'d{lo}, {aw}'d{hi});
        $finish(1);
      end
      {name}_r_active <= 1;
      {name}_r_addr <= nl_t_{name}_araddr;
      {name}_r_start <= nl_t_{name}_araddr;
      {name}_r_len <= nl_t_{name}_arlen;
      {name}_r_cnt <= 0;
      {name}_r_size <= nl_t_{name}_arsize;
      {name}_r_burst <= nl_t_{name}_arburst;
      {name}_r_id <= nl_t_{name}_arid;
      {name}_r_timer <= {name}_delay_cfg;
      {excl_ar}
    end

    if (nl_t_{name}_rvalid && nl_t_{name}_rready) begin
      {name}_last_r_send_cyc <= cyc;
      {trace_r}
      if (nl_t_{name}_rlast) begin
        nl_t_{name}_rvalid <= 0;
        {name}_r_active <= 0;
      end else begin
        {name}_r_cnt <= {name}_r_cnt + 1;
        r_addr = {name}_next_addr({name}_r_addr, {name}_r_start, {name}_r_size, {name}_r_len, {name}_r_burst);
        {name}_r_addr <= r_addr;
        fl = {flow_expr_r};
        off_b = (r_addr - {aw}'d{lo}) & ~({sb - 1});
        rword = {dw}'d0;
        for (bi = 0; bi < {sb}; bi = bi + 1) begin
          lane = off_b + bi;
          if (lane >= 0 && lane < {span})
            rword[bi * 8 +: 8] = {name}_mem[fl * {span} + lane];
        end
        rresp_v = ({err_r_cond}) ? 2'b10 : {excl_r_resp};
        nl_t_{name}_rdata <= rword;
        nl_t_{name}_rresp <= rresp_v;
        nl_t_{name}_rlast <= (({name}_r_cnt + 1) == {name}_r_len);
      end
    end else if ({name}_r_active && !nl_t_{name}_rvalid) begin
      if ({name}_r_timer > 0) {name}_r_timer <= {name}_r_timer - 1;
      else begin
        r_addr = {name}_r_addr;
        fl = {flow_expr_r};
        off_b = (r_addr - {aw}'d{lo}) & ~({sb - 1});
        rword = {dw}'d0;
        for (bi = 0; bi < {sb}; bi = bi + 1) begin
          lane = off_b + bi;
          if (lane >= 0 && lane < {span})
            rword[bi * 8 +: 8] = {name}_mem[fl * {span} + lane];
        end
        rresp_v = ({err_r_cond}) ? 2'b10 : {excl_r_resp};
        nl_t_{name}_rvalid <= 1;
        nl_t_{name}_rid <= {name}_r_id;
        nl_t_{name}_rdata <= rword;
        nl_t_{name}_rresp <= rresp_v;
        nl_t_{name}_rlast <= ({name}_r_len == 0);
      end
    end

    nl_t_{name}_awready <= !(({name}_aw_held && !b_fire) || aw_fire) && ({name}_lfsr[1:0] != 2'b00 || !bp_on);
    nl_t_{name}_wready  <= ({name}_aw_held && !{name}_w_done && !w_last_fire) && ({name}_lfsr[3:2] != 2'b00 || !bp_on);
    nl_t_{name}_arready <= !(({name}_r_active && !r_last_fire) || ar_fire) && ({name}_lfsr[5:4] != 2'b00 || !bp_on);
  end
end
"""


def axi_lite_port_bfm(name, sig_suffix, tag, ti, flow, dw, aw, lo, hi, delay=1, seed="CAFE",
                      log_trace=True):
    """AXI4-Lite target BFM bound to nl_t_{name}_{sig}{sig_suffix} (supports multi-flow ports)."""
    sb = dw // 8
    span = max(hi - lo, sb)
    def p(sig):
        return f"nl_t_{name}_{sig}{sig_suffix}"

    trace_w = (
        f'if (trace_on) $fdisplay(trace, "W %0d {ti} {flow} %h %h %h", tx_id, {tag}_w_addr, {tag}_w_strb, {tag}_w_data);'
        if log_trace else ""
    )
    trace_r = (
        f'if (trace_on) $fdisplay(trace, "R %0d {ti} {flow} %h", tx_id, {tag}_r_addr);'
        if log_trace else ""
    )
    return f"""
// --- AXI4-Lite target BFM {tag} (target={name}, suffix={sig_suffix}, ti={ti}, flow={flow}) ---
reg [7:0] {tag}_mem [0:{span - 1}];
integer {tag}_i, {tag}_aw_cnt, {tag}_ar_cnt;
reg [15:0] {tag}_lfsr;
reg {tag}_aw_got, {tag}_w_got, {tag}_b_pend, {tag}_r_pend;
reg [{aw - 1}:0] {tag}_w_addr, {tag}_r_addr;
reg [{dw - 1}:0] {tag}_w_data;
reg [{sb - 1}:0] {tag}_w_strb;
integer {tag}_b_timer, {tag}_r_timer;

initial begin
  for ({tag}_i = 0; {tag}_i < {span}; {tag}_i = {tag}_i + 1)
    {tag}_mem[{tag}_i] = (({tag}_i + {lo}) ^ (({tag}_i + {lo}) >> 8) ^ (53 * {ti} + 17 * {flow} + 91)) & 8'hFF;
  {tag}_aw_cnt = 0; {tag}_ar_cnt = 0;
  {tag}_lfsr = 16'h{seed};
  {tag}_aw_got = 0; {tag}_w_got = 0; {tag}_b_pend = 0; {tag}_r_pend = 0;
  {tag}_b_timer = 0; {tag}_r_timer = 0;
  {p("awready")} = 0; {p("wready")} = 0;
  {p("bvalid")} = 0; {p("bresp")} = 0;
  {p("arready")} = 0; {p("rvalid")} = 0; {p("rdata")} = 0; {p("rresp")} = 0;
end

always @(posedge clk_main) begin : blk_{tag}
  integer bi, lane, off_b;
  reg [{dw - 1}:0] rword;
  reg aw_fire, w_fire, b_fire, ar_fire, r_fire;
  if (!reset_n) begin
    {tag}_aw_got <= 0; {tag}_w_got <= 0; {tag}_b_pend <= 0; {tag}_r_pend <= 0;
    {p("awready")} <= 0; {p("wready")} <= 0; {p("bvalid")} <= 0;
    {p("arready")} <= 0; {p("rvalid")} <= 0;
  end else begin
    {tag}_lfsr <= {{{tag}_lfsr[14:0], {tag}_lfsr[15] ^ {tag}_lfsr[13] ^ {tag}_lfsr[12] ^ {tag}_lfsr[10]}};
    aw_fire = {p("awvalid")} && {p("awready")};
    w_fire = {p("wvalid")} && {p("wready")};
    b_fire = {p("bvalid")} && {p("bready")};
    ar_fire = {p("arvalid")} && {p("arready")};
    r_fire = {p("rvalid")} && {p("rready")};

    if (aw_fire) begin
      {tag}_aw_cnt = {tag}_aw_cnt + 1;
      if ({p("awaddr")} < {aw}'d{lo} || {p("awaddr")} >= {aw}'d{hi}) begin
        $display("CHECK_FAIL: {tag} Lite AW 0x%h out of [0x%h, 0x%h)", {p("awaddr")}, {aw}'d{lo}, {aw}'d{hi});
        $finish(1);
      end
      {tag}_aw_got <= 1;
      {tag}_w_addr <= {p("awaddr")};
    end
    if (w_fire) begin
      {tag}_w_got <= 1;
      {tag}_w_data <= {p("wdata")};
      {tag}_w_strb <= {p("wstrb")};
    end
    if ({tag}_aw_got && {tag}_w_got && !{tag}_b_pend && !{p("bvalid")}) begin
      {trace_w}
      off_b = ({tag}_w_addr - {aw}'d{lo}) & ~({sb - 1});
      for (bi = 0; bi < {sb}; bi = bi + 1) begin
        if ({tag}_w_strb[bi]) begin
          lane = off_b + bi;
          if (lane >= 0 && lane < {span})
            {tag}_mem[lane] = {tag}_w_data[bi * 8 +: 8];
        end
      end
      {tag}_b_pend <= 1;
      {tag}_b_timer <= {delay};
    end
    if (b_fire) begin
      {p("bvalid")} <= 0;
      {tag}_aw_got <= 0; {tag}_w_got <= 0;
    end else if ({tag}_b_pend && !{p("bvalid")}) begin
      if ({tag}_b_timer > 0) {tag}_b_timer <= {tag}_b_timer - 1;
      else begin
        {p("bvalid")} <= 1; {p("bresp")} <= 2'b00;
        {tag}_b_pend <= 0;
      end
    end

    if (ar_fire) begin
      {tag}_ar_cnt = {tag}_ar_cnt + 1;
      if ({p("araddr")} < {aw}'d{lo} || {p("araddr")} >= {aw}'d{hi}) begin
        $display("CHECK_FAIL: {tag} Lite AR 0x%h out of [0x%h, 0x%h)", {p("araddr")}, {aw}'d{lo}, {aw}'d{hi});
        $finish(1);
      end
      {tag}_r_pend <= 1;
      {tag}_r_addr <= {p("araddr")};
      {tag}_r_timer <= {delay};
    end
    if (r_fire) begin
      {trace_r}
      {p("rvalid")} <= 0;
    end else if ({tag}_r_pend && !{p("rvalid")}) begin
      if ({tag}_r_timer > 0) {tag}_r_timer <= {tag}_r_timer - 1;
      else begin
        off_b = ({tag}_r_addr - {aw}'d{lo}) & ~({sb - 1});
        rword = {dw}'d0;
        for (bi = 0; bi < {sb}; bi = bi + 1) begin
          lane = off_b + bi;
          if (lane >= 0 && lane < {span})
            rword[bi * 8 +: 8] = {tag}_mem[lane];
        end
        {p("rvalid")} <= 1; {p("rdata")} <= rword; {p("rresp")} <= 2'b00;
        {tag}_r_pend <= 0;
      end
    end

    {p("awready")} <= !(({tag}_aw_got && !b_fire) || aw_fire) && !({p("bvalid")} && !b_fire) && ({tag}_lfsr[1:0] != 2'b00 || !bp_on);
    {p("wready")}  <= !(({tag}_w_got && !b_fire) || w_fire) && !({p("bvalid")} && !b_fire) && ({tag}_lfsr[3:2] != 2'b00 || !bp_on);
    {p("arready")} <= !(({tag}_r_pend && !r_fire) || ar_fire) && !({p("rvalid")} && !r_fire) && ({tag}_lfsr[5:4] != 2'b00 || !bp_on);
  end
end
"""


def find_lite_port_suffixes(ports, target_name, flows):
    """Discover exact Verilog signal suffix for single-flow or multi-flow AXI4-Lite targets."""
    if flows == 1:
        assert f"nl_t_{target_name}_awvalid" in ports, f"missing nl_t_{target_name}_awvalid"
        return [(0, "")]
    found = []
    for f in range(flows):
        suf = f"_{f}"
        assert f"nl_t_{target_name}_awvalid{suf}" in ports, (
            f"missing nl_t_{target_name}_awvalid{suf}"
        )
        found.append((f, suf))
    return found


def axi_full_initiator_tasks(name, ports, dw, lw, axi3=False, aw=32):
    sb = dw // 8
    iw = ports[f"nl_i_{name}_arid"][1]
    lock_w = ports[f"nl_i_{name}_arlock"][1] if f"nl_i_{name}_arlock" in ports else 0
    has_cache = f"nl_i_{name}_awcache" in ports
    wid_drive = f"nl_i_{name}_wid = id;" if axi3 else ""
    lock_aw = (f"nl_i_{name}_awlock = lock[0];" if lock_w == 1
               else (f"nl_i_{name}_awlock = lock;" if lock_w else ""))
    lock_ar = (f"nl_i_{name}_arlock = lock[0];" if lock_w == 1
               else (f"nl_i_{name}_arlock = lock;" if lock_w else ""))
    cache_aw = f"nl_i_{name}_awcache = 4'b0011; nl_i_{name}_awprot = 3'b000;" if has_cache else ""
    cache_ar = f"nl_i_{name}_arcache = 4'b0011; nl_i_{name}_arprot = 3'b000;" if has_cache else ""
    return f"""
reg [{dw - 1}:0] {name}_rbuf [0:63];
reg [1:0] {name}_rresp [0:63];
reg [1:0] {name}_bresp;

task automatic do_write_{name};
  input integer cur_tx;
  input [{aw - 1}:0] addr;
  input [{lw - 1}:0] len;
  input [2:0] size;
  input [1:0] burst;
  input [1:0] lock;
  input [{iw - 1}:0] id;
  input [{sb - 1}:0] strb_mask;
  integer k, sz_b, lane_lo, bi;
  reg [{aw - 1}:0] baddr, aligned_a, wrap_sz, wrap_base;
  reg [{sb - 1}:0] beat_strb;
  begin
    tx_id = cur_tx;
    sz_b = (1 << size);
    aligned_a = (addr / sz_b) * sz_b;
    wrap_sz = sz_b * (len + 1);
    wrap_base = (addr / wrap_sz) * wrap_sz;
    @(negedge clk_main);
    nl_i_{name}_awaddr = addr; nl_i_{name}_awlen = len; nl_i_{name}_awsize = size;
    nl_i_{name}_awburst = burst; nl_i_{name}_awid = id;
    {lock_aw}
    {cache_aw}
    nl_i_{name}_awvalid = 1;
    @(posedge clk_main);
    while (!nl_i_{name}_awready) @(posedge clk_main);
    for (k = 0; k <= len; k = k + 1) begin
      if (burst == 2'd0) baddr = addr;
      else if (burst == 2'd2) baddr = wrap_base + ((aligned_a - wrap_base + k * sz_b) % wrap_sz);
      else baddr = (k == 0) ? addr : (aligned_a + k * sz_b);
      lane_lo = ((baddr & ({sb - 1})) / sz_b) * sz_b;
      beat_strb = {sb}'d0;
      for (bi = 0; bi < sz_b; bi = bi + 1)
        beat_strb[lane_lo + bi] = strb_mask[lane_lo + bi];
      @(negedge clk_main);
      nl_i_{name}_awvalid = 0;
      nl_i_{name}_wvalid = 1;
      nl_i_{name}_wdata = gen_payload_{sb}(cur_tx, k);
      nl_i_{name}_wstrb = beat_strb;
      nl_i_{name}_wlast = (k == len);
      {wid_drive}
      @(posedge clk_main);
      while (!nl_i_{name}_wready) @(posedge clk_main);
    end
    @(negedge clk_main);
    nl_i_{name}_wvalid = 0; nl_i_{name}_wlast = 0;
    nl_i_{name}_bready = 1;
    @(posedge clk_main);
    while (!(nl_i_{name}_bvalid && nl_i_{name}_bready)) @(posedge clk_main);
    if (nl_i_{name}_bid !== id) begin
      $display("CHECK_FAIL: {name} BID got %0d want %0d", nl_i_{name}_bid, id);
      $finish(1);
    end
    {name}_bresp = nl_i_{name}_bresp;
  end
endtask

task automatic do_read_{name};
  input integer cur_tx;
  input [{aw - 1}:0] addr;
  input [{lw - 1}:0] len;
  input [2:0] size;
  input [1:0] burst;
  input [1:0] lock;
  input [{iw - 1}:0] id;
  integer k;
  begin
    tx_id = cur_tx;
    @(negedge clk_main);
    nl_i_{name}_araddr = addr; nl_i_{name}_arlen = len; nl_i_{name}_arsize = size;
    nl_i_{name}_arburst = burst; nl_i_{name}_arid = id;
    {lock_ar}
    {cache_ar}
    nl_i_{name}_arvalid = 1;
    nl_i_{name}_rready = 1;
    @(posedge clk_main);
    while (!nl_i_{name}_arready) @(posedge clk_main);
    @(negedge clk_main);
    nl_i_{name}_arvalid = 0;
    k = 0;
    while (k <= len) begin
      @(posedge clk_main);
      if (nl_i_{name}_rvalid && nl_i_{name}_rready) begin
        if (nl_i_{name}_rid !== id) begin
          $display("CHECK_FAIL: {name} RID got %0d want %0d", nl_i_{name}_rid, id);
          $finish(1);
        end
        if (nl_i_{name}_rlast !== (k == len)) begin
          $display("CHECK_FAIL: {name} RLAST mismatch beat=%0d len=%0d", k, len);
          $finish(1);
        end
        {name}_rbuf[k] = nl_i_{name}_rdata;
        {name}_rresp[k] = nl_i_{name}_rresp;
        k = k + 1;
      end
    end
  end
endtask
"""


def axi_lite_initiator_tasks(name, dw, aw=32):
    sb = dw // 8
    return f"""
reg [{dw - 1}:0] {name}_rdata;
reg [1:0] {name}_resp;

task automatic do_lite_write_{name};
  input integer cur_tx;
  input [{aw - 1}:0] addr;
  input [{sb - 1}:0] strb;
  reg aw_done, w_done;
  begin
    tx_id = cur_tx;
    aw_done = 0; w_done = 0;
    @(negedge clk_main);
    nl_i_{name}_awaddr = addr; nl_i_{name}_awprot = 3'b000; nl_i_{name}_awvalid = 1;
    nl_i_{name}_wdata = gen_payload_{sb}(cur_tx, 0); nl_i_{name}_wstrb = strb; nl_i_{name}_wvalid = 1;
    nl_i_{name}_bready = 1;
    while (!aw_done || !w_done) begin
      @(posedge clk_main);
      if (!aw_done && nl_i_{name}_awvalid && nl_i_{name}_awready) aw_done = 1;
      if (!w_done && nl_i_{name}_wvalid && nl_i_{name}_wready) w_done = 1;
      @(negedge clk_main);
      if (aw_done) nl_i_{name}_awvalid = 0;
      if (w_done) nl_i_{name}_wvalid = 0;
    end
    @(posedge clk_main);
    while (!(nl_i_{name}_bvalid && nl_i_{name}_bready)) @(posedge clk_main);
    {name}_resp = nl_i_{name}_bresp;
  end
endtask

task automatic do_lite_read_{name};
  input integer cur_tx;
  input [{aw - 1}:0] addr;
  begin
    tx_id = cur_tx;
    @(negedge clk_main);
    nl_i_{name}_araddr = addr; nl_i_{name}_arprot = 3'b000; nl_i_{name}_arvalid = 1;
    nl_i_{name}_rready = 1;
    @(posedge clk_main);
    while (!nl_i_{name}_arready) @(posedge clk_main);
    @(negedge clk_main);
    nl_i_{name}_arvalid = 0;
    @(posedge clk_main);
    while (!(nl_i_{name}_rvalid && nl_i_{name}_rready)) @(posedge clk_main);
    {name}_rdata = nl_i_{name}_rdata;
    {name}_resp = nl_i_{name}_rresp;
  end
endtask
"""


def apb_initiator_tasks(name, aw=32):
    return f"""
task automatic apb_read_{name};
  input [{aw - 1}:0] addr;
  output [31:0] data;
  begin
    @(negedge clk_main);
    nl_i_{name}_paddr = addr; nl_i_{name}_pwrite = 0; nl_i_{name}_pstrb = 4'h0;
    nl_i_{name}_psel = 1; nl_i_{name}_penable = 0;
    @(negedge clk_main);
    nl_i_{name}_penable = 1;
    @(posedge clk_main);
    while (!nl_i_{name}_pready) @(posedge clk_main);
    if (nl_i_{name}_pslverr !== 1'b0) begin
      $display("CHECK_FAIL: {name} APB read slverr at 0x%h", addr);
      $finish(1);
    end
    data = nl_i_{name}_prdata;
    @(negedge clk_main);
    nl_i_{name}_psel = 0; nl_i_{name}_penable = 0;
  end
endtask

task automatic apb_write_{name};
  input [{aw - 1}:0] addr;
  input [31:0] data;
  begin
    @(negedge clk_main);
    nl_i_{name}_paddr = addr; nl_i_{name}_pwrite = 1; nl_i_{name}_pwdata = data;
    nl_i_{name}_pstrb = 4'hF; nl_i_{name}_psel = 1; nl_i_{name}_penable = 0;
    @(negedge clk_main);
    nl_i_{name}_penable = 1;
    @(posedge clk_main);
    while (!nl_i_{name}_pready) @(posedge clk_main);
    if (nl_i_{name}_pslverr !== 1'b0) begin
      $display("CHECK_FAIL: {name} APB write slverr at 0x%h", addr);
      $finish(1);
    end
    @(negedge clk_main);
    nl_i_{name}_psel = 0; nl_i_{name}_penable = 0; nl_i_{name}_pwrite = 0;
  end
endtask
"""


def base_cfg(name, initiators, targets, stripes, connectivity="all",
             transport=None, topology=None, error_logging=None, address_width=32):
    cfg = dict(
        schema_version=10,
        name=name,
        address_width=address_width,
        reset_ports=[dict(name="reset_n")],
        test_ports=[dict(name="test")],
        clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n",
                            test_port="test", gated=False)],
        initiators=initiators,
        targets=targets,
        connectivity=connectivity,
        output=dict(backend="verilog", language="verilog_2001"),
    )
    if stripes:
        cfg["address_stripes"] = stripes
    if transport:
        cfg["transport"] = transport
    if topology:
        cfg["topology"] = topology
    if error_logging:
        cfg["error_logging"] = error_logging
    return cfg


def axi_port(name, dw=32, aw=32, iw=4, lw=8, proto="axi4", **extra):
    d = dict(name=name, clock_domain="main", protocol=proto, data_width=dw, address_width=aw)
    if proto in ("axi4", "axi3"):
        d["id_width"] = iw
        d["len_width"] = lw
    d.update(extra)
    return d


def build_target_bfms(cfg, ports, overrides=None, log_trace=True):
    overrides = overrides or {}
    blocks = []
    for ti, t in enumerate(cfg["targets"]):
        if t.get("log_registers"):
            continue
        name = t["name"]
        proto = t["protocol"]
        dw = t["data_width"]
        aw = t.get("address_width", cfg["address_width"])
        flows = int(t.get("flows", 1))
        bounds = target_mem_bounds(cfg, ti)
        ov = overrides.get(name, {})
        if proto == "axi4_lite":
            for f, suf in find_lite_port_suffixes(ports, name, flows):
                lo, hi = bounds[f]
                tag = f"{name}_f{f}" if flows > 1 else name
                blocks.append(axi_lite_port_bfm(
                    name, suf, tag, ti, f, dw, aw, lo, hi,
                    delay=ov.get("delay", (ti + f) % 3),
                    seed=f"{0xC100 + ti * 31 + f * 7:04X}",
                    log_trace=log_trace,
                ))
        else:
            lw = t.get("len_width", 4 if proto == "axi3" else 8)
            blocks.append(axi_full_target_bfm(
                name, ti, ports, dw, aw, lw, bounds,
                delay=ov.get("delay", (ti % 3) + 1),
                seed=f"{0xA200 + ti * 37:04X}",
                axi3=(proto == "axi3"),
                flows=flows,
                err_lo=ov.get("err_lo", -1),
                err_hi=ov.get("err_hi", -1),
                excl_target=ov.get("excl_target", False),
                log_trace=log_trace,
            ))
    return "\n".join(blocks)


def zero_input_inits(ports, exclude=("clk_main", "reset_n")):
    lines = []
    for p, (direction, _) in sorted(ports.items()):
        if direction == "input" and p not in exclude:
            lines.append(f"  {p} = 0;")
    return "\n".join(lines)


def run_vector_verification(work, cfg, mod, rtl, init_name, vectors, extra_sv="",
                            target_overrides=None, init_extra_decls="", slverr_only=False,
                            check_target_beats=True, bp_on=1):
    """Run vector-driven R/W bursts on generated RTL and verify every beat against IndependentModel."""
    ports = parse_ports(rtl, mod)
    decl, conn = port_decls_and_conns(rtl, mod)
    init_cfg = next(i for i in cfg["initiators"] if i["name"] == init_name)
    dw = init_cfg["data_width"]
    sb = dw // 8
    proto = init_cfg["protocol"]
    lw = init_cfg.get("len_width", 4 if proto == "axi3" else 8)
    aw = init_cfg.get("address_width", cfg["address_width"])

    model = IndependentModel(cfg)
    expected = defaultdict(list)
    ordered = []
    narrow_tx = []
    cmd_lines = []
    beats = 0
    miss_code = 2 if slverr_only else 3
    same_width = all(
        t["data_width"] == dw for t in cfg["targets"] if not t.get("log_registers")
    )

    for vec in vectors:
        # vec = (addr, count, size_bytes, burst, wr, tx_id_val, strb_mask)
        addr, count, size_bytes, burst, wr, axid, strb_mask = vec
        tx = len(cmd_lines)
        ordered.append(burst == 1)
        narrow_tx.append(size_bytes < sb)
        size_enc = size_bytes.bit_length() - 1
        beat_addrs = expand_burst(addr, count, size_bytes, burst)
        mapped = [model.decode(a) for a in beat_addrs]
        resp = miss_code if None in mapped else 0
        cmd_lines.append(
            f"{tx} {addr:x} {count} {size_enc} {burst} {wr} {axid} {strb_mask:x}"
        )
        if wr:
            expected["B", tx].append((resp,))
        for k, (baddr, loc) in enumerate(zip(beat_addrs, mapped)):
            word_base_off = baddr & (sb - 1)
            lane_lo = (word_base_off // size_bytes) * size_bytes
            lane_hi = lane_lo + size_bytes
            # Active byte lanes for this beat
            beat_lo_addr = baddr & ~(sb - 1)
            if not wr:
                val = 0
                if loc is not None:
                    ti, fl, laddr = loc
                    lbase = laddr - (baddr - beat_lo_addr)
                    for b in range(lane_lo, lane_hi):
                        # Each byte in beat's active lane is in the same aligned size_bytes transfer.
                        byte_g = beat_lo_addr + b
                        dloc = model.decode(byte_g)
                        assert dloc is not None
                        val |= model.read_byte(*dloc) << (8 * b)
                expected["S", tx].append((k, 0 if loc is not None else miss_code, lane_lo, lane_hi, val))
                if check_target_beats and same_width and loc is not None:
                    expected["R", tx].append((loc[0], loc[1], loc[2]))
            else:
                wval = beat_word_hex(tx, k, sb)
                eff_strb = 0
                if loc is not None:
                    for b in range(lane_lo, lane_hi):
                        if (strb_mask >> b) & 1:
                            byte_g = beat_lo_addr + b
                            dloc = model.decode(byte_g)
                            assert dloc is not None
                            model.write_byte(*dloc, (wval >> (8 * b)) & 0xFF)
                            eff_strb |= (1 << b)
                    if check_target_beats and same_width:
                        expected["W", tx].append((loc[0], loc[1], loc[2], eff_strb, wval))
        beats += count

    (work / "vectors.txt").write_text("\n".join(cmd_lines) + "\n", encoding="utf-8")
    bfms = build_target_bfms(cfg, ports, overrides=target_overrides,
                             log_trace=(check_target_beats and same_width))
    if proto == "axi4_lite":
        init_tasks = axi_lite_initiator_tasks(init_name, dw, aw=aw)
        vec_body = f"""
      if (v_wr) begin
        do_lite_write_{init_name}(v_tx, v_addr, v_strb);
        $fdisplay(trace, "B %0d %0d", v_tx, {init_name}_resp);
      end else begin
        do_lite_read_{init_name}(v_tx, v_addr);
        $fdisplay(trace, "S %0d 0 %0d %h", v_tx, {init_name}_resp, {init_name}_rdata);
      end"""
    else:
        init_tasks = axi_full_initiator_tasks(init_name, ports, dw, lw, axi3=(proto == "axi3"), aw=aw)
        vec_body = f"""
      if (v_wr) begin
        do_write_{init_name}(v_tx, v_addr, v_cnt - 1, v_sz, v_burst, 2'b00, v_id, v_strb);
        $fdisplay(trace, "B %0d %0d", v_tx, {init_name}_bresp);
      end else begin
        do_read_{init_name}(v_tx, v_addr, v_cnt - 1, v_sz, v_burst, 2'b00, v_id);
        for (vk = 0; vk < v_cnt; vk = vk + 1)
          $fdisplay(trace, "S %0d %0d %0d %h", v_tx, vk, {init_name}_rresp[vk], {init_name}_rbuf[vk]);
      end"""

    tb = f"""`timescale 1ns/1ps
module tb;
{decl}
{mod} dut (
    {conn}
);
initial clk_main = 0;
always #5 clk_main = ~clk_main;
integer cyc, tx_id, trace, vectors, rc, vk;
integer v_tx, v_cnt, v_sz, v_burst, v_wr, v_id;
reg [{aw - 1}:0] v_addr;
reg [{sb - 1}:0] v_strb;
reg trace_on, bp_on;
always @(posedge clk_main) begin
  if (!reset_n) cyc <= 0;
  else cyc <= cyc + 1;
end
{payload_func_sv(sb)}
{init_extra_decls}
{bfms}
{init_tasks}
initial begin
{zero_input_inits(ports)}
  reset_n = 0;
  trace_on = 0;
  bp_on = {bp_on};
  tx_id = 0;
  trace = $fopen("trace.txt", "w");
  vectors = $fopen("vectors.txt", "r");
  repeat (8) @(negedge clk_main);
  reset_n = 1;
  repeat (6) @(negedge clk_main);
{extra_sv}
  trace_on = 1;
  while (!$feof(vectors)) begin
    rc = $fscanf(vectors, "%d %h %d %d %d %d %d %h", v_tx, v_addr, v_cnt, v_sz, v_burst, v_wr, v_id, v_strb);
    if (rc == 8) begin
{vec_body}
    end
  end
  trace_on = 0;
  $fclose(trace);
  $fclose(vectors);
  $display("CHECK_PASS");
  $finish;
end
initial begin #200000000; $display("CHECK_FAIL: timeout"); $finish(1); end
endmodule
"""
    (work / "tb.sv").write_text(tb, encoding="utf-8")
    res = Simulation(work, "network.v", run_timeout=180).run()
    assert res.returncode == 0, f"{work.name} sim failed:\n{res.stdout[-2500:]}\n{res.stderr[-1000:]}"

    actual = defaultdict(list)
    for line in (work / "trace.txt").read_text(encoding="utf-8").splitlines():
        parts = line.split()
        if not parts:
            continue
        tag, num = parts[0], int(parts[1])
        if tag == "B":
            actual["B", num].append((int(parts[2]),))
        elif tag == "S":
            actual["S", num].append((int(parts[2]), int(parts[3]), int(parts[4], 16)))
        elif tag == "R":
            actual["R", num].append((int(parts[2]), int(parts[3]), int(parts[4], 16)))
        elif tag == "W":
            actual["W", num].append((int(parts[2]), int(parts[3]), int(parts[4], 16),
                                     int(parts[5], 16), int(parts[6], 16)))

    for key in sorted(expected.keys() | actual.keys()):
        tag, tx = key
        if tag == "S":
            exp_rows = expected[key]
            got_rows = actual[key]
            assert len(exp_rows) == len(got_rows), (work.name, cmd_lines[tx], exp_rows, got_rows)
            for (ek, eresp, lo_b, hi_b, eval_), (gk, gresp, gval) in zip(exp_rows, got_rows):
                assert ek == gk and eresp == gresp, (work.name, cmd_lines[tx], (ek, eresp), (gk, gresp))
                if eresp == 0:
                    mask = ((1 << (8 * (hi_b - lo_b))) - 1) << (8 * lo_b)
                    assert (gval & mask) == (eval_ & mask), (
                        f"{work.name} {cmd_lines[tx]} beat {ek}: got=0x{gval & mask:x} want=0x{eval_ & mask:x}"
                    )
        elif tag == "B":
            assert actual[key] == expected[key], (work.name, cmd_lines[tx], actual[key], expected[key])
        elif tag == "W":
            if narrow_tx[tx]:
                # Narrow modifiable writes may merge within a wide word; verify target word set.
                a_words = {(ti_, fl_, la_ & ~(sb - 1)) for ti_, fl_, la_, _, _ in actual[key]}
                b_words = {(ti_, fl_, la_ & ~(sb - 1)) for ti_, fl_, la_, _, _ in expected[key]}
                assert a_words == b_words, (work.name, cmd_lines[tx], a_words, b_words)
            else:
                def norm_w(rows):
                    out_r = []
                    for ti_, fl_, la_, st_, wd_ in rows:
                        m = 0
                        for bi in range(sb):
                            if (st_ >> bi) & 1:
                                m |= 0xFF << (8 * bi)
                        out_r.append((ti_, fl_, la_ & ~(sb - 1), st_, wd_ & m))
                    return out_r
                a, b = norm_w(actual[key]), norm_w(expected[key])
                assert (a == b if ordered[tx] else Counter(a) == Counter(b)), (
                    work.name, cmd_lines[tx], a, b
                )
        elif tag == "R":
            a = [(ti_, fl_, la_ & ~(sb - 1)) for ti_, fl_, la_ in actual[key]]
            b = [(ti_, fl_, la_ & ~(sb - 1)) for ti_, fl_, la_ in expected[key]]
            if narrow_tx[tx]:
                assert set(a) == set(b), (work.name, cmd_lines[tx], a, b)
            else:
                assert (a == b if ordered[tx] else Counter(a) == Counter(b)), (
                    work.name, cmd_lines[tx], a, b
                )
    return len(cmd_lines), beats


# ---------------------------------------------------------------------------
# Group 1: slot_direct (max_outstanding > 1) and multi-slot (!slot_direct)
# ---------------------------------------------------------------------------

def same_id_ordering_sv(init_name, slow_target, fast_target, addr_slow, addr_fast, dw, iw):
    """Issue back-to-back same-ID reads (slow stripe then fast target) and assert strict AXI order,
    then issue two back-to-back same-ID reads to the same stripe member and assert no false stall.
    """
    sz = (dw // 8).bit_length() - 1
    return f"""
  // Phase A: same-ID ordering (slow stripe member vs fast target)
  begin : phase_same_id
    integer r_cnt, ar_s1, ar_s2, c_r0, c_r1;
    reg [{dw - 1}:0] got0, got1;
    reg [{dw - 1}:0] exp_slow, exp_fast;
    {slow_target}_delay_cfg = 24;
    {fast_target}_delay_cfg = 1;
    bp_on = 0;
    // Write known distinct words first so read data identifies each target unambiguously.
    do_write_{init_name}(9001, 32'h{addr_slow:08x}, 0, {sz}, 1, 0, {iw}'d0, {dw // 8}'h{(1 << (dw // 8)) - 1:x});
    do_write_{init_name}(9002, 32'h{addr_fast:08x}, 0, {sz}, 1, 0, {iw}'d0, {dw // 8}'h{(1 << (dw // 8)) - 1:x});
    exp_slow = gen_payload_{dw // 8}(9001, 0);
    exp_fast = gen_payload_{dw // 8}(9002, 0);
    repeat (4) @(negedge clk_main);
    r_cnt = 0; got0 = 0; got1 = 0; c_r0 = -1; c_r1 = -1;
    nl_i_{init_name}_rready = 1;
    // Issue AR #1 (ID=0 -> slow stripe)
    @(negedge clk_main);
    nl_i_{init_name}_arvalid = 1; nl_i_{init_name}_arid = {iw}'d0;
    nl_i_{init_name}_araddr = 32'h{addr_slow:08x}; nl_i_{init_name}_arlen = 0;
    nl_i_{init_name}_arsize = {sz}; nl_i_{init_name}_arburst = 1;
    nl_i_{init_name}_arcache = 4'b0011; nl_i_{init_name}_arprot = 0;
    @(posedge clk_main);
    while (!nl_i_{init_name}_arready) @(posedge clk_main);
    // Immediately present AR #2 (same ID=0 -> fast target) while collecting R
    @(negedge clk_main);
    nl_i_{init_name}_araddr = 32'h{addr_fast:08x};
    begin : wait_second_ar
      integer guard;
      guard = 0;
      while (guard < 80) begin
        @(posedge clk_main);
        if (nl_i_{init_name}_rvalid && nl_i_{init_name}_rready) begin
          if (r_cnt == 0) begin got0 = nl_i_{init_name}_rdata; c_r0 = cyc; end
          else if (r_cnt == 1) begin got1 = nl_i_{init_name}_rdata; c_r1 = cyc; end
          r_cnt = r_cnt + 1;
        end
        if (nl_i_{init_name}_arvalid && nl_i_{init_name}_arready) begin
          @(negedge clk_main);
          nl_i_{init_name}_arvalid = 0;
          guard = 1000;
        end else begin
          guard = guard + 1;
        end
      end
    end
    if (nl_i_{init_name}_arvalid) begin
      $display("CHECK_FAIL: second same-ID AR never accepted");
      $finish(1);
    end
    begin : drain_r
      integer guard;
      guard = 0;
      while (r_cnt < 2 && guard < 120) begin
        @(posedge clk_main);
        if (nl_i_{init_name}_rvalid && nl_i_{init_name}_rready) begin
          if (r_cnt == 0) begin got0 = nl_i_{init_name}_rdata; c_r0 = cyc; end
          else if (r_cnt == 1) begin got1 = nl_i_{init_name}_rdata; c_r1 = cyc; end
          r_cnt = r_cnt + 1;
        end
        guard = guard + 1;
      end
    end
    if (r_cnt !== 2 || got0 !== exp_slow || got1 !== exp_fast) begin
      $display("CHECK_FAIL: same-ID out-of-order r_cnt=%0d got0=%h exp_slow=%h got1=%h exp_fast=%h",
               r_cnt, got0, exp_slow, got1, exp_fast);
      $finish(1);
    end

    // Phase B: two back-to-back same-ID reads to the SAME stripe member must accept both ARs
    // before the first slow response arrives (no false stall).
    r_cnt = 0; ar_s1 = -1; ar_s2 = -1;
    @(negedge clk_main);
    nl_i_{init_name}_arvalid = 1; nl_i_{init_name}_arid = {iw}'d1;
    nl_i_{init_name}_araddr = 32'h{addr_slow:08x}; nl_i_{init_name}_arlen = 0;
    nl_i_{init_name}_arsize = {sz}; nl_i_{init_name}_arburst = 1;
    @(posedge clk_main);
    while (!nl_i_{init_name}_arready) @(posedge clk_main);
    ar_s1 = cyc;
    @(negedge clk_main);
    nl_i_{init_name}_araddr = 32'h{addr_slow + (dw // 8):08x};
    @(posedge clk_main);
    while (!nl_i_{init_name}_arready) @(posedge clk_main);
    ar_s2 = cyc;
    @(negedge clk_main);
    nl_i_{init_name}_arvalid = 0;
    if (ar_s2 - ar_s1 >= 15) begin
      $display("CHECK_FAIL: false stall on same-dest same-ID reads delta=%0d", ar_s2 - ar_s1);
      $finish(1);
    end
    begin : drain_r2
      integer guard;
      guard = 0;
      while (r_cnt < 2 && guard < 120) begin
        @(posedge clk_main);
        if (nl_i_{init_name}_rvalid && nl_i_{init_name}_rready) r_cnt = r_cnt + 1;
        guard = guard + 1;
      end
    end
    if (r_cnt !== 2) begin
      $display("CHECK_FAIL: Phase B incomplete r_cnt=%0d", r_cnt);
      $finish(1);
    end
    {slow_target}_delay_cfg = 2;
    {fast_target}_delay_cfg = 1;
    bp_on = 1;
    // Restore original init values at the two addresses by re-writing deterministic vectors next.
  end
"""


def run_group_slot_direct(cli, parent):
    stats = []

    # 1. Pure 4 KiB stripe, max_outstanding=4 (slot_direct, 2 members, 32-bit)
    cfg1a = base_cfg(
        "pure4k_slotdirect",
        [axi_port("m0", dw=32, iw=4, lw=8, max_outstanding=4)],
        [axi_port("t0", dw=32, aw=28, iw=6, lw=8, attributes="amba"),
         axi_port("t1", dw=32, aw=28, iw=6, lw=8, attributes="amba")],
        [dict(name="s4k", base="0x10000000", size="0x20000", stripe_bytes=4096,
              members=[dict(target="t0", local_address="0x0"),
                       dict(target="t1", local_address="0x0")])],
    )
    w = parent / "pure4k_slotdirect"
    mod, rtl, _ = generate_design(cli, w, cfg1a)
    assert "reg [63:0]" not in rtl.read_text(encoding="utf-8"), "64-bit underflow dest reg present"
    vecs = []
    for addr in (0x10000000, 0x10000FF0, 0x10001000, 0x10002FF0, 0x1001FFE0, 0x20000000):
        for wr in (1, 0):
            vecs.append((addr, 4, 4, 1, wr, (addr >> 12) & 3, 0xF))
            vecs.append((addr, 4, 4, 2, wr, 2, 0xF))
    b, bt = run_vector_verification(
        w, cfg1a, mod, rtl, "m0", vecs,
        extra_sv=same_id_ordering_sv("m0", "t0", "t1", 0x10000000, 0x10001000, 32, 4),
    )
    stats.append(("pure4k_slotdirect", b, bt))

    # 2. 1 ordinary target + 2-way 4 KiB stripe (slot_direct, single_dest must be false)
    cfg1b = base_cfg(
        "oneord_4k_slotdirect",
        [axi_port("m0", dw=32, iw=4, lw=8, max_outstanding=4)],
        [axi_port("t_ord", dw=32, aw=28, iw=6, lw=8, attributes="amba",
                  mappings=[dict(base="0x00000000", size="0x10000")]),
         axi_port("t_s0", dw=32, aw=28, iw=6, lw=8, attributes="amba"),
         axi_port("t_s1", dw=32, aw=28, iw=6, lw=8, attributes="amba")],
        [dict(name="s4k", base="0x10000000", size="0x20000", stripe_bytes=4096,
              members=[dict(target="t_s0", local_address="0x0"),
                       dict(target="t_s1", local_address="0x0")])],
    )
    w = parent / "oneord_4k_slotdirect"
    mod, rtl, _ = generate_design(cli, w, cfg1b)
    vecs = [(a, 4, 4, br, wr, (a >> 12) & 3, 0xF)
            for a in (0x00000010, 0x10000010, 0x10001010, 0x10002010, 0x20000000)
            for br in (1, 2) for wr in (1, 0)]
    b, bt = run_vector_verification(
        w, cfg1b, mod, rtl, "m0", vecs,
        extra_sv=same_id_ordering_sv("m0", "t_s0", "t_ord", 0x10000000, 0x00000000, 32, 4),
    )
    stats.append(("oneord_4k_slotdirect", b, bt))

    # 3. 2 ordinary targets + 2-way 4 KiB stripe (net_dest_bits must be 2, not 1)
    cfg1c = base_cfg(
        "twoord_4k_slotdirect",
        [axi_port("m0", dw=32, iw=4, lw=8, max_outstanding=4)],
        [axi_port("t_ord0", dw=32, aw=28, iw=6, lw=8, attributes="amba",
                  mappings=[dict(base="0x00000000", size="0x10000")]),
         axi_port("t_ord1", dw=32, aw=28, iw=6, lw=8, attributes="amba",
                  mappings=[dict(base="0x00010000", size="0x10000")]),
         axi_port("t_s0", dw=32, aw=28, iw=6, lw=8, attributes="amba"),
         axi_port("t_s1", dw=32, aw=28, iw=6, lw=8, attributes="amba")],
        [dict(name="s4k", base="0x10000000", size="0x20000", stripe_bytes=4096,
              members=[dict(target="t_s0", local_address="0x0"),
                       dict(target="t_s1", local_address="0x0")])],
    )
    w = parent / "twoord_4k_slotdirect"
    mod, rtl, _ = generate_design(cli, w, cfg1c)
    vecs = [(a, 4, 4, 1, wr, 0, 0xF)
            for a in (0x00000020, 0x00010020, 0x10000020, 0x10001020, 0x10003020)
            for wr in (1, 0)]
    b, bt = run_vector_verification(
        w, cfg1c, mod, rtl, "m0", vecs,
        extra_sv=same_id_ordering_sv("m0", "t_s0", "t_ord0", 0x10000000, 0x00000000, 32, 4),
    )
    stats.append(("twoord_4k_slotdirect", b, bt))

    # 4. 8-member 8 KiB page stripe, 64-bit, slot_direct
    cfg8 = base_cfg(
        "page8_8k_slotdirect",
        [axi_port("m0", dw=64, iw=4, lw=8, max_outstanding=4)],
        [axi_port(f"t{i}", dw=64, aw=28, iw=6, lw=8, attributes="amba") for i in range(8)],
        [dict(name="s8k", base="0x80000000", size="0x20000", stripe_bytes=8192,
              members=[dict(target=f"t{i}", local_address=hex(i * 0x2000)) for i in range(8)])],
    )
    w = parent / "page8_8k_slotdirect"
    mod, rtl, _ = generate_design(cli, w, cfg8)
    vecs = []
    for i in range(8):
        for wr in (1, 0):
            vecs.append((0x80000000 + i * 8192 + 0x10, 4, 8, 1, wr, i & 7, 0xFF))
            vecs.append((0x80010000 + i * 8192 + 0x1F00, 4, 8, 2, wr, (i + 3) & 7, 0xFF))
    b, bt = run_vector_verification(
        w, cfg8, mod, rtl, "m0", vecs,
        extra_sv=same_id_ordering_sv("m0", "t0", "t7", 0x80000000, 0x8000E000, 64, 4),
    )
    stats.append(("page8_8k_slotdirect", b, bt))

    # 5. Multi-slot (!slot_direct because crossing subpage stripe_bytes=64), 4 members + 1 ordinary
    cfg_ms = base_cfg(
        "multislot_sub64_4way",
        [axi_port("m0", dw=64, iw=4, lw=8, max_outstanding=4)],
        [axi_port("ord", dw=64, aw=28, iw=6, lw=8, attributes="amba",
                  mappings=[dict(base="0x00000000", size="0x2000")])]
        + [axi_port(f"m{i}", dw=64, aw=28, iw=6, lw=8, attributes="amba") for i in range(4)],
        [dict(name="sub64", base="0x80000000", size="0x4000", stripe_bytes=64,
              members=[dict(target=f"m{i}", local_address="0x0") for i in range(4)])],
    )
    w = parent / "multislot_sub64_4way"
    mod, rtl, _ = generate_design(cli, w, cfg_ms)
    vecs = []
    for addr, cnt, br in (
        (0x00000000, 4, 1),
        (0x80000020, 16, 1),   # crosses m0 -> m1 -> m2
        (0x800000E0, 16, 1),   # crosses m3 -> m0 (row 1) -> m1
        (0x80000030, 16, 2),   # WRAP 128 B across m0 <-> m1
        (0x80000070, 8, 2),    # WRAP 64 B inside m1
        (0x80000100, 4, 0),    # FIXED on m0 row 1
    ):
        for wr in (1, 0):
            vecs.append((addr, cnt, 8, br, wr, (addr >> 4) & 7, 0xFF))
    b, bt = run_vector_verification(w, cfg_ms, mod, rtl, "m0", vecs)
    stats.append(("multislot_sub64_4way", b, bt))

    # 6. Multi-slot (!slot_direct because id_table_entries=2 < max_outstanding=4) on 4 KiB stripe
    cfg_idtab = base_cfg(
        "multislot_idtable_4k",
        [axi_port("m0", dw=32, iw=4, lw=8, max_outstanding=4, id_table_entries=2)],
        [axi_port("t0", dw=32, aw=28, iw=6, lw=8, attributes="amba"),
         axi_port("t1", dw=32, aw=28, iw=6, lw=8, attributes="amba")],
        [dict(name="s4k", base="0x10000000", size="0x10000", stripe_bytes=4096,
              members=[dict(target="t0", local_address="0x0"),
                       dict(target="t1", local_address="0x0")])],
    )
    w = parent / "multislot_idtable_4k"
    mod, rtl, _ = generate_design(cli, w, cfg_idtab)
    vecs = [(0x10000000 + i * 4096 + 0x20, 4, 4, 1, wr, i & 7, 0xF)
            for i in range(4) for wr in (1, 0)]
    b, bt = run_vector_verification(w, cfg_idtab, mod, rtl, "m0", vecs)
    stats.append(("multislot_idtable_4k", b, bt))

    return stats


# ---------------------------------------------------------------------------
# Group 2: Multi-flow targets, multi-response paths, and excluded flow pairs
# ---------------------------------------------------------------------------

def flow_latency_check_sv(init_name, target_name, addr_f0, addr_f1, min_delta):
    """Verify target ARID bit 0 matches flow and response path 1 is at least min_delta cycles slower."""
    return f"""
  begin : phase_flow_latency
    integer t0_send, t0_recv, t1_send, t1_recv, lat0, lat1;
    reg [3:0] id0, id1;
    bp_on = 0;
    {target_name}_delay_cfg = 0;
    // Flow 0 read
    {target_name}_last_r_send_cyc = -1;
    do_read_{init_name}(8001, 32'h{addr_f0:08x}, 0, 2, 1, 0, 0);
    t0_recv = cyc; t0_send = {target_name}_last_r_send_cyc; id0 = {target_name}_last_ar_id;
    lat0 = t0_recv - t0_send;
    // Flow 1 read
    {target_name}_last_r_send_cyc = -1;
    do_read_{init_name}(8002, 32'h{addr_f1:08x}, 0, 2, 1, 0, 0);
    t1_recv = cyc; t1_send = {target_name}_last_r_send_cyc; id1 = {target_name}_last_ar_id;
    lat1 = t1_recv - t1_send;
    if (id0[0] !== 1'b0 || id1[0] !== 1'b1 || (lat1 - lat0) < {min_delta}) begin
      $display("CHECK_FAIL: flow latency/id mismatch id0=%0d id1=%0d lat0=%0d lat1=%0d delta=%0d",
               id0, id1, lat0, lat1, lat1 - lat0);
      $finish(1);
    end
    {target_name}_delay_cfg = 1;
    bp_on = 1;
  end
"""


def run_group_multiflow(cli, parent):
    stats = []

    def two_path_topo(pipe_count):
        pipes = [dict(slice="forward") for _ in range(pipe_count)]
        return dict(
            request=dict(
                nodes=[dict(name=n) for n in ("qa", "qb", "qc", "qd")],
                links=[dict(from_="qa", to="qb"), dict(from_="qa", to="qc"),
                       dict(from_="qb", to="qd"), dict(from_="qc", to="qd")],
                entries=[dict(endpoint="i0", node="qa")],
                exits=[dict(endpoint="t0", node="qd")],
            ),
            response=dict(
                nodes=[dict(name=n) for n in ("ra", "rb", "rc", "rd")],
                links=[
                    dict(from_="ra", to="rb"),
                    dict(from_="ra", to="rc", stages=[dict(side="sender", pipes=pipes)]),
                    dict(from_="rb", to="rd"),
                    dict(from_="rc", to="rd"),
                ],
                entries=[dict(endpoint="t0", node="ra")],
                exits=[dict(endpoint="i0", node="rd")],
            ),
            routes=[
                dict(initiator="i0", target="t0", target_path=0,
                     request=["qa", "qb", "qd"], response=["ra", "rb", "rd"]),
                dict(initiator="i0", target="t0", target_path=1,
                     request=["qa", "qc", "qd"], response=["ra", "rc", "rd"]),
            ],
        )

    def fix_from(obj):
        if isinstance(obj, dict):
            return {("from" if k == "from_" else k): fix_from(v) for k, v in obj.items()}
        if isinstance(obj, list):
            return [fix_from(v) for v in obj]
        return obj

    # 1. Pure-stripe 2-flow target + 2 explicit request/response routes (formerly crashed)
    cfg2a = base_cfg(
        "multiflow_pure_stripe",
        [axi_port("i0", dw=32, iw=2, lw=8, max_outstanding=4)],
        [axi_port("t0", dw=32, aw=28, iw=4, lw=8, attributes="amba", flows=2)],
        [dict(name="sf", base="0x10000000", size="0x10000", stripe_bytes=256,
              members=[dict(target="t0", flow=0, local_address="0x0"),
                       dict(target="t0", flow=1, local_address="0x8000")])],
        topology=fix_from(two_path_topo(5)),
    )
    w = parent / "multiflow_pure_stripe"
    mod, rtl, _ = generate_design(cli, w, cfg2a)
    vecs = [
        (0x10000000, 4, 4, 1, 1, 0, 0xF), (0x10000000, 4, 4, 1, 0, 0, 0xF),
        (0x10000100, 4, 4, 1, 1, 1, 0xF), (0x10000100, 4, 4, 1, 0, 1, 0xF),
        (0x100000F0, 8, 4, 1, 1, 2, 0xF), (0x100000F0, 8, 4, 1, 0, 2, 0xF),  # crosses flow 0 -> flow 1
        (0x100001F0, 8, 4, 1, 1, 3, 0xF), (0x100001F0, 8, 4, 1, 0, 3, 0xF),  # crosses flow 1 -> flow 0
        (0x100000F0, 8, 4, 2, 1, 0, 0xF), (0x100000F0, 8, 4, 2, 0, 0, 0xF),  # WRAP inside flow 0
        (0x100001E0, 16, 4, 2, 1, 1, 0xF), (0x100001E0, 16, 4, 2, 0, 1, 0xF),  # WRAP across flow 0/1
    ]
    b, bt = run_vector_verification(
        w, cfg2a, mod, rtl, "i0", vecs,
        extra_sv=flow_latency_check_sv("i0", "t0", 0x10000000, 0x10000100, 5),
    )
    stats.append(("multiflow_pure_stripe", b, bt))

    # 2. Mixed ordinary flow 0 + striped flow 0 & flow 1 on t0 (formerly misrouted flow 1 response)
    cfg2b = base_cfg(
        "multiflow_mixed_stripe",
        [axi_port("i0", dw=32, iw=2, lw=8, max_outstanding=4)],
        [axi_port("t0", dw=32, aw=28, iw=4, lw=8, attributes="amba", flows=2,
                  mappings=[dict(base="0x00000000", size="0x10000", flow=0, local_address="0x0")])],
        [dict(name="sf", base="0x10000000", size="0x10000", stripe_bytes=256,
              members=[dict(target="t0", flow=0, local_address="0x10000"),
                       dict(target="t0", flow=1, local_address="0x20000")])],
        topology=fix_from(two_path_topo(5)),
    )
    w = parent / "multiflow_mixed_stripe"
    mod, rtl, _ = generate_design(cli, w, cfg2b)
    vecs = [
        (0x00000020, 4, 4, 1, 1, 0, 0xF), (0x00000020, 4, 4, 1, 0, 0, 0xF),
        (0x10000000, 4, 4, 1, 1, 1, 0xF), (0x10000000, 4, 4, 1, 0, 1, 0xF),
        (0x10000100, 4, 4, 1, 1, 2, 0xF), (0x10000100, 4, 4, 1, 0, 2, 0xF),
        (0x100000F0, 8, 4, 1, 1, 3, 0xF), (0x100000F0, 8, 4, 1, 0, 3, 0xF),
    ]
    b, bt = run_vector_verification(
        w, cfg2b, mod, rtl, "i0", vecs,
        extra_sv=flow_latency_check_sv("i0", "t0", 0x10000000, 0x10000100, 5),
    )
    stats.append(("multiflow_mixed_stripe", b, bt))

    # 3. 4-member partial-page stripe across 2 multi-flow targets + excluded flow pairs (route_classes)
    topo_ex = fix_from(dict(
        request=dict(
            nodes=[dict(name=n) for n in ("qa", "qb", "qc", "qd")],
            links=[dict(from_="qa", to="qb"), dict(from_="qa", to="qc"),
                   dict(from_="qb", to="qd"), dict(from_="qc", to="qd")],
            entries=[dict(endpoint="i0", node="qa")],
            exits=[dict(endpoint="t0", node="qd"), dict(endpoint="t1", node="qd")],
        ),
        response=dict(
            nodes=[dict(name=n) for n in ("ra", "rb", "rc", "rd")],
            links=[
                dict(from_="ra", to="rb"),
                dict(from_="ra", to="rc", stages=[dict(side="sender", pipes=[dict(slice="forward")] * 4)]),
                dict(from_="rb", to="rd"),
                dict(from_="rc", to="rd"),
            ],
            entries=[dict(endpoint="t0", node="ra"), dict(endpoint="t1", node="ra")],
            exits=[dict(endpoint="i0", node="rd")],
        ),
        routes=[
            dict(initiator="i0", source_path=0, target="t0", target_path=0,
                 request=["qa", "qb", "qd"], response=["ra", "rb", "rd"]),
            dict(initiator="i0", source_path=0, target="t0", target_path=1,
                 request=["qa", "qc", "qd"], response=["ra", "rc", "rd"]),
            dict(initiator="i0", source_path=0, target="t1", target_path=0,
                 request=["qa", "qb", "qd"], response=["ra", "rb", "rd"]),
            dict(initiator="i0", source_path=0, target="t1", target_path=1,
                 request=["qa", "qc", "qd"], response=["ra", "rc", "rd"]),
            dict(initiator="i0", source_path=0, target="t1", target_path=2,
                 request=["qa", "qb", "qd"], response=["ra", "rb", "rd"]),
            dict(initiator="i0", source_path=1, target="t1", target_path=2,
                 request=["qa", "qc", "qd"], response=["ra", "rc", "rd"]),
        ],
    ))
    cfg2c = base_cfg(
        "multiflow_4way_excluded",
        [axi_port("i0", dw=32, iw=2, lw=8, max_outstanding=4,
                  route_classes=["all_mem", "ord_only"], default_class="all_mem",
                  id_ranges=[dict(first=2, last=3, **{"class": "ord_only"})])],
        [axi_port("t0", dw=32, aw=28, iw=5, lw=8, attributes="amba", flows=2),
         axi_port("t1", dw=32, aw=28, iw=5, lw=8, attributes="amba", flows=3,
                  mappings=[dict(base="0x00000000", size="0x1000", flow=2, local_address="0x0")])],
        [dict(name="sp4", base="0x80001000", size="0x1200", stripe_bytes=128,
              members=[dict(target="t0", flow=0, local_address="0x0"),
                       dict(target="t0", flow=1, local_address="0x1000"),
                       dict(target="t1", flow=0, local_address="0x2000"),
                       dict(target="t1", flow=1, local_address="0x3000")])],
        connectivity=dict(i0=[
            dict(source_path=0, target="t0", target_path=0),
            dict(source_path=0, target="t0", target_path=1),
            dict(source_path=0, target="t1", target_path=0),
            dict(source_path=0, target="t1", target_path=1),
            dict(source_path=0, target="t1", target_path=2),
            dict(source_path=1, target="t1", target_path=2),
        ]),
        topology=topo_ex,
    )
    w = parent / "multiflow_4way_excluded"
    mod, rtl, _ = generate_design(cli, w, cfg2c)
    # Extra SV checks excluded class 1 (id=2,3) hitting stripe returns DECERR with 0 target accesses
    excl_class_sv = """
  begin : phase_excluded_flow_pairs
    integer aw0_b, ar0_b, aw1_b, ar1_b;
    // Class 1 (id=2) CAN reach ordinary t1 flow 2 at 0x00000040
    do_write_i0(7001, 32'h00000040, 0, 2, 1, 0, 2'd2, 4'hF);
    if (i0_bresp !== 2'b00) begin $display("CHECK_FAIL: class1 ord write resp=%0d", i0_bresp); $finish(1); end
    do_read_i0(7002, 32'h00000040, 0, 2, 1, 0, 2'd3);
    if (i0_rresp[0] !== 2'b00 || i0_rbuf[0] !== gen_payload_4(7001, 0)) begin
      $display("CHECK_FAIL: class1 ord read mismatch"); $finish(1);
    end
    // Class 1 (id=2,3) MUST get DECERR on all 4 stripe members with ZERO bus accesses!
    aw0_b = t0_aw_cnt; ar0_b = t0_ar_cnt; aw1_b = t1_aw_cnt; ar1_b = t1_ar_cnt;
    do_write_i0(7003, 32'h80001000, 0, 2, 1, 0, 2'd2, 4'hF);
    if (i0_bresp !== 2'b11) begin $display("CHECK_FAIL: class1 stripe m0 write resp=%0d", i0_bresp); $finish(1); end
    do_read_i0(7004, 32'h80001080, 0, 2, 1, 0, 2'd3);
    if (i0_rresp[0] !== 2'b11) begin $display("CHECK_FAIL: class1 stripe m1 read resp=%0d", i0_rresp[0]); $finish(1); end
    do_write_i0(7005, 32'h80001100, 0, 2, 1, 0, 2'd2, 4'hF);
    if (i0_bresp !== 2'b11) begin $display("CHECK_FAIL: class1 stripe m2 write resp=%0d", i0_bresp); $finish(1); end
    do_read_i0(7006, 32'h80001180, 0, 2, 1, 0, 2'd3);
    if (i0_rresp[0] !== 2'b11) begin $display("CHECK_FAIL: class1 stripe m3 read resp=%0d", i0_rresp[0]); $finish(1); end
    if (t0_aw_cnt !== aw0_b || t0_ar_cnt !== ar0_b || t1_aw_cnt !== aw1_b || t1_ar_cnt !== ar1_b) begin
      $display("CHECK_FAIL: excluded class1 accessed striped targets"); $finish(1);
    end
  end
"""
    vecs = [
        (0x00000010, 4, 4, 1, 1, 0, 0xF), (0x00000010, 4, 4, 1, 0, 0, 0xF),
        (0x80001000, 4, 4, 1, 1, 0, 0xF), (0x80001000, 4, 4, 1, 0, 0, 0xF),
        (0x80001070, 8, 4, 1, 1, 1, 0xF), (0x80001070, 8, 4, 1, 0, 1, 0xF),  # t0.f0 -> t0.f1
        (0x800010F0, 8, 4, 1, 1, 0, 0xF), (0x800010F0, 8, 4, 1, 0, 0, 0xF),  # t0.f1 -> t1.f0
        (0x80001170, 8, 4, 1, 1, 1, 0xF), (0x80001170, 8, 4, 1, 0, 1, 0xF),  # t1.f0 -> t1.f1
        (0x800021F0, 8, 4, 1, 1, 0, 0xF), (0x800021F0, 8, 4, 1, 0, 0, 0xF),  # partial last page -> gap
    ]
    b, bt = run_vector_verification(w, cfg2c, mod, rtl, "i0", vecs, extra_sv=excl_class_sv)
    stats.append(("multiflow_4way_excluded", b, bt))

    return stats


# ---------------------------------------------------------------------------
# Group 3: Error logging observation on striped targets
# ---------------------------------------------------------------------------

def csr_check_sv(map_data, csr_base, checks, init_name="m0", cfg_name="cfg"):
    """Emit SV that triggers errors and verifies APB CSR fields against map.json layout."""
    log = map_data["definition"]["error_logs"]["fault"]
    regs = map_data["definition"]["log_registers"]["csr"]
    fields = {f["name"]: f for f in regs["registers"]}
    bank = csr_base + int(regs.get("base", 0)) if "base" not in regs else csr_base
    # logger offset inside bank: map_data log_registers.csr.registers already gives offsets from bank start
    # Wait: check offset relative to register window base!
    # In log_region_bench.py, logger offset (default 0) is added to window base; fields['offset'] is from logger base.
    # For default logger ({}), offset is 0, so window base + field['offset'] is exact!
    def reg_addr(fname):
        return f"32'h{csr_base + fields[fname]['offset']:08x}"

    def field_slice(fname):
        f = fields[fname]
        return f"csr_val[{f['lsb']} +: {f['width']}]"

    clear_bit = 1 << fields["record_held"]["lsb"]
    lines = ["  begin : phase_errlog", "    reg [31:0] csr_val;"]
    for idx, (addr, wr, exp_resp, exp_target, exp_entry, exp_low_mask, exp_low_val) in enumerate(checks):
        tx_num = 6000 + idx
        if wr:
            lines.append(f"    do_write_{init_name}({tx_num}, 32'h{addr:08x}, 0, 2, 1, 0, 0, 4'hF);")
            lines.append(f"    if ({init_name}_bresp !== 2'd{exp_resp}) begin "
                         f'$display("CHECK_FAIL: errlog#{idx} bresp=%0d want={exp_resp}", {init_name}_bresp); $finish(1); end')
        else:
            lines.append(f"    do_read_{init_name}({tx_num}, 32'h{addr:08x}, 0, 2, 1, 0, 0);")
            lines.append(f"    if ({init_name}_rresp[0] !== 2'd{exp_resp}) begin "
                         f'$display("CHECK_FAIL: errlog#{idx} rresp=%0d want={exp_resp}", {init_name}_rresp[0]); $finish(1); end')
        lines.append("    repeat (24) @(negedge clk_main);")
        lines.append(f"    apb_read_{cfg_name}({reg_addr('record_held')}, csr_val);")
        lines.append(f"    if ({field_slice('record_held')} !== 1'b1) begin "
                     f'$display("CHECK_FAIL: errlog#{idx} record_held=0 csr=%h", csr_val); $finish(1); end')
        if "record_target" in fields and exp_target is not None:
            lines.append(f"    apb_read_{cfg_name}({reg_addr('record_target')}, csr_val);")
            lines.append(f"    if ({field_slice('record_target')} !== {exp_target}) begin "
                         f'$display("CHECK_FAIL: errlog#{idx} target=%0d want={exp_target}", {field_slice("record_target")}); $finish(1); end')
        if "record_entry" in fields and exp_entry is not None:
            lines.append(f"    apb_read_{cfg_name}({reg_addr('record_entry')}, csr_val);")
            lines.append(f"    if ({field_slice('record_entry')} !== {exp_entry}) begin "
                         f'$display("CHECK_FAIL: errlog#{idx} entry=%0d want={exp_entry}", {field_slice("record_entry")}); $finish(1); end')
        if "record_address_low" in fields and exp_low_mask:
            lines.append(f"    apb_read_{cfg_name}({reg_addr('record_address_low')}, csr_val);")
            lines.append(f"    if ((csr_val & 32'h{exp_low_mask:08x}) !== 32'h{exp_low_val:08x}) begin "
                         f'$display("CHECK_FAIL: errlog#{idx} addr_low=%h want=%h (mask %h)", csr_val, 32\'h{exp_low_val:08x}, 32\'h{exp_low_mask:08x}); $finish(1); end')
        # Clear record_held before next capture
        lines.append(f"    apb_write_{cfg_name}({reg_addr('record_held')}, 32'h{clear_bit:08x});")
        lines.append("    repeat (6) @(negedge clk_main);")
    lines.append("  end")
    return "\n".join(lines)


def run_group_errlog(cli, parent):
    stats = []

    # 1. Overlapping ordinary mappings plus striped region on observed target t0
    cfg3a = base_cfg(
        "errlog_overlap_stripe",
        [dict(name="cfg", clock_domain="main", protocol="apb4", data_width=32),
         axi_port("m0", dw=32, iw=2, lw=8, max_outstanding=2)],
        [axi_port("t0", dw=32, aw=32, iw=4, lw=8, attributes="amba",
                  mappings=[dict(base="0x00000000", size="0x20000"),
                            dict(base="0x00004000", size="0x1000", local_address="0x40000")]),
         axi_port("t1", dw=32, aw=32, iw=4, lw=8, attributes="amba")],
        [dict(name="dram", base="0x80000000", size="0x20000", stripe_bytes=256,
              members=[dict(target="t0", local_address="0x100000"),
                       dict(target="t1", local_address="0x0")])],
        connectivity=dict(cfg=["csr"], m0=["t0", "t1"]),
        error_logging=dict(
            registers=dict(name="csr", base="0x00100000", size="0x1000", clock_domain="main"),
            logs=[dict(name="fault", watch=["t0", "t1"], loggers=[dict()])],
        ),
    )
    w = parent / "errlog_overlap_stripe"
    mod, rtl, m = generate_design(cli, w, cfg3a)
    log = m["definition"]["error_logs"]["fault"]
    tvals = log["endpoint_values"]["target"]
    t0_idx, t1_idx = tvals["t0"], tvals["t1"]
    e_by_base_t0 = {e["base"]: e["entry"] for e in log["entries"]["t0"]}
    assert e_by_base_t0[0x00000000] == 0
    assert e_by_base_t0[0x00004000] == 1
    assert e_by_base_t0[0x80000000] == 2
    # Compact address-echo target model verifying all four logged entries and translated OKAY reads.
    ports3a = parse_ports(rtl, mod)
    decl3a, conn3a = port_decls_and_conns(rtl, mod)
    checks_3a = [
        (0x00000014, 0, 2, t0_idx, 0, 0xFF, 0x14),
        (0x00004028, 0, 2, t0_idx, 1, 0xFF, 0x28),
        (0x8000003C, 0, 2, t0_idx, 2, 0xFF, 0x3C),
        (0x80000144, 0, 2, t1_idx, 0, 0xFF, 0x44),
    ]
    tb3a = f"""`timescale 1ns/1ps
module tb;
{decl3a}
{mod} dut (
    {conn3a}
);
initial clk_main = 0;
always #5 clk_main = ~clk_main;
integer cyc, tx_id;
reg [31:0] t0_ar_addr, t1_ar_addr, t0_aw_addr, t1_aw_addr;
reg [3:0] t0_rid_q, t1_rid_q, t0_bid_q, t1_bid_q;
reg t0_rpend, t1_rpend, t0_bpend, t1_bpend, t0_aw_h, t1_aw_h;
reg err_mode;
{payload_func_sv(4)}
{apb_initiator_tasks("cfg")}
{axi_full_initiator_tasks("m0", ports3a, 32, 8)}
always @(posedge clk_main) begin
  if (!reset_n) begin
    cyc <= 0; t0_rpend <= 0; t1_rpend <= 0; t0_bpend <= 0; t1_bpend <= 0;
    t0_aw_h <= 0; t1_aw_h <= 0;
    nl_t_t0_arready <= 1; nl_t_t1_arready <= 1; nl_t_t0_awready <= 1; nl_t_t1_awready <= 1;
    nl_t_t0_wready <= 1; nl_t_t1_wready <= 1;
    nl_t_t0_rvalid <= 0; nl_t_t1_rvalid <= 0; nl_t_t0_bvalid <= 0; nl_t_t1_bvalid <= 0;
  end else begin
    cyc <= cyc + 1;
    if (nl_t_t0_arvalid && nl_t_t0_arready) begin t0_rpend <= 1; t0_rid_q <= nl_t_t0_arid; t0_ar_addr <= nl_t_t0_araddr; end
    if (nl_t_t0_rvalid && nl_t_t0_rready) begin nl_t_t0_rvalid <= 0; t0_rpend <= 0; end
    else if (t0_rpend && !nl_t_t0_rvalid) begin
      nl_t_t0_rvalid <= 1; nl_t_t0_rid <= t0_rid_q; nl_t_t0_rlast <= 1;
      nl_t_t0_rdata <= t0_ar_addr ^ 32'h5A5A0000; nl_t_t0_rresp <= err_mode ? 2'b10 : 2'b00;
    end
    if (nl_t_t1_arvalid && nl_t_t1_arready) begin t1_rpend <= 1; t1_rid_q <= nl_t_t1_arid; t1_ar_addr <= nl_t_t1_araddr; end
    if (nl_t_t1_rvalid && nl_t_t1_rready) begin nl_t_t1_rvalid <= 0; t1_rpend <= 0; end
    else if (t1_rpend && !nl_t_t1_rvalid) begin
      nl_t_t1_rvalid <= 1; nl_t_t1_rid <= t1_rid_q; nl_t_t1_rlast <= 1;
      nl_t_t1_rdata <= t1_ar_addr ^ 32'hA5A50000; nl_t_t1_rresp <= err_mode ? 2'b10 : 2'b00;
    end
    if (nl_t_t0_awvalid && nl_t_t0_awready) begin t0_aw_h <= 1; t0_bid_q <= nl_t_t0_awid; t0_aw_addr <= nl_t_t0_awaddr; end
    if (t0_aw_h && nl_t_t0_wvalid && nl_t_t0_wready && nl_t_t0_wlast) begin t0_aw_h <= 0; t0_bpend <= 1; end
    if (nl_t_t0_bvalid && nl_t_t0_bready) begin nl_t_t0_bvalid <= 0; t0_bpend <= 0; end
    else if (t0_bpend && !nl_t_t0_bvalid) begin nl_t_t0_bvalid <= 1; nl_t_t0_bid <= t0_bid_q; nl_t_t0_bresp <= err_mode ? 2'b10 : 2'b00; end
    if (nl_t_t1_awvalid && nl_t_t1_awready) begin t1_aw_h <= 1; t1_bid_q <= nl_t_t1_awid; t1_aw_addr <= nl_t_t1_awaddr; end
    if (t1_aw_h && nl_t_t1_wvalid && nl_t_t1_wready && nl_t_t1_wlast) begin t1_aw_h <= 0; t1_bpend <= 1; end
    if (nl_t_t1_bvalid && nl_t_t1_bready) begin nl_t_t1_bvalid <= 0; t1_bpend <= 0; end
    else if (t1_bpend && !nl_t_t1_bvalid) begin nl_t_t1_bvalid <= 1; nl_t_t1_bid <= t1_bid_q; nl_t_t1_bresp <= err_mode ? 2'b10 : 2'b00; end
  end
end
initial begin
{zero_input_inits(ports3a)}
  reset_n = 0; err_mode = 1; tx_id = 0;
  repeat (8) @(negedge clk_main);
  reset_n = 1;
  repeat (4) @(negedge clk_main);
{csr_check_sv(m, 0x00100000, checks_3a)}
  // Normal OKAY read address-translation verification across ord0, ord1, stripe t0, stripe t1
  err_mode = 0;
  do_read_m0(1, 32'h00000014, 0, 2, 1, 0, 0);
  if (m0_rresp[0] !== 0 || m0_rbuf[0] !== (32'h00000014 ^ 32'h5A5A0000)) begin $display("CHECK_FAIL: ord0"); $finish(1); end
  do_read_m0(2, 32'h00004028, 0, 2, 1, 0, 1);
  if (m0_rresp[0] !== 0 || m0_rbuf[0] !== (32'h00040028 ^ 32'h5A5A0000)) begin $display("CHECK_FAIL: ord1"); $finish(1); end
  do_read_m0(3, 32'h8000003C, 0, 2, 1, 0, 2);
  if (m0_rresp[0] !== 0 || m0_rbuf[0] !== (32'h0010003C ^ 32'h5A5A0000)) begin $display("CHECK_FAIL: stripe t0"); $finish(1); end
  do_read_m0(4, 32'h80000144, 0, 2, 1, 0, 3);
  if (m0_rresp[0] !== 0 || m0_rbuf[0] !== (32'h00000044 ^ 32'hA5A50000)) begin $display("CHECK_FAIL: stripe t1"); $finish(1); end
  $display("CHECK_PASS");
  $finish;
end
initial begin #50000000; $display("CHECK_FAIL: timeout"); $finish(1); end
endmodule
"""
    (w / "tb.sv").write_text(tb3a, encoding="utf-8")
    res = Simulation(w, "network.v", run_timeout=180).run()
    assert res.returncode == 0, f"errlog_overlap_stripe failed:\n{res.stdout[-2000:]}"
    stats.append(("errlog_overlap_stripe", 8, 8))

    # 2. Pure 2-member stripe watched by error log (automatic default target t0)
    cfg3b = base_cfg(
        "errlog_pure_stripe",
        [dict(name="cfg", clock_domain="main", protocol="apb4", data_width=32),
         axi_port("m0", dw=32, iw=2, lw=8, max_outstanding=2)],
        [axi_port("t0", dw=32, aw=28, iw=4, lw=8, attributes="amba"),
         axi_port("t1", dw=32, aw=28, iw=4, lw=8, attributes="amba")],
        [dict(name="dram", base="0x80000000", size="0x10000", stripe_bytes=256,
              members=[dict(target="t0", local_address="0x0"),
                       dict(target="t1", local_address="0x0")])],
        connectivity=dict(cfg=["csr"], m0=["t0", "t1"]),
        error_logging=dict(
            registers=dict(name="csr", base="0x00100000", size="0x1000", clock_domain="main"),
            logs=[dict(name="fault", watch=["t0", "t1"], loggers=[dict()])],
        ),
    )
    w = parent / "errlog_pure_stripe"
    mod, rtl, m = generate_design(cli, w, cfg3b)
    log = m["definition"]["error_logs"]["fault"]
    tvals = log["endpoint_values"]["target"]
    t0_idx, t1_idx = tvals["t0"], tvals["t1"]
    checks_3b = [
        (0x80000008, 0, 2, t0_idx, 0, 0xFF, 0x08),  # SLVERR on t0 (err_lo=0..16)
        (0x80000108, 0, 2, t1_idx, 0, 0xFF, 0x08),  # SLVERR on t1 (err_lo=0..16)
        (0x40000054, 0, 3, t0_idx, 0, 0xFF, 0x54),  # Decode miss routed to auto default t0
    ]
    extra_3b = csr_check_sv(m, 0x00100000, checks_3b)
    vecs = [(a, 4, 4, 1, wr, 0, 0xF)
            for a in (0x80000020, 0x80000120, 0x800002F8, 0x40000020)
            for wr in (1, 0)]
    b, bt = run_vector_verification(
        w, cfg3b, mod, rtl, "m0", vecs,
        extra_sv=extra_3b,
        init_extra_decls=apb_initiator_tasks("cfg"),
        target_overrides=dict(t0=dict(err_lo=0, err_hi=16), t1=dict(err_lo=0, err_hi=16)),
    )
    stats.append(("errlog_pure_stripe", b + len(checks_3b), bt + len(checks_3b)))

    # 3. 4-member partial-page stripe watched by error log (automatic default)
    cfg3c = base_cfg(
        "errlog_4way_subpage",
        [dict(name="cfg", clock_domain="main", protocol="apb4", data_width=32),
         axi_port("m0", dw=32, iw=2, lw=8, max_outstanding=2)],
        [axi_port(f"t{i}", dw=32, aw=28, iw=4, lw=8, attributes="amba") for i in range(4)],
        [dict(name="sub4", base="0x80001100", size="0x200", stripe_bytes=64,
              members=[dict(target=f"t{i}", local_address="0x0") for i in range(4)])],
        connectivity=dict(cfg=["csr"], m0=["t0", "t1", "t2", "t3"]),
        error_logging=dict(
            registers=dict(name="csr", base="0x00100000", size="0x1000", clock_domain="main"),
            logs=[dict(name="fault", watch=["t0", "t1", "t2", "t3"], loggers=[dict()])],
        ),
    )
    w = parent / "errlog_4way_subpage"
    mod, rtl, m = generate_design(cli, w, cfg3c)
    log = m["definition"]["error_logs"]["fault"]
    tvals = log["endpoint_values"]["target"]
    checks_3c = [
        (0x800011C8, 0, 2, tvals["t3"], 0, 0x3F, 0x08),  # member 3 SLVERR
        (0x80001024, 0, 3, tvals["t0"], 0, 0x3F, 0x24),  # partial-page gap miss -> auto default t0
    ]
    vecs = [(a, 4, 4, 1, wr, 0, 0xF)
            for a in (0x800010F8, 0x80001110, 0x80001150, 0x80001190, 0x800011D0, 0x800012F8)
            for wr in (1, 0)]
    b, bt = run_vector_verification(
        w, cfg3c, mod, rtl, "m0", vecs,
        extra_sv=csr_check_sv(m, 0x00100000, checks_3c),
        init_extra_decls=apb_initiator_tasks("cfg"),
        target_overrides=dict(t3=dict(err_lo=0, err_hi=16)),
    )
    stats.append(("errlog_4way_subpage", b + len(checks_3c), bt + len(checks_3c)))

    return stats


# ---------------------------------------------------------------------------
# Group 4: AXI4, AXI3, AXI4-Lite protocols (members & initiators)
# ---------------------------------------------------------------------------

def run_group_protocols(cli, parent):
    stats = []

    # 1. AXI3 initiator -> 4 AXI3 striped members (64 B subpage, WID check, max_outstanding=4)
    cfg_a3 = base_cfg(
        "axi3_4way_sub64",
        [axi_port("m0", proto="axi3", dw=64, iw=4, lw=4, max_outstanding=4)],
        [axi_port(f"t{i}", proto="axi3", dw=64, aw=28, iw=6, lw=4, attributes="amba") for i in range(4)],
        [dict(name="s3", base="0x80000000", size="0x4000", stripe_bytes=64,
              members=[dict(target=f"t{i}", local_address="0x0") for i in range(4)])],
    )
    w = parent / "axi3_4way_sub64"
    mod, rtl, _ = generate_design(cli, w, cfg_a3)
    vecs = [(a, cnt, 8, br, wr, (a >> 6) & 7, 0xFF)
            for a, cnt, br in ((0x80000000, 16, 1), (0x80000030, 8, 1), (0x800000E0, 8, 2),
                               (0x80000100, 4, 0), (0x80000070, 4, 2))
            for wr in (1, 0)]
    b, bt = run_vector_verification(w, cfg_a3, mod, rtl, "m0", vecs)
    stats.append(("axi3_4way_sub64", b, bt))

    # 2. AXI4 initiator -> 8 AXI3 members (4 KiB page stripe, slot_direct, 32-beat split into 16-beat AXI3)
    cfg_a4_a3 = base_cfg(
        "axi4_to_axi3_8way_page",
        [axi_port("m0", proto="axi4", dw=64, iw=4, lw=8, max_outstanding=4)],
        [axi_port(f"t{i}", proto="axi3", dw=64, aw=28, iw=6, lw=4, attributes="amba") for i in range(8)],
        [dict(name="s4k8", base="0x80000000", size="0x20000", stripe_bytes=4096,
              members=[dict(target=f"t{i}", local_address="0x0") for i in range(8)])],
    )
    w = parent / "axi4_to_axi3_8way_page"
    mod, rtl, _ = generate_design(cli, w, cfg_a4_a3)
    vecs = [(0x80000000 + i * 4096, 20 if i % 2 == 0 else 8, 8, 1, wr, i & 7, 0xFF)
            for i in range(8) for wr in (1, 0)]
    b, bt = run_vector_verification(w, cfg_a4_a3, mod, rtl, "m0", vecs)
    stats.append(("axi4_to_axi3_8way_page", b, bt))

    # 3. AXI4 initiator -> 2 multi-flow AXI4-Lite targets (flows=2 each -> 4 Lite port sets)
    cfg_lmf = base_cfg(
        "axi4_lite_multiflow_4way",
        [axi_port("m0", proto="axi4", dw=64, iw=4, lw=8, max_outstanding=4)],
        [axi_port("lt0", proto="axi4_lite", dw=64, aw=16, attributes="amba", flows=2),
         axi_port("lt1", proto="axi4_lite", dw=64, aw=16, attributes="amba", flows=2)],
        [dict(name="slmf", base="0x10000000", size="0x1000", stripe_bytes=64,
              members=[dict(target="lt0", flow=0, local_address="0x0"),
                       dict(target="lt0", flow=1, local_address="0x400"),
                       dict(target="lt1", flow=0, local_address="0x0"),
                       dict(target="lt1", flow=1, local_address="0x400")])],
    )
    w = parent / "axi4_lite_multiflow_4way"
    mod, rtl, _ = generate_design(cli, w, cfg_lmf)
    vecs = [(a, cnt, 8, br, wr, 0, 0xFF)
            for a, cnt, br in ((0x10000000, 12, 1), (0x10000070, 12, 1), (0x100000F0, 8, 2),
                               (0x10000120, 4, 2), (0x10000200, 16, 1))
            for wr in (1, 0)]
    b, bt = run_vector_verification(w, cfg_lmf, mod, rtl, "m0", vecs)
    stats.append(("axi4_lite_multiflow_4way", b, bt))

    # 4. slverr_only initiator mixed with AXI4-Lite striped and ordinary targets
    cfg4 = base_cfg(
        "slverr_only_lite_stripe",
        [axi_port("m0", dw=32, iw=2, lw=8, slverr_only=True),
         axi_port("m1", dw=32, iw=2, lw=8)],
        [axi_port("lt0", proto="axi4_lite", dw=32, aw=28, attributes="amba"),
         axi_port("lt1", proto="axi4_lite", dw=32, aw=28, attributes="amba"),
         axi_port("lt2", proto="axi4_lite", dw=32, aw=28, attributes="amba",
                  mappings=[dict(base="0x00000000", size="0x100")])],
        [dict(name="s_lite", base="0x10000000", size="0x10000", stripe_bytes=256,
              members=[dict(target="lt0", local_address="0x0"),
                       dict(target="lt1", local_address="0x0")])],
    )
    w = parent / "slverr_only_lite_stripe"
    mod, rtl, m = generate_design(cli, w, cfg4)
    sub_rem = (m["definition"]["contract"]["dedicated_dialects"]["address"]
               ["ordinary_mappings"]["subpage_remainder"])
    assert sub_rem.endswith("_SLVERR_at_slverr_only_initiators"), sub_rem
    ports4 = parse_ports(rtl, mod)
    m1_tasks = axi_full_initiator_tasks("m1", ports4, 32, 8)
    # Also test m1 returns DECERR (3) while m0 (slverr_only) returns SLVERR (2) on misses!
    m1_check_sv = """
  begin : phase_m1_check
    do_read_m1(5001, 32'h00000200, 0, 2, 1, 0, 0);
    if (m1_rresp[0] !== 2'b11) begin $display("CHECK_FAIL: m1 ord subpage miss resp=%0d", m1_rresp[0]); $finish(1); end
    do_read_m1(5002, 32'h20000000, 0, 2, 1, 0, 1);
    if (m1_rresp[0] !== 2'b11) begin $display("CHECK_FAIL: m1 unmapped miss resp=%0d", m1_rresp[0]); $finish(1); end
    do_write_m1(5003, 32'h10000100, 0, 2, 1, 0, 0, 4'hF);
    if (m1_bresp !== 2'b00) begin $display("CHECK_FAIL: m1 stripe write resp=%0d", m1_bresp); $finish(1); end
    do_read_m1(5004, 32'h10000100, 0, 2, 1, 0, 0);
    if (m1_rresp[0] !== 2'b00 || m1_rbuf[0] !== gen_payload_4(5003, 0)) begin
      $display("CHECK_FAIL: m1 stripe readback mismatch"); $finish(1);
    end
  end
"""
    vecs = [(a, 4, 4, 1, wr, 0, 0xF)
            for a in (0x00000010, 0x00000200, 0x10000000, 0x100000F8, 0x20000000)
            for wr in (1, 0)]
    b, bt = run_vector_verification(
        w, cfg4, mod, rtl, "m0", vecs,
        extra_sv=m1_check_sv, init_extra_decls=m1_tasks, slverr_only=True,
    )
    stats.append(("slverr_only_lite_stripe", b + 4, bt + 4))

    # 5. AXI4-Lite initiator -> 2 AXI4 striped members (partial-page 0x80001080, 0x200, 64 B)
    cfg_li = base_cfg(
        "lite_init_axi4_partial_stripe",
        [axi_port("m0", proto="axi4_lite", dw=32, max_outstanding=4)],
        [axi_port("t0", dw=32, aw=28, iw=4, lw=8, attributes="amba"),
         axi_port("t1", dw=32, aw=28, iw=4, lw=8, attributes="amba")],
        [dict(name="subl", base="0x80001080", size="0x200", stripe_bytes=64,
              members=[dict(target="t0", local_address="0x0"),
                       dict(target="t1", local_address="0x0")])],
    )
    w = parent / "lite_init_axi4_partial_stripe"
    mod, rtl, _ = generate_design(cli, w, cfg_li)
    vecs = [(a, 1, 4, 1, wr, 0, 0xF)
            for a in (0x80001040, 0x80001080, 0x800010BC, 0x800010C0, 0x80001100,
                      0x8000127C, 0x80001280)
            for wr in (1, 0)]
    b, bt = run_vector_verification(w, cfg_li, mod, rtl, "m0", vecs)
    stats.append(("lite_init_axi4_partial_stripe", b, bt))

    return stats


# ---------------------------------------------------------------------------
# Group 5: 64-byte and 128-byte wide words and width conversion
# ---------------------------------------------------------------------------

def run_group_wide_words(cli, parent):
    stats = []

    # 1. 64 B wide word (512-bit), 2x64 B stripe (full + narrow bursts, 0 wrap_start_words)
    cfg_w64 = base_cfg(
        "wide64_sub64_2way",
        [axi_port("m0", dw=512, iw=4, lw=8, max_outstanding=8)],
        [axi_port("t0", dw=512, aw=28, iw=6, lw=8, max_outstanding=8, attributes="amba"),
         axi_port("t1", dw=512, aw=28, iw=6, lw=8, max_outstanding=8, attributes="amba")],
        [dict(name="w64", base="0x80000000", size="0x4000", stripe_bytes=64,
              members=[dict(target="t0", local_address="0x0"),
                       dict(target="t1", local_address="0x0")])],
        transport=dict(transport_word_bytes=64),
    )
    w = parent / "wide64_sub64_2way"
    mod, rtl, _ = generate_design(cli, w, cfg_w64)
    full_s = (1 << 64) - 1
    vecs = []
    for a, cnt, sz, br in (
        (0x80000000, 4, 64, 1),   # t0 -> t1 -> t0 -> t1
        (0x80000040, 4, 64, 2),   # WRAP 256 B across t0/t1
        (0x80000080, 2, 64, 0),   # FIXED
        (0x80000000, 4, 16, 1),   # narrow 16 B inside t0
        (0x80000030, 4, 16, 1),   # narrow 16 B crossing t0 -> t1
        (0x80000060, 4, 32, 2),   # narrow 32 B WRAP across t0/t1
    ):
        for wr in (1, 0):
            vecs.append((a, cnt, sz, br, wr, (a >> 6) & 7, full_s))
    b, bt = run_vector_verification(w, cfg_w64, mod, rtl, "m0", vecs)
    stats.append(("wide64_sub64_2way", b, bt))

    # 2. 64 B wide word, 4x256 B partial-page stripe + wrap_start_words=2 on members
    cfg_w64p = base_cfg(
        "wide64_sub256_partial_wrap",
        [axi_port("m0", dw=512, iw=4, lw=8, max_outstanding=8)],
        [axi_port(f"t{i}", dw=512, aw=28, iw=6, lw=8, max_outstanding=8,
                  wrap_start_words=2, attributes="amba") for i in range(4)],
        [dict(name="w64p", base="0x80001000", size="0x1400", stripe_bytes=256,
              members=[dict(target=f"t{i}", local_address="0x0") for i in range(4)])],
        transport=dict(transport_word_bytes=64),
    )
    w = parent / "wide64_sub256_partial_wrap"
    mod, rtl, _ = generate_design(cli, w, cfg_w64p)
    vecs = []
    for a, cnt, sz, br in (
        (0x80001040, 4, 64, 2),   # unaligned 4-word WRAP inside 256 B stripe (t0)
        (0x800011C0, 4, 64, 2),   # unaligned 4-word WRAP inside 256 B stripe (t1)
        (0x800010C0, 8, 64, 2),   # 8-word WRAP crossing t0 <-> t1
        (0x80002380, 4, 64, 1),   # crossing partial last page end into gap
        (0x80001020, 4, 32, 2),   # narrow 32 B WRAP inside t0
    ):
        for wr in (1, 0):
            vecs.append((a, cnt, sz, br, wr, 0, full_s))
    b, bt = run_vector_verification(w, cfg_w64p, mod, rtl, "m0", vecs)
    stats.append(("wide64_sub256_partial_wrap", b, bt))

    # 3. 64 B wide word, 4x4096 B page stripe + 1 ordinary target (slot_direct)
    cfg_w64k = base_cfg(
        "wide64_page4k_slotdirect",
        [axi_port("m0", dw=512, iw=4, lw=8, max_outstanding=4)],
        [axi_port("t_ord", dw=512, aw=28, iw=6, lw=8, max_outstanding=4, attributes="amba",
                  mappings=[dict(base="0x00000000", size="0x10000")])]
        + [axi_port(f"t{i}", dw=512, aw=28, iw=6, lw=8, max_outstanding=4, attributes="amba")
           for i in range(4)],
        [dict(name="w64k", base="0x80000000", size="0x10000", stripe_bytes=4096,
              members=[dict(target=f"t{i}", local_address="0x0") for i in range(4)])],
        transport=dict(transport_word_bytes=64),
    )
    w = parent / "wide64_page4k_slotdirect"
    mod, rtl, _ = generate_design(cli, w, cfg_w64k)
    vecs = [(a, 4, 64, 1, wr, 0, full_s)
            for a in (0x00000000, 0x80000000, 0x80001000, 0x80002000, 0x80003000)
            for wr in (1, 0)]
    b, bt = run_vector_verification(
        w, cfg_w64k, mod, rtl, "m0", vecs,
        extra_sv=same_id_ordering_sv("m0", "t0", "t_ord", 0x80000000, 0x00000000, 512, 4),
    )
    stats.append(("wide64_page4k_slotdirect", b, bt))

    # 4. 128 B wide word (1024-bit), 2x128 B stripe (full + narrow)
    cfg_w128 = base_cfg(
        "wide128_sub128_2way",
        [axi_port("m0", dw=1024, iw=4, lw=8, max_outstanding=4)],
        [axi_port("t0", dw=1024, aw=28, iw=6, lw=8, max_outstanding=4, attributes="amba"),
         axi_port("t1", dw=1024, aw=28, iw=6, lw=8, max_outstanding=4, attributes="amba")],
        [dict(name="w128", base="0x80000000", size="0x4000", stripe_bytes=128,
              members=[dict(target="t0", local_address="0x0"),
                       dict(target="t1", local_address="0x0")])],
        transport=dict(transport_word_bytes=128),
    )
    w = parent / "wide128_sub128_2way"
    mod, rtl, _ = generate_design(cli, w, cfg_w128)
    full_128 = (1 << 128) - 1
    vecs = []
    for a, cnt, sz, br in (
        (0x80000000, 4, 128, 1),   # t0 -> t1 -> t0 -> t1
        (0x80000080, 4, 128, 2),   # WRAP 512 B across t0/t1
        (0x80000040, 4, 64, 1),    # narrow 64 B crossing t0 -> t1
        (0x80000000, 2, 128, 0),   # FIXED
    ):
        for wr in (1, 0):
            vecs.append((a, cnt, sz, br, wr, 0, full_128))
    b, bt = run_vector_verification(w, cfg_w128, mod, rtl, "m0", vecs)
    stats.append(("wide128_sub128_2way", b, bt))

    # 5. 128 B wide word, TWO striped regions (2x512 B subpage + 2x4096 B page)
    cfg_w128m = base_cfg(
        "wide128_two_regions",
        [axi_port("m0", dw=1024, iw=4, lw=8, max_outstanding=4)],
        [axi_port("t0", dw=1024, aw=28, iw=6, lw=8, max_outstanding=4, attributes="amba"),
         axi_port("t1", dw=1024, aw=28, iw=6, lw=8, max_outstanding=4, attributes="amba"),
         axi_port("t2", dw=1024, aw=28, iw=6, lw=8, max_outstanding=4, attributes="amba"),
         axi_port("t3", dw=1024, aw=28, iw=6, lw=8, max_outstanding=4, attributes="amba")],
        [dict(name="sub512", base="0x80000000", size="0x4000", stripe_bytes=512,
              members=[dict(target="t0", local_address="0x0"),
                       dict(target="t1", local_address="0x0")]),
         dict(name="page4k", base="0x90000000", size="0x8000", stripe_bytes=4096,
              members=[dict(target="t2", local_address="0x0"),
                       dict(target="t3", local_address="0x0")])],
        transport=dict(transport_word_bytes=128),
    )
    w = parent / "wide128_two_regions"
    mod, rtl, _ = generate_design(cli, w, cfg_w128m)
    vecs = [(a, cnt, 128, br, wr, 0, full_128)
            for a, cnt, br in ((0x80000080, 4, 2), (0x80000180, 4, 1),
                               (0x90000000, 4, 1), (0x90001000, 4, 2))
            for wr in (1, 0)]
    b, bt = run_vector_verification(w, cfg_w128m, mod, rtl, "m0", vecs)
    stats.append(("wide128_two_regions", b, bt))

    # 6. Width conversion: 64 B (512-bit) initiator -> 2x256 B narrow 32 B (256-bit) striped targets
    cfg_wc = base_cfg(
        "wide64_to_narrow32_stripe",
        [axi_port("m0", dw=512, iw=4, lw=8, max_outstanding=4)],
        [axi_port("t0", dw=256, aw=28, iw=6, lw=8, max_outstanding=4, attributes="amba"),
         axi_port("t1", dw=256, aw=28, iw=6, lw=8, max_outstanding=4, attributes="amba")],
        [dict(name="wc", base="0x80000000", size="0x4000", stripe_bytes=256,
              members=[dict(target="t0", local_address="0x0"),
                       dict(target="t1", local_address="0x0")])],
        transport=dict(transport_word_bytes=64),
    )
    w = parent / "wide64_to_narrow32_stripe"
    mod, rtl, _ = generate_design(cli, w, cfg_wc)
    vecs = [(a, cnt, sz, br, wr, 0, full_s)
            for a, cnt, sz, br in ((0x80000000, 4, 64, 1), (0x800000C0, 4, 64, 1),
                                   (0x80000040, 4, 64, 2), (0x80000100, 2, 32, 1))
            for wr in (1, 0)]
    b, bt = run_vector_verification(w, cfg_wc, mod, rtl, "m0", vecs, check_target_beats=False)
    stats.append(("wide64_to_narrow32_stripe", b, bt))

    return stats


# ---------------------------------------------------------------------------
# Group 6: Exclusive access, automatic/named default targets, and rejections
# ---------------------------------------------------------------------------

def run_group_excl_def_rej(cli, parent):
    stats = []

    # 1. exclusive: network on 2x64 B subpage stripe with 2 initiators (competing invalidation + cross-boundary SLVERR)
    cfg_en = base_cfg(
        "excl_network_sub64",
        [axi_port("m0", dw=64, iw=4, lw=8, max_outstanding=4),
         axi_port("m1", dw=64, iw=4, lw=8, max_outstanding=4)],
        [axi_port("t0", dw=64, aw=28, iw=6, lw=8, attributes="amba",
                  exclusive="network", exclusive_monitor=dict(reservations=4, granule_bytes=64)),
         axi_port("t1", dw=64, aw=28, iw=6, lw=8, attributes="amba",
                  exclusive="network", exclusive_monitor=dict(reservations=4, granule_bytes=64))],
        [dict(name="ex64", base="0x80000000", size="0x2000", stripe_bytes=64,
              members=[dict(target="t0", local_address="0x0"),
                       dict(target="t1", local_address="0x0")])],
    )
    w = parent / "excl_network_sub64"
    mod, rtl, _ = generate_design(cli, w, cfg_en)
    ports_en = parse_ports(rtl, mod)
    m1_tasks = axi_full_initiator_tasks("m1", ports_en, 64, 8)
    excl_sv = """
  begin : phase_excl_net
    integer aw0_b, ar0_b, aw1_b, ar1_b;
    // 1. Within-stripe 64 B exclusive read + write by m0 -> EXOKAY (2'b01)
    do_read_m0(4001, 32'h80000040, 7, 3, 1, 2'b01, 4'd0);
    if (m0_rresp[0] !== 2'b01 || m0_rresp[7] !== 2'b01) begin
      $display("CHECK_FAIL: within-stripe excl read resp=%0d", m0_rresp[0]); $finish(1);
    end
    do_write_m0(4002, 32'h80000040, 7, 3, 1, 2'b01, 4'd0, 8'hFF);
    if (m0_bresp !== 2'b01) begin $display("CHECK_FAIL: within-stripe excl write resp=%0d", m0_bresp); $finish(1); end
    // Readback confirms write landed
    do_read_m0(4003, 32'h80000040, 0, 3, 1, 2'b00, 4'd0);
    if (m0_rbuf[0] !== gen_payload_8(4002, 0)) begin $display("CHECK_FAIL: excl write did not commit"); $finish(1); end

    // 2. Competing write by m1 invalidates m0's reservation -> m0 excl write gets OKAY (2'b00) and does NOT overwrite
    do_read_m0(4004, 32'h80000000, 0, 3, 1, 2'b01, 4'd1);
    if (m0_rresp[0] !== 2'b01) begin $display("CHECK_FAIL: m0 excl read2 resp=%0d", m0_rresp[0]); $finish(1); end
    do_write_m1(4005, 32'h80000000, 0, 3, 1, 2'b00, 4'd0, 8'hFF);
    if (m1_bresp !== 2'b00) begin $display("CHECK_FAIL: m1 competing write resp=%0d", m1_bresp); $finish(1); end
    do_write_m0(4006, 32'h80000000, 0, 3, 1, 2'b01, 4'd1, 8'hFF);
    if (m0_bresp !== 2'b00) begin $display("CHECK_FAIL: invalidated excl write resp=%0d want=0", m0_bresp); $finish(1); end
    do_read_m0(4007, 32'h80000000, 0, 3, 1, 2'b00, 4'd1);
    if (m0_rbuf[0] !== gen_payload_8(4005, 0)) begin $display("CHECK_FAIL: failed excl write overwrote memory"); $finish(1); end

    // 3. Cross-stripe-boundary 128 B exclusive -> SLVERR (2'b10) with ZERO target accesses!
    aw0_b = t0_aw_cnt; ar0_b = t0_ar_cnt; aw1_b = t1_aw_cnt; ar1_b = t1_ar_cnt;
    do_read_m0(4008, 32'h80000000, 15, 3, 1, 2'b01, 4'd2);
    if (m0_rresp[0] !== 2'b10) begin $display("CHECK_FAIL: cross-stripe excl read resp=%0d want=2", m0_rresp[0]); $finish(1); end
    do_write_m0(4009, 32'h80000000, 15, 3, 1, 2'b01, 4'd2, 8'hFF);
    if (m0_bresp !== 2'b10) begin $display("CHECK_FAIL: cross-stripe excl write resp=%0d want=2", m0_bresp); $finish(1); end
    if (t0_aw_cnt !== aw0_b || t0_ar_cnt !== ar0_b || t1_aw_cnt !== aw1_b || t1_ar_cnt !== ar1_b) begin
      $display("CHECK_FAIL: cross-stripe exclusive reached target"); $finish(1);
    end
  end
"""
    vecs = [(a, 8, 8, 1, wr, 0, 0xFF) for a in (0x80000080, 0x800000B0, 0x80000100) for wr in (1, 0)]
    b, bt = run_vector_verification(
        w, cfg_en, mod, rtl, "m0", vecs, extra_sv=excl_sv, init_extra_decls=m1_tasks,
    )
    stats.append(("excl_network_sub64", b + 9, bt + 51))

    # 2. Mixed 64 B ordinary mapping on t0 + 4 KiB stripe (128 B exclusive inside 4 KiB stripe MUST EXOKAY!)
    cfg_em = base_cfg(
        "excl_net_ord64_stripe4k",
        [axi_port("m0", dw=64, iw=4, lw=8, max_outstanding=4)],
        [axi_port("t0", dw=64, aw=28, iw=6, lw=8, attributes="amba",
                  mappings=[dict(base="0x00000000", size="0x40", local_address="0x10000")],
                  exclusive="network", exclusive_monitor=dict(reservations=4, granule_bytes=128)),
         axi_port("t1", dw=64, aw=28, iw=6, lw=8, attributes="amba",
                  exclusive="network", exclusive_monitor=dict(reservations=4, granule_bytes=128))],
        [dict(name="s4k", base="0x80000000", size="0x8000", stripe_bytes=4096,
              members=[dict(target="t0", local_address="0x0"),
                       dict(target="t1", local_address="0x0")])],
    )
    w = parent / "excl_net_ord64_stripe4k"
    mod, rtl, _ = generate_design(cli, w, cfg_em)
    excl_mix_sv = """
  begin : phase_excl_128_in_4k
    do_read_m0(4101, 32'h80000000, 15, 3, 1, 2'b01, 4'd0);
    if (m0_rresp[0] !== 2'b01 || m0_rresp[15] !== 2'b01) begin
      $display("CHECK_FAIL: 128B excl read in 4KiB stripe got resp=%0d", m0_rresp[0]); $finish(1);
    end
    do_write_m0(4102, 32'h80000000, 15, 3, 1, 2'b01, 4'd0, 8'hFF);
    if (m0_bresp !== 2'b01) begin
      $display("CHECK_FAIL: 128B excl write in 4KiB stripe got resp=%0d", m0_bresp); $finish(1);
    end
    do_read_m0(4103, 32'h80000078, 0, 3, 1, 2'b00, 4'd0);
    if (m0_rbuf[0] !== gen_payload_8(4102, 15)) begin
      $display("CHECK_FAIL: 128B excl write last beat mismatch"); $finish(1);
    end
  end
"""
    vecs = [(a, 4, 8, 1, wr, 0, 0xFF) for a in (0x00000000, 0x80000100, 0x80001100) for wr in (1, 0)]
    b, bt = run_vector_verification(w, cfg_em, mod, rtl, "m0", vecs, extra_sv=excl_mix_sv)
    stats.append(("excl_net_ord64_stripe4k", b + 3, bt + 33))

    # 3. exclusive: target on 4x256 B stripe
    cfg_et = base_cfg(
        "excl_target_4way_256",
        [axi_port("m0", dw=64, iw=4, lw=8, max_outstanding=4, user_flags=dict(owner=0))],
        [axi_port(f"t{i}", dw=64, aw=28, iw=6, lw=8, attributes="amba",
                  exclusive="target", exclusive_owner_flags=["owner"]) for i in range(4)],
        [dict(name="ext", base="0x80000000", size="0x4000", stripe_bytes=256,
              members=[dict(target=f"t{i}", local_address="0x0") for i in range(4)])],
        transport=dict(user_flags=["owner"]),
    )
    w = parent / "excl_target_4way_256"
    mod, rtl, _ = generate_design(cli, w, cfg_et)
    excl_t_sv = """
  begin : phase_excl_target
    integer ar2_b, aw2_b;
    // Within-stripe 64 B exclusive on member 2 (0x80000200) -> target returns EXOKAY
    do_read_m0(4201, 32'h80000200, 7, 3, 1, 2'b01, 4'd3);
    if (m0_rresp[0] !== 2'b01) begin $display("CHECK_FAIL: target excl read resp=%0d", m0_rresp[0]); $finish(1); end
    do_write_m0(4202, 32'h80000200, 7, 3, 1, 2'b01, 4'd3, 8'hFF);
    if (m0_bresp !== 2'b01) begin $display("CHECK_FAIL: target excl write resp=%0d", m0_bresp); $finish(1); end
    // Second excl write without fresh excl read -> target returns OKAY (0)
    do_write_m0(4203, 32'h80000200, 7, 3, 1, 2'b01, 4'd3, 8'hFF);
    if (m0_bresp !== 2'b00) begin $display("CHECK_FAIL: stale target excl write resp=%0d", m0_bresp); $finish(1); end
    // Cross-256 B stripe exclusive -> SLVERR with zero access on t2/t3
    ar2_b = t2_ar_cnt; aw2_b = t2_aw_cnt;
    do_read_m0(4204, 32'h800002C0, 15, 3, 1, 2'b01, 4'd3);
    if (m0_rresp[0] !== 2'b10 || t2_ar_cnt !== ar2_b || t2_aw_cnt !== aw2_b) begin
      $display("CHECK_FAIL: cross-256B target excl not rejected resp=%0d", m0_rresp[0]); $finish(1);
    end
  end
"""
    vecs = [(a, 8, 8, 1, wr, 0, 0xFF) for a in (0x800000C0, 0x800001C0, 0x800002C0) for wr in (1, 0)]
    b, bt = run_vector_verification(
        w, cfg_et, mod, rtl, "m0", vecs, extra_sv=excl_t_sv,
        target_overrides={f"t{i}": dict(excl_target=True) for i in range(4)},
    )
    stats.append(("excl_target_4way_256", b + 4, bt + 40))

    # 4. Partial-page stripe with automatic and named default target and cut_page map contract
    for mode in ("auto", "named"):
        init = axi_port("m0", dw=32, iw=2, lw=8, max_outstanding=4)
        if mode == "named":
            init["default_target"] = "t1"
        cfg5 = base_cfg(
            f"partial_cutpage_{mode}",
            [init],
            [axi_port("t0", dw=32, aw=28, iw=4, lw=8, attributes="amba"),
             axi_port("t1", dw=32, aw=28, iw=4, lw=8, attributes="amba")],
            [dict(name="subpage_s", base="0x80001080", size="0x100", stripe_bytes=64,
                  members=[dict(target="t0", local_address="0x0"),
                           dict(target="t1", local_address="0x0")])],
        )
        w = parent / f"partial_cutpage_{mode}"
        mod, rtl, m = generate_design(cli, w, cfg5)
        conn = m["definition"]["contract"]["connectivity"]
        assert "cut_page" in conn, f"missing cut_page in {conn}"
        assert "sub_page_remainder" not in conn, f"unexpected sub_page_remainder in {conn}"
        vecs = [(a, cnt, 4, br, wr, 0, 0xF)
                for a, cnt, br in ((0x80001070, 8, 1), (0x80001080, 16, 1),
                                   (0x80001170, 8, 1), (0x80001078, 4, 2),
                                   (0x800010B8, 4, 2), (0x80001178, 4, 2))
                for wr in (1, 0)]
        b, bt = run_vector_verification(w, cfg5, mod, rtl, "m0", vecs)
        stats.append((f"partial_cutpage_{mode}", b, bt))

    # 5. Pure 4-member stripe with automatic vs named default_target=t2
    for mode in ("auto", "named"):
        init = axi_port("m0", dw=64, iw=4, lw=8, max_outstanding=4)
        if mode == "named":
            init["default_target"] = "t2"
        cfg_def = base_cfg(
            f"pure_stripe_default_{mode}",
            [init],
            [axi_port(f"t{i}", dw=64, aw=28, iw=6, lw=8, attributes="amba") for i in range(4)],
            [dict(name="sdef", base="0x80000000", size="0x4000", stripe_bytes=256,
                  members=[dict(target=f"t{i}", local_address="0x0") for i in range(4)])],
        )
        w = parent / f"pure_stripe_default_{mode}"
        mod, rtl, m = generate_design(cli, w, cfg_def)
        if mode == "named":
            assert m["definition"]["default_targets"]["m0"] == "t2"
        vecs = [(a, 4, 8, 1, wr, 0, 0xFF)
                for a in (0x00001000, 0x80000000, 0x80000100, 0x80000200, 0x80000300, 0x90000000)
                for wr in (1, 0)]
        b, bt = run_vector_verification(w, cfg_def, mod, rtl, "m0", vecs)
        stats.append((f"pure_stripe_default_{mode}", b, bt))

    # 5b. Multi-flow target with shadowed flow 0 ordinary mapping and flow 1 stripe member
    cfg_sh = base_cfg(
        "shadow_flow_stripe_default",
        [axi_port("m0", dw=32, iw=2, lw=8, max_outstanding=4, default_target="t0")],
        [
            axi_port("t0", dw=32, aw=28, iw=4, lw=8, attributes="amba", flows=2,
                     mappings=[dict(base="0x00000000", size="0x00002000", flow=0)]),
            axi_port("t1", dw=32, aw=28, iw=4, lw=8, attributes="amba",
                     mappings=[dict(base="0x00000000", size="0x00001000"),
                               dict(base="0x00001000", size="0x00001000")]),
            axi_port("t2", dw=32, aw=28, iw=4, lw=8, attributes="amba"),
        ],
        [dict(name="s1", base="0x10000000", size="0x00010000", stripe_bytes=256,
              members=[dict(target="t0", flow=1, local_address="0x0"),
                       dict(target="t2", local_address="0x0")])],
    )
    w_sh = parent / "shadow_flow_stripe_default"
    mod, rtl, m = generate_design(cli, w_sh, cfg_sh)
    assert m["definition"]["default_targets"]["m0"] == "t0"
    vecs_sh = (
        [(a, 4, 4, 1, wr, 0, 0xF)
         for a in (0x00000000, 0x00001000, 0x10000000, 0x100000F8, 0x10000100, 0x40000000)
         for wr in (1, 0)]
        + [(0x100000F8, 4, 4, 2, wr, 1, 0xF) for wr in (1, 0)]
        + [(0x40000010, 1, 4, 1, 0, 2, 0xF)]
    )
    b, bt = run_vector_verification(w_sh, cfg_sh, mod, rtl, "m0", vecs_sh)
    stats.append(("shadow_flow_stripe_default", b, bt))

    # 5c. AXI5 atomic initiator coexisting with AXI4 partial-page stripe (cut_page + RTL txns)
    cfg_at = base_cfg(
        "atomic_plus_partial_stripe",
        [
            dict(name="m_at", clock_domain="main", protocol="axi5", data_width=64,
                 address_width=32, id_width=2, len_width=8, max_outstanding=4,
                 axi5=dict(atomic=True)),
            axi_port("m_st", dw=64, iw=2, lw=8, max_outstanding=4),
        ],
        [
            dict(name="t_at", clock_domain="main", protocol="axi5", data_width=64,
                 address_width=28, id_width=4, len_width=8, attributes="amba",
                 atomic="target",
                 mappings=[dict(base="0x00000000", size="0x00010000", local_address="0x0")]),
            axi_port("t_s0", dw=64, aw=28, iw=4, lw=8, attributes="amba"),
            axi_port("t_s1", dw=64, aw=28, iw=4, lw=8, attributes="amba"),
        ],
        [dict(name="sub_s", base="0x80001080", size="0x00000100", stripe_bytes=64,
              members=[dict(target="t_s0", local_address="0x0"),
                       dict(target="t_s1", local_address="0x0")])],
        connectivity=dict(m_at=["t_at"], m_st=["t_s0", "t_s1"]),
    )
    w_at = parent / "atomic_plus_partial_stripe"
    mod, rtl, m = generate_design(cli, w_at, cfg_at)
    want_cut = (
        "ordinary_packets_cut_at_mapping_and_stripe_edges_routed_gap_uses_default_target_"
        "no_bus_access_atomic_gap_in_partially_mapped_page_local_target_failure"
    )
    got_cut = m["definition"]["contract"]["connectivity"].get("cut_page")
    assert got_cut == want_cut, f"unexpected cut_page: {got_cut!r}"
    atomic_task = """
task automatic do_atomic_store_m_at;
  input [31:0] addr;
  input [1:0] want_bresp;
  reg aw_done, w_done;
  begin
    aw_done = 0; w_done = 0;
    @(negedge clk_main);
    nl_i_m_at_awaddr = addr; nl_i_m_at_awlen = 8'd0; nl_i_m_at_awsize = 3'd2;
    nl_i_m_at_awburst = 2'd1; nl_i_m_at_awid = 2'd0; nl_i_m_at_awatop = 6'h10;
    nl_i_m_at_awvalid = 1'b1;
    nl_i_m_at_wdata = 64'h00000000_00000001; nl_i_m_at_wstrb = 8'h0F;
    nl_i_m_at_wlast = 1'b1; nl_i_m_at_wvalid = 1'b1;
    nl_i_m_at_bready = 1'b1;
    while (!aw_done || !w_done) begin
      @(posedge clk_main);
      if (!aw_done && nl_i_m_at_awvalid && nl_i_m_at_awready) aw_done = 1;
      if (!w_done && nl_i_m_at_wvalid && nl_i_m_at_wready) w_done = 1;
      @(negedge clk_main);
      if (aw_done) nl_i_m_at_awvalid = 1'b0;
      if (w_done) nl_i_m_at_wvalid = 1'b0;
    end
    @(posedge clk_main);
    while (!(nl_i_m_at_bvalid && nl_i_m_at_bready)) @(posedge clk_main);
    if (nl_i_m_at_bresp !== want_bresp) begin
      $display("CHECK_FAIL: m_at atomic addr=0x%08x bresp=%0d want=%0d", addr, nl_i_m_at_bresp, want_bresp);
      $finish(1);
    end
    @(negedge clk_main);
    nl_i_m_at_awatop = 6'h00;
  end
endtask
"""
    atomic_calls = """  do_atomic_store_m_at(32'h00000040, 2'b00);
  do_atomic_store_m_at(32'h00040000, 2'b11);
"""
    vecs_at = [(a, cnt, 8, br, wr, 0, 0xFF)
               for a, cnt, br in ((0x80001070, 4, 1), (0x80001080, 8, 1),
                                  (0x80001170, 4, 1), (0x800010B8, 4, 2))
               for wr in (1, 0)]
    b, bt = run_vector_verification(w_at, cfg_at, mod, rtl, "m_st", vecs_at,
                                    init_extra_decls=atomic_task, extra_sv=atomic_calls)
    stats.append(("atomic_plus_partial_stripe", b + 2, bt + 2))

    # 6. Exhaustive unsupported combination & partial connectivity CLI rejections
    rej_dir = parent / "rejections"
    rej_count = 0

    def mk_stripe_cfg(n_mem, conn, proto_t="axi4", proto_i="axi4", extra_s=None, extra_t=None):
        inits = [axi_port("m0", proto=proto_i, dw=32, iw=4, lw=4 if proto_i == "axi3" else 8)]
        tgts = []
        for i in range(n_mem):
            t = axi_port(f"t{i}", proto=proto_t, dw=32, aw=28, iw=6,
                         lw=4 if proto_t == "axi3" else 8)
            if proto_t in ("axi4", "axi3", "axi4_lite", "apb4", "ahb_lite", "axi5", "ace5_lite"):
                t["attributes"] = "amba"
            if extra_t and i == 0:
                t.update(extra_t)
            tgts.append(t)
        s = dict(name="s", base="0x80000000", size=hex(n_mem * 256 * 4), stripe_bytes=256,
                 members=[dict(target=f"t{i}", local_address="0x0") for i in range(n_mem)])
        if extra_s:
            s.update(extra_s)
        return base_cfg("rej", inits, tgts, [s], connectivity=conn)

    # Partial connectivity: 1/2, 3/4, 7/8 members
    for n, reached in ((2, 1), (4, 3), (8, 7)):
        c = mk_stripe_cfg(n, dict(m0=[f"t{i}" for i in range(reached)],
                                  m1=[f"t{i}" for i in range(n)]))
        c["initiators"].append(axi_port("m1", dw=32, iw=4, lw=8))
        expect_reject(cli, rej_dir, f"partial_conn_{reached}_of_{n}", c, "NCL_STRIPE_CONNECTIVITY")
        rej_count += 1

    # Partial connectivity across route classes
    c_rc = mk_stripe_cfg(2, dict(m0=[
        dict(source_path=0, target="t0"),
        dict(source_path=0, target="t1"),
        dict(source_path=1, target="t0"),
    ]))
    c_rc["initiators"][0].update(
        route_classes=["c0", "c1"], default_class="c0",
        id_ranges=[dict(first=1, last=1, **{"class": "c1"})],
    )
    expect_reject(cli, rej_dir, "partial_conn_route_class", c_rc, "NCL_STRIPE_CONNECTIVITY")
    rej_count += 1

    # Partial connectivity across flows of a multi-flow target
    c_mf = base_cfg(
        "rej_mf",
        [axi_port("m0", dw=32, iw=2, lw=8), axi_port("m1", dw=32, iw=2, lw=8)],
        [axi_port("t0", dw=32, aw=28, iw=5, lw=8, attributes="amba", flows=2)],
        [dict(name="s", base="0x80000000", size="0x1000", stripe_bytes=256,
              members=[dict(target="t0", flow=0), dict(target="t0", flow=1)])],
        connectivity=dict(
            m0=[dict(target="t0", target_path=0), dict(target="t0", target_path=1)],
            m1=[dict(target="t0", target_path=0)],
        ),
    )
    expect_reject(cli, rej_dir, "partial_conn_multiflow", c_mf, "NCL_STRIPE_CONNECTIVITY")
    rej_count += 1

    # Unsupported member protocols
    for bad_p in ("axi5", "ace5_lite", "apb4", "ahb_lite", "wishbone", "tl_ul", "tl_uh"):
        c_p = mk_stripe_cfg(2, "all", proto_t=bad_p)
        expect_reject(cli, rej_dir, f"bad_member_proto_{bad_p}", c_p, "NCL_STRIPE_SHAPE")
        rej_count += 1

    # Unsupported reaching initiator protocols
    for bad_i in ("axi5", "ace5_lite", "apb4", "ahb_lite", "wishbone", "tl_ul", "tl_uh"):
        c_i = mk_stripe_cfg(2, "all", proto_i=bad_i)
        expect_reject(cli, rej_dir, f"bad_init_proto_{bad_i}", c_i, "NCL_STRIPE_SHAPE")
        rej_count += 1

    # read_interleaving_disabled & read_block_words with stripes
    c_ri = mk_stripe_cfg(2, "all", extra_t=dict(read_interleaving_disabled=True, max_outstanding=4))
    expect_reject(cli, rej_dir, "read_interleaving_disabled", c_ri, "NCL_TARGET_READ_INTERLEAVE")
    rej_count += 1

    # IP-XACT with stripes
    c_ipx = mk_stripe_cfg(2, "all")
    expect_reject(cli, rej_dir, "ipxact_with_stripe", c_ipx, "NCL_IPXACT_STRIPE", extra=("--ipxact",))
    rej_count += 1

    # line_bytes local alias & stripe overlap & when on stripe
    c_lb = mk_stripe_cfg(2, "all", extra_s=dict(line_bytes=64),
                         extra_t=dict(mappings=[dict(base="0x0", size="0x1000", local_address="0x0")]))
    expect_reject(cli, rej_dir, "line_bytes_local_alias", c_lb, "NCL_STRIPE_LINE")
    rej_count += 1

    c_ov = mk_stripe_cfg(2, "all", extra_t=dict(mappings=[dict(base="0x80000000", size="0x1000")]))
    expect_reject(cli, rej_dir, "global_overlap", c_ov, "NCL_ADDRESS_OVERLAP")
    rej_count += 1

    c_wh = mk_stripe_cfg(2, "all", extra_s=dict(when=dict(boot=True)))
    expect_reject(cli, rej_dir, "when_on_stripe", c_wh, "NCL_STRIPE_SHAPE")
    rej_count += 1

    # Named default target on source reaching observed striped target (rejected)
    c_el_def = base_cfg(
        "rej_errlog_def",
        [dict(name="cfg", clock_domain="main", protocol="apb4", data_width=32),
         axi_port("m0", dw=32, iw=2, lw=8, default_target="t1")],
        [axi_port("t0", dw=32, aw=28, iw=4, lw=8, attributes="amba"),
         axi_port("t1", dw=32, aw=28, iw=4, lw=8, attributes="amba")],
        [dict(name="dram", base="0x80000000", size="0x10000", stripe_bytes=256,
              members=[dict(target="t0"), dict(target="t1")])],
        connectivity=dict(cfg=["csr"], m0=["t0", "t1"]),
        error_logging=dict(
            registers=dict(name="csr", base="0x00100000", size="0x1000", clock_domain="main"),
            logs=[dict(name="fault", watch=["t0", "t1"], loggers=[dict()])],
        ),
    )
    expect_reject(cli, rej_dir, "errlog_named_default", c_el_def, "NCL_UNSUPPORTED_TOPOLOGY")
    rej_count += 1

    # Completely shadowed target with no stripes as named default target
    c_sh_none = base_cfg(
        "rej_shadow_nostripe",
        [axi_port("m0", dw=32, iw=2, lw=8, default_target="t0")],
        [
            axi_port("t0", dw=32, aw=28, iw=4, lw=8, attributes="amba",
                     mappings=[dict(base="0x00000000", size="0x00002000")]),
            axi_port("t1", dw=32, aw=28, iw=4, lw=8, attributes="amba",
                     mappings=[dict(base="0x00000000", size="0x00001000"),
                               dict(base="0x00001000", size="0x00001000")]),
        ],
        [],
    )
    expect_reject(cli, rej_dir, "shadowed_default_target", c_sh_none, "NCL_CONNECTIVITY_REFERENCE")
    rej_count += 1

    # Named default target reaching only a shadowed flow of a multi-flow striped target
    c_sh_flow = base_cfg(
        "rej_shadow_flow",
        [axi_port("m0", dw=32, iw=2, lw=8, default_target="t0"),
         axi_port("m1", dw=32, iw=2, lw=8)],
        [
            axi_port("t0", dw=32, aw=28, iw=4, lw=8, attributes="amba", flows=2,
                     mappings=[dict(base="0x00000000", size="0x00002000", flow=0)]),
            axi_port("t1", dw=32, aw=28, iw=4, lw=8, attributes="amba",
                     mappings=[dict(base="0x00000000", size="0x00001000"),
                               dict(base="0x00001000", size="0x00001000")]),
            axi_port("t2", dw=32, aw=28, iw=4, lw=8, attributes="amba"),
        ],
        [dict(name="s1", base="0x10000000", size="0x00010000", stripe_bytes=256,
              members=[dict(target="t0", flow=1, local_address="0x0"),
                       dict(target="t2", local_address="0x0")])],
        connectivity=dict(
            m0=[dict(target="t0", target_path=0), "t1"],
            m1=["t0", "t1", "t2"],
        ),
    )
    expect_reject(cli, rej_dir, "shadowed_multiflow_default", c_sh_flow, "NCL_CONNECTIVITY_REFERENCE")
    rej_count += 1

    stats.append(("rejections", rej_count, 0))
    return stats


GROUPS = {
    "slot_direct": run_group_slot_direct,
    "multiflow": run_group_multiflow,
    "errlog": run_group_errlog,
    "protocols": run_group_protocols,
    "wide_words": run_group_wide_words,
    "excl_def_rej": run_group_excl_def_rej,
}


def main():
    cli, group = sys.argv[1:]
    assert group in GROUPS, f"unknown group {group!r}; choose from {sorted(GROUPS)}"
    parent = Path(tempfile.mkdtemp(dir=Path.cwd()))
    stats = GROUPS[group](cli, parent)
    for name, bursts, beats in stats:
        print(f"{name}: {bursts} bursts/checks, {beats} beats", flush=True)
    print(f"GROUP {group}: {len(stats)} cases, {sum(s[1] for s in stats)} bursts/checks, "
          f"{sum(s[2] for s in stats)} beats")


if __name__ == "__main__":
    main()
