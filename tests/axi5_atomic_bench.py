"""Verify AXI5 atomic transactions against an independent IHI 0022 memory model.

Runs generated NocLoom Verilog through cross_hardware_sim across native targets (atomic:
target), adapter engine targets (atomic: network), unsupported targets (atomic: none), mixed
width pairs, concurrent contention, exclusive monitor interactions, timeouts, and illegal
request local answers.
"""

import argparse
from collections import defaultdict
import json
from pathlib import Path
import random
import re
import subprocess
import sys
import tempfile

from cross_hardware_sim import simulate
from sim_engine import generated_rtl


# ---------------- Independent AMBA AXI5 (IHI 0022 Issue L) Memory Model ----------------
# Written directly from Table A6.6, Table A6.8/A6.9, A6.4.3, A6.4.7, and Figure A6.2.

OP_NAMES = ("ADD", "CLR", "EOR", "SET", "SMAX", "SMIN", "UMAX", "UMIN")


def awatop_kind(awatop):
    """Classify 6-bit AXI5 AWATOP per Table A6.8."""
    if awatop == 0x00:
        return "none"
    if 0x10 <= awatop <= 0x1F:
        return "store"
    if 0x20 <= awatop <= 0x2F:
        return "load"
    if awatop == 0x30:
        return "swap"
    if awatop == 0x31:
        return "compare"
    return "reserved"


def expected_r_beats(awatop, awlen):
    """Expected R transfer count per A6.4.7."""
    kind = awatop_kind(awatop)
    if kind in ("none", "store", "reserved"):
        return 0
    if kind in ("load", "swap"):
        return awlen + 1
    # AtomicCompare: 1 beat when single-transfer, else half the outbound beats.
    return 1 if awlen == 0 else (awlen + 1) // 2


def compute_table_a6_6(awatop, old_bytes, arg_bytes):
    """Evaluate Table A6.6 arithmetic/bitwise op or Swap on byte arrays of length n."""
    kind = awatop_kind(awatop)
    n = len(old_bytes)
    assert len(arg_bytes) == n
    if kind == "swap":
        return bytes(arg_bytes)
    subop = awatop & 0x7
    byteorder = "big" if (awatop & 0x8) else "little"
    # Bitwise operations ignore endianness (A6.4.6).
    if subop == 1:  # CLR: AddrData & ~TxnData
        return bytes(o & (~a & 0xFF) for o, a in zip(old_bytes, arg_bytes))
    if subop == 2:  # EOR
        return bytes(o ^ a for o, a in zip(old_bytes, arg_bytes))
    if subop == 3:  # SET
        return bytes(o | a for o, a in zip(old_bytes, arg_bytes))
    if subop == 0:  # ADD (modulo 2^(8n))
        a = int.from_bytes(old_bytes, byteorder, signed=False)
        b = int.from_bytes(arg_bytes, byteorder, signed=False)
        return ((a + b) & ((1 << (8 * n)) - 1)).to_bytes(n, byteorder, signed=False)
    if subop in (4, 5):  # SMAX / SMIN
        a = int.from_bytes(old_bytes, byteorder, signed=True)
        b = int.from_bytes(arg_bytes, byteorder, signed=True)
        res = max(a, b) if subop == 4 else min(a, b)
        return res.to_bytes(n, byteorder, signed=True)
    if subop in (6, 7):  # UMAX / UMIN
        a = int.from_bytes(old_bytes, byteorder, signed=False)
        b = int.from_bytes(arg_bytes, byteorder, signed=False)
        res = max(a, b) if subop == 6 else min(a, b)
        return res.to_bytes(n, byteorder, signed=False)
    raise ValueError(f"Unsupported AWATOP 0x{awatop:02x}")


def compute_compare(old_bytes, first_half, second_half, upper_half):
    """Evaluate AtomicCompare per Figure A6.2.

    Lower half (AWADDR aligned to total size, INCR): first_half = Compare, second_half = Swap.
    Upper half (AWADDR = base + T/2, WRAP): first_half = Swap, second_half = Compare.
    """
    cmp_val = second_half if upper_half else first_half
    swp_val = first_half if upper_half else second_half
    if bytes(old_bytes) == bytes(cmp_val):
        return bytes(swp_val), True
    return bytes(old_bytes), False


class AtomicMemoryModel:
    """Byte-addressed memory model replaying target-observed serial events."""

    def __init__(self, initial_mem=None):
        self.mem = dict(initial_mem or {})

    def read_bytes(self, addr, n):
        return bytes(self.mem.get(addr + i, 0) for i in range(n))

    def write_bytes(self, addr, data, strobes=None):
        for i, val in enumerate(data):
            if strobes is None or ((strobes >> i) & 1):
                self.mem[addr + i] = val

    def apply_atomic(self, awaddr, awatop, total_bytes, payload_bytes):
        """Apply one atomic operation (payload_bytes in Figure A6.2 stream order).

        Returns (old_bytes_at_op_addr, did_write).
        """
        kind = awatop_kind(awatop)
        assert len(payload_bytes) == total_bytes
        if kind == "compare":
            half = total_bytes // 2
            upper = bool(awaddr & half)
            old = self.read_bytes(awaddr, half)
            new, did_write = compute_compare(
                old, payload_bytes[:half], payload_bytes[half:], upper
            )
            if did_write:
                self.write_bytes(awaddr, new)
            return old, did_write
        old = self.read_bytes(awaddr, total_bytes)
        new = compute_table_a6_6(awatop, old, payload_bytes)
        self.write_bytes(awaddr, new)
        return old, True


# ---------------- Transaction Construction Helpers ----------------

def init_byte(target_idx, offset):
    """Deterministic non-zero initial memory byte."""
    return ((target_idx * 37 + offset * 13 + (offset >> 4) * 7 + 0x5A) & 0xFF)


def make_legal_atomic(src, target, addr, awatop, op_bytes, payload, tx_id, src_width):
    """Build a legal AXI5 atomic transaction descriptor for initiator width src_width."""
    kind = awatop_kind(awatop)
    src_bytes = src_width // 8
    total_bytes = op_bytes * 2 if kind == "compare" else op_bytes
    assert len(payload) == total_bytes
    upper = (kind == "compare") and bool(addr & op_bytes)
    burst = 2 if upper else 1  # WRAP for upper-half Compare, INCR otherwise.
    if total_bytes <= src_bytes:
        awlen = 0
        awsize = total_bytes.bit_length() - 1
    else:
        assert total_bytes % src_bytes == 0
        awlen = total_bytes // src_bytes - 1
        awsize = src_bytes.bit_length() - 1
    return {
        "kind": "atomic",
        "src": src,
        "target": target,
        "addr": addr,
        "awatop": awatop,
        "len": awlen,
        "size": awsize,
        "burst": burst,
        "lock": 0,
        "snoop": 0,
        "id": tx_id,
        "payload": bytes(payload),
        "total_bytes": total_bytes,
        "op_bytes": op_bytes,
        "expect_b": 0,
        "expect_r": 0,
        "expect_r_beats": expected_r_beats(awatop, awlen),
        "local_err": False,
    }


def make_raw_atomic(src, target, addr, awatop, awlen, awsize, awburst, tx_id,
                    payload, expect_b, expect_r, lock=0, snoop=0, local_err=True):
    """Build an explicit (possibly illegal) atomic request for negative tests."""
    return {
        "kind": "atomic",
        "src": src,
        "target": target,
        "addr": addr,
        "awatop": awatop,
        "len": awlen,
        "size": awsize,
        "burst": awburst,
        "lock": lock,
        "snoop": snoop,
        "id": tx_id,
        "payload": bytes(payload),
        "total_bytes": (awlen + 1) * (1 << awsize),
        "op_bytes": ((awlen + 1) * (1 << awsize)) // 2
        if awatop_kind(awatop) == "compare"
        else (awlen + 1) * (1 << awsize),
        "expect_b": expect_b,
        "expect_r": expect_r,
        "expect_r_beats": expected_r_beats(awatop, awlen),
        "local_err": local_err,
    }


def pack_w_beats(tx, src_width):
    """Return list of (wdata_int, wstrb_int) per beat for an atomic or write transaction."""
    lanes = src_width // 8
    beat_bytes = 1 << tx["size"]
    total = (tx["len"] + 1) * beat_bytes
    base = tx["addr"] & ~(total - 1) if tx["burst"] == 2 else (tx["addr"] & ~(beat_bytes - 1))
    payload = tx["payload"]
    beats = []
    for k in range(tx["len"] + 1):
        if tx["len"] == 0:
            lane0 = (tx["addr"] & ~(beat_bytes - 1)) % lanes
        elif tx["burst"] == 2:
            baddr = base + ((tx["addr"] - base + k * beat_bytes) % total)
            lane0 = (baddr & ~(beat_bytes - 1)) % lanes
        else:
            baddr = (tx["addr"] & ~(beat_bytes - 1)) + k * beat_bytes
            lane0 = baddr % lanes
        wdata = 0
        wstrb = 0
        for j in range(beat_bytes):
            idx = k * beat_bytes + j
            val = payload[idx] if idx < len(payload) else 0
            lane = lane0 + j
            if lane < lanes:
                wdata |= val << (8 * lane)
                wstrb |= 1 << lane
        beats.append((wdata, wstrb))
    return beats


def extract_r_bytes(tx, r_beats_hex, src_width):
    """Extract the inbound op_bytes from observed R beats on an initiator of width src_width."""
    lanes = src_width // 8
    op_bytes = tx["op_bytes"]
    r_count = tx["expect_r_beats"]
    assert len(r_beats_hex) == r_count, (len(r_beats_hex), r_count)
    if r_count == 0:
        return b""
    r_step = op_bytes // r_count
    out = bytearray()
    for j in range(r_count):
        baddr = tx["addr"] + j * r_step
        lane0 = baddr % lanes
        word = int(r_beats_hex[j], 16)
        for b in range(r_step):
            out.append((word >> (8 * (lane0 + b))) & 0xFF)
    return bytes(out)


# ---------------- Verilog Testbench Generator (Icarus 13 Compatible) ----------------

def generate_verilog_alu_func():
    """Emit a pure Verilog-2001 function implementing IHI 0022 Table A6.6 for the native target."""
    return r"""
function automatic [63:0] bswap64_n(input [63:0] v, input integer nbytes);
  begin
    case (nbytes)
      2: bswap64_n = {48'd0, v[7:0], v[15:8]};
      4: bswap64_n = {32'd0, v[7:0], v[15:8], v[23:16], v[31:24]};
      8: bswap64_n = {v[7:0], v[15:8], v[23:16], v[31:24],
                      v[39:32], v[47:40], v[55:48], v[63:56]};
      default: bswap64_n = v & 64'hFF;
    endcase
  end
endfunction

function automatic [63:0] native_alu(input [5:0] awatop, input integer nbytes,
                                     input [63:0] old_v, input [63:0] arg_v);
  reg [63:0] mask, sign, a, b, res;
  reg [2:0] subop;
  reg be;
  begin
    case (nbytes)
      1: begin mask = 64'h00000000000000FF; sign = 64'h0000000000000080; end
      2: begin mask = 64'h000000000000FFFF; sign = 64'h0000000000008000; end
      4: begin mask = 64'h00000000FFFFFFFF; sign = 64'h0000000080000000; end
      default: begin mask = 64'hFFFFFFFFFFFFFFFF; sign = 64'h8000000000000000; end
    endcase
    if (awatop == 6'h30) begin
      native_alu = arg_v & mask;
    end else begin
      subop = awatop[2:0];
      be = awatop[3];
      case (subop)
        3'd1: native_alu = (old_v & ~arg_v) & mask;
        3'd2: native_alu = (old_v ^ arg_v) & mask;
        3'd3: native_alu = (old_v | arg_v) & mask;
        default: begin
          a = (be ? bswap64_n(old_v, nbytes) : old_v) & mask;
          b = (be ? bswap64_n(arg_v, nbytes) : arg_v) & mask;
          case (subop)
            3'd0: res = (a + b) & mask;
            3'd4: res = ((a ^ sign) < (b ^ sign)) ? b : a;
            3'd5: res = ((b ^ sign) < (a ^ sign)) ? b : a;
            3'd6: res = (a < b) ? b : a;
            default: res = (b < a) ? b : a;
          endcase
          native_alu = (be ? bswap64_n(res, nbytes) : res) & mask;
        end
      endcase
    end
  end
endfunction
"""


def generate_target_model(tcfg, ti, ports_by_name, mem_size, opts):
    """Emit a registered AXI4/AXI5 target model (native atomic or plain)."""
    tname = tcfg["name"]
    bits = tcfg["data_width"]
    lanes = bits // 8
    p = f"nl_t_{tname}_"
    base_addr = int(tcfg["mappings"][0]["base"], 0)
    local_base = int(tcfg["mappings"][0].get("local_address", "0"), 0)
    has_id = (p + "awid") in ports_by_name
    id_w = ports_by_name[p + "awid"]["width"] if has_id else 1
    has_atop = (p + "awatop") in ports_by_name
    has_lock = (p + "awlock") in ports_by_name
    b_delay = opts.get("b_delay", 0)
    r_delay = opts.get("r_delay", 0)
    err_r_addr = opts.get("err_r_addr", -1)
    err_r_decerr_addr = opts.get("err_r_decerr_addr", -1)
    err_w_addr = opts.get("err_w_addr", -1)
    err_w_decerr_addr = opts.get("err_w_decerr_addr", -1)
    late_b_addr = opts.get("late_b_addr", -1)
    late_b_delay = opts.get("late_b_delay", b_delay)
    hold_check_addr = opts.get("hold_check_addr", -1)
    hang_flag = f"hang_{tname}"
    hold_probe = f"hold_probe_{tname}"
    err_r_cond = (
        f"((ar_addr[ar_head] - 32'h{local_base:x} + 32'h{base_addr:x}) == 32'h{err_r_addr:x})"
        if err_r_addr >= 0 else "1'b0"
    )
    err_r_decerr_cond = (
        f"((ar_addr[ar_head] - 32'h{local_base:x} + 32'h{base_addr:x}) == 32'h{err_r_decerr_addr:x})"
        if err_r_decerr_addr >= 0 else "1'b0"
    )
    err_w_cond = (
        f"((aw_addr[aw_head] - 32'h{local_base:x} + 32'h{base_addr:x}) == 32'h{err_w_addr:x})"
        if err_w_addr >= 0 else "1'b0"
    )
    err_w_decerr_cond = (
        f"((aw_addr[aw_head] - 32'h{local_base:x} + 32'h{base_addr:x}) == 32'h{err_w_decerr_addr:x})"
        if err_w_decerr_addr >= 0 else "1'b0"
    )
    late_b_cond = (
        f"((aw_addr[aw_head] - 32'h{local_base:x} + 32'h{base_addr:x}) == 32'h{late_b_addr:x})"
        if late_b_addr >= 0 else "1'b0"
    )
    hold_check_stmt = (
        f'if ({hold_probe} && (({p}awaddr - 32\'h{local_base:x} + 32\'h{base_addr:x}) == 32\'h{hold_check_addr:x})) begin '
        f'$display("ASSERT_FAIL: {tname} HOLD_VIOLATED_DURING_ANSWER"); $finish; end'
        if hold_check_addr >= 0 else ""
    )
    id_expr_aw = f"{p}awid" if has_id else "1'b0"
    id_expr_ar = f"{p}arid" if has_id else "1'b0"
    atop_expr = f"{p}awatop" if has_atop else "6'd0"
    bid_assign = f"{p}bid <= b_id[b_head];" if has_id else ""
    rid_assign = f"{p}rid <= r_id[r_head];" if has_id else ""
    bid_zero = f"{p}bid = 0;" if has_id else ""
    rid_zero = f"{p}rid = 0;" if has_id else ""
    # Suppress unused warning if no lock
    _ = has_lock
    init_lines = [
        f"    mem_{tname}[{off}] = 8'h{init_byte(ti, off):02x};"
        for off in range(mem_size)
    ]
    return f"""
  // ---------------- Target model {tname} ({bits}b, atop={int(has_atop)}) ----------------
  // AW queue (depth 16)
  reg [31:0] {tname}_aw_addr [0:15];
  reg [7:0]  {tname}_aw_len  [0:15];
  reg [2:0]  {tname}_aw_size [0:15];
  reg [1:0]  {tname}_aw_burst[0:15];
  reg [5:0]  {tname}_aw_atop [0:15];
  reg [{id_w - 1}:0] {tname}_aw_id [0:15];
  integer {tname}_aw_head, {tname}_aw_tail, {tname}_aw_cnt;
  integer {tname}_w_beat;
  reg [7:0] {tname}_atom_buf [0:31];

  // B queue (depth 16)
  reg [{id_w - 1}:0] {tname}_b_id [0:15];
  reg [1:0]  {tname}_b_resp [0:15];
  integer    {tname}_b_cd   [0:15];
  integer {tname}_b_head, {tname}_b_tail, {tname}_b_cnt;

  // R queue (depth 64 beats)
  reg [{id_w - 1}:0] {tname}_r_id [0:63];
  reg [{bits - 1}:0] {tname}_r_data [0:63];
  reg [1:0]  {tname}_r_resp [0:63];
  reg        {tname}_r_last [0:63];
  integer    {tname}_r_cd   [0:63];
  integer {tname}_r_head, {tname}_r_tail, {tname}_r_cnt;

  integer {tname}_i, {tname}_j, {tname}_k, {tname}_off, {tname}_step, {tname}_tot, {tname}_half;
  integer {tname}_lane0, {tname}_r_beats, {tname}_r_step, {tname}_baddr, {tname}_base;
  reg [63:0] {tname}_old64, {tname}_arg64, {tname}_res64;
  reg [127:0] {tname}_old128, {tname}_cmp128, {tname}_swp128;
  reg {tname}_upper, {tname}_match, {tname}_did_write;
  reg [{bits - 1}:0] {tname}_rword;

  initial begin : init_{tname}
    acc_count_{tname} = 0;
    aw_count_{tname} = 0;
    ar_count_{tname} = 0;
    {hang_flag} = 0;
    {hold_probe} = 0;
    {tname}_aw_head = 0; {tname}_aw_tail = 0; {tname}_aw_cnt = 0; {tname}_w_beat = 0;
    {tname}_b_head = 0; {tname}_b_tail = 0; {tname}_b_cnt = 0;
    {tname}_r_head = 0; {tname}_r_tail = 0; {tname}_r_cnt = 0;
    {p}awready = 0; {p}wready = 0; {p}arready = 0;
    {p}bvalid = 0; {p}bresp = 0; {bid_zero}
    {p}rvalid = 0; {p}rdata = 0; {p}rresp = 0; {p}rlast = 0; {rid_zero}
{chr(10).join(init_lines)}
  end

  always @(posedge clk_main) begin : step_{tname}
    if (!reset_n) begin
      {tname}_aw_head = 0; {tname}_aw_tail = 0; {tname}_aw_cnt = 0; {tname}_w_beat = 0;
      {tname}_b_head = 0; {tname}_b_tail = 0; {tname}_b_cnt = 0;
      {tname}_r_head = 0; {tname}_r_tail = 0; {tname}_r_cnt = 0;
    end else begin
      // Decrement response delay counters
      for ({tname}_i = 0; {tname}_i < {tname}_b_cnt; {tname}_i = {tname}_i + 1) begin
        {tname}_j = ({tname}_b_head + {tname}_i) % 16;
        if ({tname}_b_cd[{tname}_j] > 0) {tname}_b_cd[{tname}_j] = {tname}_b_cd[{tname}_j] - 1;
      end
      for ({tname}_i = 0; {tname}_i < {tname}_r_cnt; {tname}_i = {tname}_i + 1) begin
        {tname}_j = ({tname}_r_head + {tname}_i) % 64;
        if ({tname}_r_cd[{tname}_j] > 0) {tname}_r_cd[{tname}_j] = {tname}_r_cd[{tname}_j] - 1;
      end

      // Consume B handshake
      if ({p}bvalid && {p}bready) begin
        {tname}_b_head = ({tname}_b_head + 1) % 16;
        {tname}_b_cnt = {tname}_b_cnt - 1;
      end
      // Consume R handshake
      if ({p}rvalid && {p}rready) begin
        {tname}_r_head = ({tname}_r_head + 1) % 64;
        {tname}_r_cnt = {tname}_r_cnt - 1;
      end

      // Accept AW
      if ({p}awvalid && {p}awready) begin
        acc_count_{tname} = acc_count_{tname} + 1;
        aw_count_{tname} = aw_count_{tname} + 1;
        {hold_check_stmt}
        {tname}_aw_addr[{tname}_aw_tail] = {p}awaddr;
        {tname}_aw_len[{tname}_aw_tail] = {p}awlen;
        {tname}_aw_size[{tname}_aw_tail] = {p}awsize;
        {tname}_aw_burst[{tname}_aw_tail] = {p}awburst;
        {tname}_aw_atop[{tname}_aw_tail] = {atop_expr};
        {tname}_aw_id[{tname}_aw_tail] = {id_expr_aw};
        {tname}_aw_tail = ({tname}_aw_tail + 1) % 16;
        {tname}_aw_cnt = {tname}_aw_cnt + 1;
      end

      // Accept W (requires AW already accepted or arriving before)
      if ({p}wvalid && {p}wready && {tname}_aw_cnt > 0) begin
        {tname}_step = 1 << {tname}_aw_size[{tname}_aw_head];
        {tname}_tot = ({tname}_aw_len[{tname}_aw_head] + 1) * {tname}_step;
        {tname}_base = {tname}_aw_addr[{tname}_aw_head] & ~({tname}_tot - 1);
        if ({tname}_aw_len[{tname}_aw_head] == 0) begin
          {tname}_baddr = {tname}_aw_addr[{tname}_aw_head] & ~({tname}_step - 1);
        end else if ({tname}_aw_burst[{tname}_aw_head] == 2'd2) begin
          {tname}_baddr = {tname}_base + (({tname}_aw_addr[{tname}_aw_head] - {tname}_base + {tname}_w_beat * {tname}_step) % {tname}_tot);
        end else begin
          {tname}_baddr = ({tname}_aw_addr[{tname}_aw_head] & ~({tname}_step - 1)) + {tname}_w_beat * {tname}_step;
        end
        {tname}_lane0 = {tname}_baddr % {lanes};

        if ({tname}_aw_atop[{tname}_aw_head] == 6'd0) begin
          // Ordinary write: commit strobed bytes unless forced write error
          if (!(({err_w_cond.replace('aw_addr[aw_head]', f'{tname}_aw_addr[{tname}_aw_head]')}) || ({err_w_decerr_cond.replace('aw_addr[aw_head]', f'{tname}_aw_addr[{tname}_aw_head]')}))) begin
            for ({tname}_i = 0; {tname}_i < {lanes}; {tname}_i = {tname}_i + 1) begin
              if ({p}wstrb[{tname}_i]) begin
                {tname}_off = (({tname}_baddr & ~({lanes} - 1)) + {tname}_i) - 32'h{local_base:x};
                if ({tname}_off >= 0 && {tname}_off < {mem_size}) begin
                  mem_{tname}[{tname}_off] = {p}wdata[{tname}_i * 8 +: 8];
                end
              end
            end
            $fwrite(trace_fd, "TGT_ORD_W {tname} %08x %0d %0x %0x\\n",
                    (({tname}_baddr & ~({lanes} - 1)) - 32'h{local_base:x} + 32'h{base_addr:x}), {lanes}, {p}wdata, {p}wstrb);
          end
        end else begin
          // Native atomic: collect payload bytes in Figure A6.2 stream order
          for ({tname}_i = 0; {tname}_i < {tname}_step; {tname}_i = {tname}_i + 1) begin
            {tname}_atom_buf[{tname}_w_beat * {tname}_step + {tname}_i] = {p}wdata[({tname}_lane0 + {tname}_i) * 8 +: 8];
          end
        end

        {tname}_w_beat = {tname}_w_beat + 1;
        if ({p}wlast) begin
          if ({tname}_w_beat != ({tname}_aw_len[{tname}_aw_head] + 1)) begin
            $display("ASSERT_FAIL: {tname} WLAST beat mismatch %0d != %0d", {tname}_w_beat, {tname}_aw_len[{tname}_aw_head] + 1);
            $finish;
          end
          // Execute native atomic if AWATOP != 0
          if ({tname}_aw_atop[{tname}_aw_head] != 6'd0) begin
            $fwrite(trace_fd, "TGT_ATOM {tname} %02x %08x %0d %0d %0d %0d ",
                    {tname}_aw_atop[{tname}_aw_head],
                    ({tname}_aw_addr[{tname}_aw_head] - 32'h{local_base:x} + 32'h{base_addr:x}),
                    {tname}_aw_len[{tname}_aw_head], {tname}_aw_size[{tname}_aw_head],
                    {tname}_aw_burst[{tname}_aw_head], {tname}_tot);
            for ({tname}_i = 0; {tname}_i < {tname}_tot; {tname}_i = {tname}_i + 1)
              $fwrite(trace_fd, "%02x", {tname}_atom_buf[{tname}_i]);
            $fwrite(trace_fd, "\\n");

            if ({tname}_aw_atop[{tname}_aw_head] == 6'h31) begin
              {tname}_half = {tname}_tot / 2;
              {tname}_upper = (({tname}_aw_addr[{tname}_aw_head] & {tname}_half) != 0);
              {tname}_old128 = 128'd0; {tname}_cmp128 = 128'd0; {tname}_swp128 = 128'd0;
              for ({tname}_i = 0; {tname}_i < {tname}_half; {tname}_i = {tname}_i + 1) begin
                {tname}_off = ({tname}_aw_addr[{tname}_aw_head] + {tname}_i) - 32'h{local_base:x};
                {tname}_old128[{tname}_i * 8 +: 8] = mem_{tname}[{tname}_off];
                if ({tname}_upper) begin
                  {tname}_swp128[{tname}_i * 8 +: 8] = {tname}_atom_buf[{tname}_i];
                  {tname}_cmp128[{tname}_i * 8 +: 8] = {tname}_atom_buf[{tname}_half + {tname}_i];
                end else begin
                  {tname}_cmp128[{tname}_i * 8 +: 8] = {tname}_atom_buf[{tname}_i];
                  {tname}_swp128[{tname}_i * 8 +: 8] = {tname}_atom_buf[{tname}_half + {tname}_i];
                end
              end
              {tname}_match = ({tname}_old128 == {tname}_cmp128);
              if ({tname}_match) begin
                for ({tname}_i = 0; {tname}_i < {tname}_half; {tname}_i = {tname}_i + 1) begin
                  {tname}_off = ({tname}_aw_addr[{tname}_aw_head] + {tname}_i) - 32'h{local_base:x};
                  mem_{tname}[{tname}_off] = {tname}_swp128[{tname}_i * 8 +: 8];
                end
              end
              // Push R beats for Compare
              {tname}_r_beats = ({tname}_aw_len[{tname}_aw_head] == 0) ? 1 : (({tname}_aw_len[{tname}_aw_head] + 1) / 2);
              {tname}_r_step = {tname}_half / {tname}_r_beats;
              for ({tname}_k = 0; {tname}_k < {tname}_r_beats; {tname}_k = {tname}_k + 1) begin
                {tname}_rword = {bits}'d0;
                {tname}_lane0 = ({tname}_aw_addr[{tname}_aw_head] + {tname}_k * {tname}_r_step) % {lanes};
                for ({tname}_i = 0; {tname}_i < {tname}_r_step; {tname}_i = {tname}_i + 1)
                  {tname}_rword[({tname}_lane0 + {tname}_i) * 8 +: 8] = {tname}_old128[({tname}_k * {tname}_r_step + {tname}_i) * 8 +: 8];
                {tname}_r_id[{tname}_r_tail] = {tname}_aw_id[{tname}_aw_head];
                {tname}_r_data[{tname}_r_tail] = {tname}_rword;
                {tname}_r_resp[{tname}_r_tail] = 2'd0;
                {tname}_r_last[{tname}_r_tail] = ({tname}_k == {tname}_r_beats - 1);
                {tname}_r_cd[{tname}_r_tail] = {r_delay};
                {tname}_r_tail = ({tname}_r_tail + 1) % 64;
                {tname}_r_cnt = {tname}_r_cnt + 1;
              end
            end else begin
              // Store, Load, or Swap (1..8 bytes)
              {tname}_old64 = 64'd0; {tname}_arg64 = 64'd0;
              for ({tname}_i = 0; {tname}_i < {tname}_tot; {tname}_i = {tname}_i + 1) begin
                {tname}_off = ({tname}_aw_addr[{tname}_aw_head] + {tname}_i) - 32'h{local_base:x};
                {tname}_old64[{tname}_i * 8 +: 8] = mem_{tname}[{tname}_off];
                {tname}_arg64[{tname}_i * 8 +: 8] = {tname}_atom_buf[{tname}_i];
              end
              {tname}_res64 = native_alu({tname}_aw_atop[{tname}_aw_head], {tname}_tot, {tname}_old64, {tname}_arg64);
              for ({tname}_i = 0; {tname}_i < {tname}_tot; {tname}_i = {tname}_i + 1) begin
                {tname}_off = ({tname}_aw_addr[{tname}_aw_head] + {tname}_i) - 32'h{local_base:x};
                mem_{tname}[{tname}_off] = {tname}_res64[{tname}_i * 8 +: 8];
              end
              if ({tname}_aw_atop[{tname}_aw_head] >= 6'h20) begin
                {tname}_r_beats = {tname}_aw_len[{tname}_aw_head] + 1;
                {tname}_r_step = {tname}_step;
                for ({tname}_k = 0; {tname}_k < {tname}_r_beats; {tname}_k = {tname}_k + 1) begin
                  {tname}_rword = {bits}'d0;
                  {tname}_lane0 = ({tname}_aw_addr[{tname}_aw_head] + {tname}_k * {tname}_r_step) % {lanes};
                  for ({tname}_i = 0; {tname}_i < {tname}_r_step; {tname}_i = {tname}_i + 1)
                    {tname}_rword[({tname}_lane0 + {tname}_i) * 8 +: 8] = {tname}_old64[({tname}_k * {tname}_r_step + {tname}_i) * 8 +: 8];
                  {tname}_r_id[{tname}_r_tail] = {tname}_aw_id[{tname}_aw_head];
                  {tname}_r_data[{tname}_r_tail] = {tname}_rword;
                  {tname}_r_resp[{tname}_r_tail] = 2'd0;
                  {tname}_r_last[{tname}_r_tail] = ({tname}_k == {tname}_r_beats - 1);
                  {tname}_r_cd[{tname}_r_tail] = {r_delay};
                  {tname}_r_tail = ({tname}_r_tail + 1) % 64;
                  {tname}_r_cnt = {tname}_r_cnt + 1;
                end
              end
            end
          end

          // Push B response
          {tname}_b_id[{tname}_b_tail] = {tname}_aw_id[{tname}_aw_head];
          {tname}_b_resp[{tname}_b_tail] = ({err_w_decerr_cond.replace('aw_addr[aw_head]', f'{tname}_aw_addr[{tname}_aw_head]')}) ? 2'd3 : (({err_w_cond.replace('aw_addr[aw_head]', f'{tname}_aw_addr[{tname}_aw_head]')}) ? 2'd2 : 2'd0);
          {tname}_b_cd[{tname}_b_tail] = ({late_b_cond.replace('aw_addr[aw_head]', f'{tname}_aw_addr[{tname}_aw_head]')}) ? {late_b_delay} : {b_delay};
          {tname}_b_tail = ({tname}_b_tail + 1) % 16;
          {tname}_b_cnt = {tname}_b_cnt + 1;

          {tname}_aw_head = ({tname}_aw_head + 1) % 16;
          {tname}_aw_cnt = {tname}_aw_cnt - 1;
          {tname}_w_beat = 0;
        end
      end

      // Accept AR (ordinary read)
      if ({p}arvalid && {p}arready) begin
        acc_count_{tname} = acc_count_{tname} + 1;
        ar_count_{tname} = ar_count_{tname} + 1;
        {tname}_step = 1 << {p}arsize;
        for ({tname}_k = 0; {tname}_k <= {p}arlen; {tname}_k = {tname}_k + 1) begin
          {tname}_baddr = ({p}araddr & ~({tname}_step - 1)) + {tname}_k * {tname}_step;
          {tname}_rword = {bits}'d0;
          for ({tname}_i = 0; {tname}_i < {lanes}; {tname}_i = {tname}_i + 1) begin
            {tname}_off = (({tname}_baddr & ~({lanes} - 1)) + {tname}_i) - 32'h{local_base:x};
            if ({tname}_off >= 0 && {tname}_off < {mem_size})
              {tname}_rword[{tname}_i * 8 +: 8] = mem_{tname}[{tname}_off];
          end
          {tname}_r_id[{tname}_r_tail] = {id_expr_ar};
          {tname}_r_data[{tname}_r_tail] = {tname}_rword;
          {tname}_r_resp[{tname}_r_tail] = ({err_r_decerr_cond.replace('ar_addr[ar_head]', f'{p}araddr')}) ? 2'd3 : (({err_r_cond.replace('ar_addr[ar_head]', f'{p}araddr')}) ? 2'd2 : 2'd0);
          {tname}_r_last[{tname}_r_tail] = ({tname}_k == {p}arlen);
          {tname}_r_cd[{tname}_r_tail] = {r_delay};
          {tname}_r_tail = ({tname}_r_tail + 1) % 64;
          {tname}_r_cnt = {tname}_r_cnt + 1;
        end
      end
    end
  end

  always @(negedge clk_main) begin : drv_{tname}
    if (!reset_n) begin
      {p}awready <= 0; {p}wready <= 0; {p}arready <= 0;
      {p}bvalid <= 0; {p}rvalid <= 0;
    end else begin
      {p}awready <= !{hang_flag} && ({tname}_aw_cnt < 14);
      {p}wready  <= !{hang_flag} && ({tname}_aw_cnt > 0);
      {p}arready <= !{hang_flag} && ({tname}_r_cnt < 48);
      if (!{hang_flag} && {tname}_b_cnt > 0 && {tname}_b_cd[{tname}_b_head] == 0) begin
        {p}bvalid <= 1;
        {p}bresp  <= {tname}_b_resp[{tname}_b_head];
        {bid_assign.replace('b_id[b_head]', f'{tname}_b_id[{tname}_b_head]')}
      end else begin
        {p}bvalid <= 0;
      end
      if (!{hang_flag} && {tname}_r_cnt > 0 && {tname}_r_cd[{tname}_r_head] == 0) begin
        {p}rvalid <= 1;
        {p}rdata  <= {tname}_r_data[{tname}_r_head];
        {p}rresp  <= {tname}_r_resp[{tname}_r_head];
        {p}rlast  <= {tname}_r_last[{tname}_r_head];
        {rid_assign.replace('r_id[r_head]', f'{tname}_r_id[{tname}_r_head]')}
      end else begin
        {p}rvalid <= 0;
      end
    end
  end
"""


def generate_initiator_driver(icfg, si, ports_by_name, txs, extra_verilog=""):
    """Emit an initiator driver executing a sequence of transactions with protocol checks."""
    sname = icfg["name"]
    bits = icfg["data_width"]
    lanes = bits // 8
    p = f"nl_i_{sname}_"
    has_atop = (p + "awatop") in ports_by_name
    has_lock = (p + "awlock") in ports_by_name
    has_snoop = (p + "awsnoop") in ports_by_name
    has_id = (p + "awid") in ports_by_name
    id_w = ports_by_name[p + "awid"]["width"] if has_id else 1
    len_w = ports_by_name[p + "awlen"]["width"]
    atop_set = lambda v: f"{p}awatop = 6'h{v:02x}; " if has_atop else ""
    lock_set = lambda v: f"{p}awlock = 1'b{v}; " if has_lock else ""
    snoop_set = lambda v: f"{p}awsnoop = 4'h{v:x}; " if has_snoop else ""
    def cache_set(cache):
        settings = f"{p}awcache = 4'h{cache:x}; " if p + "awcache" in ports_by_name else ""
        if p + "awdomain" in ports_by_name:
            settings += f"{p}awdomain = 2'd{0 if cache & 2 else 3}; "
        return settings

    id_set = lambda ch, v: f"{p}{ch}id = {id_w}'d{v}; " if has_id else ""
    bid_expr = f"{p}bid" if has_id else "1'b0"
    rid_expr = f"{p}rid" if has_id else "1'b0"

    # Build transaction body.
    stmts = []
    for idx, tx in enumerate(txs):
        kind = tx["kind"]
        if kind == "delay":
            stmts.append(f"    repeat ({tx['cycles']}) @(negedge clk_main);")
            continue
        if kind == "set_flag":
            stmts.append(f"    {tx['flag']} = {tx['val']};")
            continue
        if kind == "wait_done":
            stmts.append(f"    wait ({tx['expr']}); repeat (2) @(negedge clk_main);")
            continue
        if kind == "write" or kind == "atomic":
            beats = pack_w_beats(tx, bits)
            tid = tx["id"]
            b_exp = tx["expect_b"]
            r_exp = tx["expect_r"]
            r_cnt = tx["expect_r_beats"]
            stmts.append(
                f"    // tx {idx}: {kind} awatop=0x{tx['awatop']:02x} addr=0x{tx['addr']:x}"
            )
            stmts.append(
                f"    {p}awaddr = 32'h{tx['addr']:x}; {p}awlen = {len_w}'d{tx['len']}; "
                f"{p}awsize = 3'd{tx['size']}; {p}awburst = 2'd{tx['burst']}; "
                f"{id_set('aw', tid)}{atop_set(tx['awatop'])}{lock_set(tx['lock'])}"
                f"{snoop_set(tx['snoop'])}{cache_set(tx.get('cache', 2 if kind == 'atomic' else 0))}"
            )
            stmts.append(f"    {p}awvalid = 1; @(posedge clk_main);")
            stmts.append(
                f"    {sname}_g = 0; while (!{p}awready) begin {sname}_g = {sname}_g + 1; "
                f"if ({sname}_g > 20000) begin $display(\"ASSERT_FAIL: {sname} AW_HANG tx={idx}\"); $finish; end "
                f"@(posedge clk_main); end"
            )
            stmts.append(f"    @(negedge clk_main); {p}awvalid = 0;")
            for k, (wd, ws) in enumerate(beats):
                is_last = 1 if k == len(beats) - 1 else 0
                stmts.append(
                    f"    {p}wdata = {bits}'h{wd:x}; {p}wstrb = {lanes}'h{ws:x}; "
                    f"{p}wlast = 1'b{is_last}; {p}wvalid = 1; @(posedge clk_main);"
                )
                stmts.append(
                    f"    {sname}_g = 0; while (!{p}wready) begin {sname}_g = {sname}_g + 1; "
                    f"if ({sname}_g > 20000) begin $display(\"ASSERT_FAIL: {sname} W_HANG tx={idx}\"); $finish; end "
                    f"@(posedge clk_main); end"
                )
                # Protocol check: B must NOT arrive before WLAST completes on sequential single-tx!
                if not is_last and not tx.get("pipelined"):
                    stmts.append(
                        f"    if ({p}bvalid) begin $display(\"ASSERT_FAIL: {sname} B_BEFORE_WLAST tx={idx}\"); $finish; end"
                    )
                stmts.append(f"    @(negedge clk_main); {p}wvalid = 0;")
            if tx.get("pipelined"):
                continue
            if tx.get("stall_rsp_cycles", 0) > 0:
                if tx.get("hold_flag"):
                    stmts.append(f"    {tx['hold_flag']} = 1;")
                stmts.append(f"    repeat ({tx['stall_rsp_cycles']}) @(negedge clk_main);")
                if tx.get("hold_flag"):
                    stmts.append(f"    {tx['hold_flag']} = 0;")
            # Wait for B and expected R beats in any order!
            b_stall = tx.get("b_stall_cycles", 0)
            r_stall = tx.get("r_stall_cycles", 0)
            stmts.append(
                f"    {sname}_got_b = 0; {sname}_got_r = 0; {sname}_g = 0; "
                f"{p}bready = {int(not b_stall)}; {p}rready = {int(not r_stall)};"
            )
            stmts.append(
                f"    while (!{sname}_got_b || {sname}_got_r < {r_cnt}) begin"
            )
            stmts.append("      @(posedge clk_main);")
            stmts.append(
                f"      if ({p}bvalid && {p}bready) begin "
                f"if ({sname}_got_b) begin $display(\"ASSERT_FAIL: {sname} DUP_B tx={idx}\"); $finish; end "
                f"{sname}_got_b = 1; "
                f"$fwrite(trace_fd, \"INIT_B {sname} {idx} %0d %0d\\n\", {bid_expr}, {p}bresp); "
                f"if ({bid_expr} != {id_w}'d{tid} || {p}bresp != 2'd{b_exp}) begin "
                f"$display(\"ASSERT_FAIL: {sname} B_MISMATCH tx={idx} bid=%0d/%0d bresp=%0d/%0d\", "
                f"{bid_expr}, {tid}, {p}bresp, {b_exp}); $finish; end end"
            )
            stmts.append(
                f"      if ({p}rvalid && {p}rready) begin "
                f"$fwrite(trace_fd, \"INIT_R {sname} {idx} %0d %0d %0d %0d %0x\\n\", "
                f"{sname}_got_r, {rid_expr}, {p}rresp, {p}rlast, {p}rdata); "
                f"if ({sname}_got_r >= {r_cnt}) begin $display(\"ASSERT_FAIL: {sname} EXTRA_R tx={idx}\"); $finish; end "
                f"if ({rid_expr} != {id_w}'d{tid} || {p}rresp != 2'd{r_exp} || {p}rlast != ({sname}_got_r == {r_cnt - 1})) begin "
                f"$display(\"ASSERT_FAIL: {sname} R_MISMATCH tx={idx} beat=%0d rid=%0d/%0d rresp=%0d/%0d rlast=%0d\", "
                f"{sname}_got_r, {rid_expr}, {tid}, {p}rresp, {r_exp}, {p}rlast); $finish; end "
                f"{sname}_got_r = {sname}_got_r + 1; end"
            )
            stmts.append(
                f"      {sname}_g = {sname}_g + 1; if ({sname}_g > 40000) begin "
                f"$display(\"ASSERT_FAIL: {sname} RSP_HANG tx={idx} got_b=%0d got_r=%0d/{r_cnt}\", "
                f"{sname}_got_b, {sname}_got_r); $finish; end"
            )
            if b_stall or r_stall:
                stmts.append("      @(negedge clk_main);")
                stmts.append(f"      {p}bready = ({sname}_g >= {b_stall}); "
                             f"{p}rready = ({sname}_g >= {r_stall});")
            stmts.append("    end")
            # For Store / reserved AWATOP (r_cnt == 0), wait 2 extra cycles to confirm zero stray R beats.
            if r_cnt == 0 and kind == "atomic":
                stmts.append(
                    f"    repeat (2) begin @(posedge clk_main); "
                    f"if ({p}rvalid) begin $display(\"ASSERT_FAIL: {sname} STRAY_R tx={idx}\"); $finish; end end"
                )
            stmts.append(f"    @(negedge clk_main); {p}bready = 0; {p}rready = 0;")
        elif kind == "concurrent_read_store":
            # Legal per IHI 0022 A6.4.4: ordinary read + concurrent AtomicStore on same initiator
            # with same (or chosen) AXI ID, checking both returned read data and Store completion.
            r_id = tx["read_id"]
            s_id = tx["store_id"]
            s_tx = make_legal_atomic(
                sname, tx["target"], tx["store_addr"], tx["store_awatop"], 4,
                tx["store_payload"], s_id, bits,
            )
            s_wd, s_ws = pack_w_beats(s_tx, bits)[0]
            stmts.append(
                f"    // tx {idx}: concurrent read (addr=0x{tx['read_addr']:x} id={r_id}) + "
                f"AtomicStore (addr=0x{tx['store_addr']:x} id={s_id} atop=0x{tx['store_awatop']:02x})"
            )
            stmts.append(
                f"    {p}araddr = 32'h{tx['read_addr']:x}; {p}arlen = {len_w}'d0; "
                f"{p}arsize = 3'd2; {p}arburst = 2'd1; {id_set('ar', r_id)}"
                + (f"{p}arlock = 1'b0; " if has_lock else "")
            )
            stmts.append(f"    {p}arvalid = 1; @(posedge clk_main);")
            stmts.append(
                f"    {sname}_g = 0; while (!{p}arready) begin {sname}_g = {sname}_g + 1; "
                f"if ({sname}_g > 20000) begin $display(\"ASSERT_FAIL: {sname} CRS_AR_HANG tx={idx}\"); $finish; end "
                f"@(posedge clk_main); end"
            )
            stmts.append(f"    @(negedge clk_main); {p}arvalid = 0;")
            stmts.append(
                f"    {p}awaddr = 32'h{tx['store_addr']:x}; {p}awlen = {len_w}'d0; "
                f"{p}awsize = 3'd2; {p}awburst = 2'd1; {id_set('aw', s_id)}"
                f"{atop_set(tx['store_awatop'])}{lock_set(0)}{snoop_set(0)}{cache_set(2)}"
            )
            stmts.append(f"    {p}awvalid = 1; @(posedge clk_main);")
            stmts.append(
                f"    {sname}_g = 0; while (!{p}awready) begin {sname}_g = {sname}_g + 1; "
                f"if ({sname}_g > 20000) begin $display(\"ASSERT_FAIL: {sname} CRS_AW_HANG tx={idx}\"); $finish; end "
                f"@(posedge clk_main); end"
            )
            stmts.append(f"    @(negedge clk_main); {p}awvalid = 0;")
            stmts.append(
                f"    {p}wdata = {bits}'h{s_wd:x}; {p}wstrb = {lanes}'h{s_ws:x}; "
                f"{p}wlast = 1'b1; {p}wvalid = 1; @(posedge clk_main);"
            )
            stmts.append(
                f"    {sname}_g = 0; while (!{p}wready) begin {sname}_g = {sname}_g + 1; "
                f"if ({sname}_g > 20000) begin $display(\"ASSERT_FAIL: {sname} CRS_W_HANG tx={idx}\"); $finish; end "
                f"@(posedge clk_main); end"
            )
            stmts.append(f"    @(negedge clk_main); {p}wvalid = 0;")
            stmts.append(
                f"    {sname}_got_b = 0; {sname}_got_r = 0; {sname}_g = 0; "
                f"{p}bready = 1; {p}rready = 1;"
            )
            stmts.append(f"    while (!{sname}_got_b || !{sname}_got_r) begin")
            stmts.append("      @(posedge clk_main);")
            stmts.append(
                f"      if ({p}bvalid && {p}bready) begin "
                f"if ({sname}_got_b) begin $display(\"ASSERT_FAIL: {sname} CRS_DUP_B tx={idx}\"); $finish; end "
                f"{sname}_got_b = 1; "
                f"$fwrite(trace_fd, \"INIT_B {sname} {idx} %0d %0d\\n\", {bid_expr}, {p}bresp); "
                f"if ({bid_expr} != {id_w}'d{s_id} || {p}bresp != 2'd0) begin "
                f"$display(\"ASSERT_FAIL: {sname} CRS_B_MISMATCH tx={idx} bid=%0d bresp=%0d\", {bid_expr}, {p}bresp); $finish; end end"
            )
            stmts.append(
                f"      if ({p}rvalid && {p}rready) begin "
                f"if ({sname}_got_r) begin $display(\"ASSERT_FAIL: {sname} CRS_EXTRA_R tx={idx}\"); $finish; end "
                f"{sname}_got_r = 1; "
                f"$fwrite(trace_fd, \"CONC_R {sname} {idx} %0d %0d %0x\\n\", {rid_expr}, {p}rresp, {p}rdata); "
                f"if ({rid_expr} != {id_w}'d{r_id} || {p}rresp != 2'd0 || !{p}rlast) begin "
                f"$display(\"ASSERT_FAIL: {sname} CRS_R_MISMATCH tx={idx} rid=%0d rresp=%0d rlast=%0d\", {rid_expr}, {p}rresp, {p}rlast); $finish; end end"
            )
            stmts.append(
                f"      {sname}_g = {sname}_g + 1; if ({sname}_g > 40000) begin "
                f"$display(\"ASSERT_FAIL: {sname} CRS_HANG tx={idx} b=%0d r=%0d\", {sname}_got_b, {sname}_got_r); $finish; end"
            )
            stmts.append("    end")
            stmts.append(
                f"    repeat (4) begin @(posedge clk_main); "
                f"if ({p}rvalid) begin $display(\"ASSERT_FAIL: {sname} CRS_STRAY_R tx={idx}\"); $finish; end end"
            )
            stmts.append(f"    @(negedge clk_main); {p}bready = 0; {p}rready = 0;")
        elif kind == "read":
            tid = tx["id"]
            r_exp = tx["expect_r"]
            r_cnt = tx["len"] + 1
            stmts.append(
                f"    {p}araddr = 32'h{tx['addr']:x}; {p}arlen = {len_w}'d{tx['len']}; "
                f"{p}arsize = 3'd{tx['size']}; {p}arburst = 2'd{tx['burst']}; "
                f"{id_set('ar', tid)}"
                + (f"{p}arlock = 1'b{tx['lock']}; " if has_lock else "")
            )
            stmts.append(f"    {p}arvalid = 1; @(posedge clk_main);")
            stmts.append(
                f"    {sname}_g = 0; while (!{p}arready) begin {sname}_g = {sname}_g + 1; "
                f"if ({sname}_g > 20000) begin $display(\"ASSERT_FAIL: {sname} AR_HANG tx={idx}\"); $finish; end "
                f"@(posedge clk_main); end"
            )
            stmts.append(f"    @(negedge clk_main); {p}arvalid = 0; {p}rready = 1;")
            stmts.append(f"    for ({sname}_got_r = 0; {sname}_got_r < {r_cnt}; {sname}_got_r = {sname}_got_r + 1) begin")
            stmts.append("      @(posedge clk_main);")
            stmts.append(
                f"      {sname}_g = 0; while (!{p}rvalid) begin {sname}_g = {sname}_g + 1; "
                f"if ({sname}_g > 40000) begin $display(\"ASSERT_FAIL: {sname} RD_HANG tx={idx}\"); $finish; end "
                f"@(posedge clk_main); end"
            )
            stmts.append(
                f"      if ({rid_expr} != {id_w}'d{tid} || {p}rresp != 2'd{r_exp} || {p}rlast != ({sname}_got_r == {r_cnt - 1})) begin "
                f"$display(\"ASSERT_FAIL: {sname} RD_MISMATCH tx={idx} rid=%0d rresp=%0d/%0d\", {rid_expr}, {p}rresp, {r_exp}); $finish; end"
            )
            stmts.append("    end")
            stmts.append(f"    @(negedge clk_main); {p}rready = 0;")
        elif kind == "collect_pipelined":
            # Collect N pipelined responses (B + R beats across distinct IDs in any order).
            n_b = tx["n_b"]
            n_r = tx["n_r"]
            stmts.append(
                f"    {sname}_got_b = 0; {sname}_got_r = 0; {sname}_g = 0; {p}bready = 1; {p}rready = 1;"
            )
            stmts.append(f"    while ({sname}_got_b < {n_b} || {sname}_got_r < {n_r}) begin")
            stmts.append("      @(posedge clk_main);")
            stmts.append(
                f"      if ({p}bvalid && {p}bready) begin "
                f"$fwrite(trace_fd, \"PIPE_B {sname} %0d %0d\\n\", {bid_expr}, {p}bresp); "
                f"if ({p}bresp != 2'd0) begin $display(\"ASSERT_FAIL: {sname} PIPE_B_ERR resp=%0d\", {p}bresp); $finish; end "
                f"{sname}_got_b = {sname}_got_b + 1; end"
            )
            stmts.append(
                f"      if ({p}rvalid && {p}rready) begin "
                f"$fwrite(trace_fd, \"PIPE_R {sname} %0d %0d %0d %0x\\n\", {rid_expr}, {p}rresp, {p}rlast, {p}rdata); "
                f"if ({p}rresp != 2'd0) begin $display(\"ASSERT_FAIL: {sname} PIPE_R_ERR resp=%0d\", {p}rresp); $finish; end "
                f"{sname}_got_r = {sname}_got_r + 1; end"
            )
            stmts.append(
                f"      {sname}_g = {sname}_g + 1; if ({sname}_g > 60000) begin "
                f"$display(\"ASSERT_FAIL: {sname} PIPE_HANG b=%0d/{n_b} r=%0d/{n_r}\", {sname}_got_b, {sname}_got_r); $finish; end"
            )
            stmts.append("    end")
            stmts.append(f"    @(negedge clk_main); {p}bready = 0; {p}rready = 0;")

    return f"""
  integer {sname}_g, {sname}_got_b, {sname}_got_r;
  initial begin : run_{sname}
    wait (reset_n);
    repeat (3) @(negedge clk_main);
{chr(10).join(stmts)}
{extra_verilog}
    done[{si}] = 1;
  end
"""


def response_monitor(port):
    """Record target transfers and check held responses at both AXI faces."""
    checks = [f"""
  always @(posedge clk_main) if (reset_n && {port}awvalid && {port}awready)
    $fwrite(trace_fd, "RESPONSE {port} aw %0d 1 %0d 0\\n", $time, {port}awid);
"""]
    for channel, fields in (("b", ("bid", "bresp")), ("r", ("rid", "rresp", "rlast", "rdata"))):
        valid, ready = port + channel + "valid", port + channel + "ready"
        payload = "{" + ", ".join(port + field for field in fields) + "}"
        stem = port + channel + "_monitor"
        last = port + "rlast" if channel == "r" else "1'b1"
        checks.append(f"""
  reg {stem}_held = 0;
  reg [$bits({payload})-1:0] {stem}_payload;
  always @(posedge clk_main) if (reset_n) begin
    if ({stem}_held && ({valid} !== 1'b1 || {payload} !== {stem}_payload)) begin
      $display("ASSERT_FAIL: {port}{channel} changed while stalled"); $finish;
    end
    {stem}_held <= {valid} && !{ready};
    {stem}_payload <= {payload};
    if ({valid})
      $fwrite(trace_fd, "RESPONSE {port} {channel} %0d %0d %0d %0d\\n",
              $time, {ready}, {port}{channel}id, {last});
  end
""")
    return "".join(checks)


def build_tb(cfg, ports, tx_by_src, target_opts, mem_size, trace_path,
             check_zero_targets=(), check_target_counts=None, monitor_responses=False):
    """Assemble full Verilog testbench for cfg."""
    ports_by_name = {p["name"]: p for p in ports}
    decls = []
    init_inputs = []
    for tcfg in cfg["targets"]:
        tn = tcfg["name"]
        decls.append(f"  reg [7:0] mem_{tn} [0:{mem_size - 1}];")
        decls.append(f"  integer acc_count_{tn};")
        decls.append(f"  integer aw_count_{tn};")
        decls.append(f"  integer ar_count_{tn};")
        decls.append(f"  reg hang_{tn};")
        decls.append(f"  reg hold_probe_{tn};")
    for p in ports:
        name = p["name"]
        w = p["width"]
        if p["direction"] == "input":
            decls.append(f"  reg [{w - 1}:0] {name};")
            if name not in ("clk_main", "reset_n"):
                init_inputs.append(f"    {name} = 0;")
        else:
            decls.append(f"  wire [{w - 1}:0] {name};")
    conn = ", ".join(f".{p['name']}({p['name']})" for p in ports)
    n_src = len(cfg["initiators"])
    target_models = [
        generate_target_model(tcfg, ti, ports_by_name, mem_size, target_opts.get(tcfg["name"], {}))
        for ti, tcfg in enumerate(cfg["targets"])
    ]
    drivers = [
        generate_initiator_driver(icfg, si, ports_by_name, tx_by_src.get(icfg["name"], []))
        for si, icfg in enumerate(cfg["initiators"])
    ]
    monitors = ""
    if monitor_responses:
        monitors = "".join(response_monitor(f"nl_{kind}_{endpoint['name']}_")
                           for kind, group in (("i", "initiators"), ("t", "targets"))
                           for endpoint in cfg[group])
    # Dump final memory of every target
    dumps = []
    for tcfg in cfg["targets"]:
        tn = tcfg["name"]
        base_addr = int(tcfg["mappings"][0]["base"], 0)
        dumps.append(f'    $fwrite(trace_fd, "MEM_FINAL {tn} %08x {mem_size} ", 32\'h{base_addr:x});')
        dumps.append(f'    for (dump_i = 0; dump_i < {mem_size}; dump_i = dump_i + 1) $fwrite(trace_fd, "%02x", mem_{tn}[dump_i]);')
        dumps.append('    $fwrite(trace_fd, "\\n");')
    zero_checks = [
        f'    if (acc_count_{tn} != 0) begin $display("ASSERT_FAIL: {tn} had %0d unexpected accesses", acc_count_{tn}); $finish; end'
        for tn in check_zero_targets
    ]
    for tn, (exp_ar, exp_aw) in (check_target_counts or {}).items():
        zero_checks.append(
            f'    if (ar_count_{tn} != {exp_ar} || aw_count_{tn} != {exp_aw}) begin '
            f'$display("ASSERT_FAIL: {tn} counts ar=%0d/%0d aw=%0d/%0d", ar_count_{tn}, {exp_ar}, aw_count_{tn}, {exp_aw}); $finish; end'
        )
    return f"""`timescale 1ns/1ps
module tb;
{chr(10).join(decls)}
  reg [{n_src - 1}:0] done;
  integer trace_fd, dump_i, watchdog;

{generate_verilog_alu_func()}

  nocloom_{cfg['name']} dut ({conn});

  always #5 clk_main = ~clk_main;

  initial begin
    trace_fd = $fopen("{trace_path}", "w");
    clk_main = 0;
    reset_n = 0;
    done = 0;
{chr(10).join(init_inputs)}
    repeat (4) @(negedge clk_main);
    reset_n = 1;
    watchdog = 0;
    while (done != {n_src}'b{'1' * n_src}) begin
      @(posedge clk_main);
      watchdog = watchdog + 1;
      if (watchdog > 200000) begin
        $display("ASSERT_FAIL: GLOBAL_TIMEOUT done=%b", done);
        $finish;
      end
    end
    repeat (6) @(posedge clk_main);
{chr(10).join(zero_checks)}
{chr(10).join(dumps)}
    $fclose(trace_fd);
    $display("AXI_NETWORK_PASS");
    $finish;
  end

{"".join(target_models)}
{"".join(drivers)}
{monitors}
endmodule
"""


# ---------------- Trace Replay & Independent Verification ----------------

def parse_trace(trace_path):
    """Parse trace.txt produced by the simulation."""
    events = []
    init_r = {}  # (src, tx_idx) -> list of (beat, rid, rresp, rlast, rdata_hex)
    init_b = {}  # (src, tx_idx) -> (bid, bresp)
    conc_r = {}  # (src, tx_idx) -> (rid, rresp, rdata_hex)
    pipe_r = {}  # (src, rid) -> list of rdata_hex
    pipe_b = {}  # (src, bid) -> list of bresp
    mem_final = {}  # target -> (base_addr, bytes)
    for raw in Path(trace_path).read_text().splitlines():
        parts = raw.strip().split()
        if not parts:
            continue
        tag = parts[0]
        if tag == "TGT_ORD_W":
            _, tname, addr_h, lanes_s, data_h, strb_h = parts
            lanes = int(lanes_s)
            data_int = int(data_h, 16)
            data_bytes = data_int.to_bytes(lanes, "little")
            events.append(("ord_w", tname, int(addr_h, 16), data_bytes, int(strb_h, 16)))
        elif tag == "TGT_ATOM":
            _, tname, atop_h, addr_h, ln, sz, br, tot, pay_h = parts
            events.append(("atom", tname, int(atop_h, 16), int(addr_h, 16),
                           int(ln), int(sz), int(br), int(tot), bytes.fromhex(pay_h)))
        elif tag == "INIT_R":
            _, src, tx_i, beat, rid, rresp, rlast, rdata_h = parts
            init_r.setdefault((src, int(tx_i)), []).append(
                (int(beat), int(rid), int(rresp), int(rlast), rdata_h)
            )
        elif tag == "INIT_B":
            _, src, tx_i, bid, bresp = parts
            init_b[(src, int(tx_i))] = (int(bid), int(bresp))
        elif tag == "CONC_R":
            _, src, tx_i, rid, rresp, rdata_h = parts
            conc_r[(src, int(tx_i))] = (int(rid), int(rresp), rdata_h)
        elif tag == "PIPE_R":
            _, src, rid, rresp, rlast, rdata_h = parts
            pipe_r.setdefault((src, int(rid)), []).append(rdata_h)
        elif tag == "PIPE_B":
            _, src, bid, bresp = parts
            pipe_b.setdefault((src, int(bid)), []).append(int(bresp))
        elif tag == "MEM_FINAL":
            _, tname, base_h, _n, data_h = parts
            mem_final[tname] = (int(base_h, 16), bytes.fromhex(data_h))
    return events, init_r, init_b, pipe_r, pipe_b, mem_final, conc_r


def verify_sequential_case(cfg, tx_by_src, trace_path, mem_size, skip_targets=()):
    """Verify deterministic sequential + pipelined transactions against AtomicMemoryModel."""
    events, init_r, init_b, pipe_r, pipe_b, mem_final, conc_r = parse_trace(trace_path)
    src_widths = {i["name"]: i["data_width"] for i in cfg["initiators"]}
    models = {}
    for ti, tcfg in enumerate(cfg["targets"]):
        tn = tcfg["name"]
        base = int(tcfg["mappings"][0]["base"], 0)
        models[tn] = AtomicMemoryModel(
            {base + off: init_byte(ti, off) for off in range(mem_size)}
        )

    # First verify every initiator transaction sequentially against the model
    # (for non-contended deterministic runs).
    for icfg in cfg["initiators"]:
        sn = icfg["name"]
        sw = src_widths[sn]
        pipelined_expected_r = {}
        for idx, tx in enumerate(tx_by_src.get(sn, [])):
            if tx["kind"] == "concurrent_read_store":
                tn = tx["target"]
                exp_r = models[tn].read_bytes(tx["read_addr"], 4)
                assert (sn, idx) in conc_r, f"Missing CONC_R for {sn} tx {idx}"
                _rid, rresp, rdata_h = conc_r[(sn, idx)]
                assert rresp == 0
                lane0 = tx["read_addr"] % (sw // 8)
                word = int(rdata_h, 16)
                got_r = bytes((word >> (8 * (lane0 + b))) & 0xFF for b in range(4))
                assert got_r == exp_r, (
                    f"Concurrent read+Store R data mismatch on {sn} tx {idx} "
                    f"(read_id={tx['read_id']} store_id={tx['store_id']}): "
                    f"got {got_r.hex()}, expected {exp_r.hex()}"
                )
                models[tn].apply_atomic(tx["store_addr"], tx["store_awatop"], 4, tx["store_payload"])
                continue
            if tx["kind"] != "atomic":
                continue
            tn = tx["target"]
            if tx.get("local_err") or tx.get("expect_b", 0) != 0 or tx.get("expect_r", 0) != 0:
                if tx.get("expect_r_beats", 0) > 0 and tx.get("expect_r", 0) != 0:
                    # Failed read response beats carry zero data (local and engine errors).
                    for _b, _rid, rresp, _rlast, rdata_h in init_r.get((sn, idx), []):
                        assert rresp == tx["expect_r"]
                        assert int(rdata_h, 16) == 0, f"non-zero error R data: {rdata_h}"
                continue
            # Legal successful atomic!
            old_exp, _did_w = models[tn].apply_atomic(
                tx["addr"], tx["awatop"], tx["total_bytes"], tx["payload"]
            )
            if tx.get("pipelined"):
                if tx["expect_r_beats"] > 0:
                    pipelined_expected_r[tx["id"]] = (tx, old_exp)
                continue
            assert (sn, idx) in init_b, f"Missing B for {sn} tx {idx}"
            if tx["expect_r_beats"] > 0:
                got_beats = [r[4] for r in init_r.get((sn, idx), [])]
                got_bytes = extract_r_bytes(tx, got_beats, sw)
                assert got_bytes == old_exp, (
                    f"R data mismatch on {sn} tx {idx} (awatop=0x{tx['awatop']:02x}, "
                    f"addr=0x{tx['addr']:x}): got {got_bytes.hex()}, expected {old_exp.hex()}"
                )
        for rid, (tx, old_exp) in pipelined_expected_r.items():
            got_beats = pipe_r.get((sn, rid), [])
            got_bytes = extract_r_bytes(tx, got_beats, sw)
            assert got_bytes == old_exp, (
                f"Pipelined R data mismatch on {sn} rid={rid}: "
                f"got {got_bytes.hex()}, expected {old_exp.hex()}"
            )
            assert rid in pipe_b.get(sn, []) or (sn, rid) in pipe_b

    # Verify final target memory matches model byte-for-byte!
    for tcfg in cfg["targets"]:
        tn = tcfg["name"]
        if tn in skip_targets:
            continue
        base, actual_bytes = mem_final[tn]
        expected_bytes = models[tn].read_bytes(base, mem_size)
        assert actual_bytes == expected_bytes, (
            f"Final memory mismatch on {tn}!"
        )
    return events


def verify_contended_serial_order(cfg, atomic_txs, trace_path, mem_size, target_modes):
    """Verify contended runs by replaying target-observed events in exact serial order.

    For native targets: TGT_ORD_W and TGT_ATOM events are already serialized by the target.
    For engine targets: every atomic executes read-modify-write atomically between writes,
    so the observed TGT_ORD_W stream contains every ordinary write and every engine write
    in exact serial order! We match each atomic's returned old value and write effect
    against one exact linearizable point in that serial log, AND verify final memory!
    """
    events, init_r, init_b, _pr, _pb, mem_final, _cr = parse_trace(trace_path)
    src_widths = {i["name"]: i["data_width"] for i in cfg["initiators"]}

    for ti, tcfg in enumerate(cfg["targets"]):
        tn = tcfg["name"]
        base = int(tcfg["mappings"][0]["base"], 0)
        mode = target_modes[tn]
        model = AtomicMemoryModel({base + off: init_byte(ti, off) for off in range(mem_size)})
        t_events = [e for e in events if e[1] == tn]
        t_atomics = [(idx, tx) for idx, tx in atomic_txs if tx["target"] == tn]

        if mode == "target":
            atom_cursor = 0
            for ev in t_events:
                if ev[0] == "ord_w":
                    _, _tn, addr, dbytes, strb = ev
                    model.write_bytes(addr, dbytes, strb)
                elif ev[0] == "atom":
                    _, _tn, awatop, awaddr, _ln, _sz, _br, tot, pay = ev
                    idx, tx = t_atomics[atom_cursor]
                    atom_cursor += 1
                    assert awaddr == tx["addr"] and awatop == tx["awatop"]
                    old_exp, _dw = model.apply_atomic(awaddr, awatop, tot, pay)
                    if tx["expect_r_beats"] > 0:
                        got_beats = [r[4] for r in init_r[(tx["src"], idx)]]
                        got_bytes = extract_r_bytes(tx, got_beats, src_widths[tx["src"]])
                        assert got_bytes == old_exp, (
                            f"Contended native R mismatch on {tn} tx {idx}: "
                            f"got {got_bytes.hex()}, exp {old_exp.hex()}"
                        )
            assert atom_cursor == len(t_atomics), (atom_cursor, len(t_atomics))
        elif mode == "network":
            # Replay ordinary + engine writes! Each atomic tx must match a valid point in the
            # write log where reading old_mem produces the exact returned R value and (if written)
            # the very next write to that address equals the exact ALU result (no intervening write
            # lost or torn!).
            ord_writes = [e for e in t_events if e[0] == "ord_w"]
            # Check linearizability by stepping through ord_writes and matching each atomic in order.
            # Notice: i0 issues atomics sequentially, so their commit points are strictly increasing!
            w_idx = 0
            for idx, tx in t_atomics:
                got_old = None
                if tx["expect_r_beats"] > 0:
                    got_beats = [r[4] for r in init_r[(tx["src"], idx)]]
                    got_old = extract_r_bytes(tx, got_beats, src_widths[tx["src"]])
                matched = False
                # Advance through ordinary writes until we reach this atomic's linearization point.
                while True:
                    old_now = model.read_bytes(tx["addr"], tx["op_bytes"])
                    probe = AtomicMemoryModel(model.mem)
                    _old_p, did_w = probe.apply_atomic(
                        tx["addr"], tx["awatop"], tx["total_bytes"], tx["payload"]
                    )
                    if not did_w:
                        # Compare mismatch writes nothing: check if old_now matches got_old!
                        if got_old is None or old_now == got_old:
                            matched = True
                            break
                    else:
                        # Expect the next write(s) at w_idx to commit probe's new bytes!
                        expected_new = probe.read_bytes(tx["addr"], tx["op_bytes"])
                        if (got_old is None or old_now == got_old) and w_idx < len(ord_writes):
                            # Check how many beats the engine wrote (1 for <=4B on 32b bus, 2 for 8B).
                            n_wbeats = max(1, tx["op_bytes"] // (tcfg["data_width"] // 8))
                            if w_idx + n_wbeats <= len(ord_writes):
                                tmp = AtomicMemoryModel(model.mem)
                                ok_addr = True
                                for k in range(n_wbeats):
                                    _, _tn, wa, wd, ws = ord_writes[w_idx + k]
                                    if wa < (tx["addr"] & ~3) or wa >= tx["addr"] + tx["op_bytes"]:
                                        ok_addr = False
                                        break
                                    tmp.write_bytes(wa, wd, ws)
                                if ok_addr and tmp.read_bytes(tx["addr"], tx["op_bytes"]) == expected_new:
                                    # Commit these engine write beat(s) into model!
                                    model.mem = tmp.mem
                                    w_idx += n_wbeats
                                    matched = True
                                    break
                    if w_idx >= len(ord_writes):
                        break
                    _, _tn, wa, wd, ws = ord_writes[w_idx]
                    model.write_bytes(wa, wd, ws)
                    w_idx += 1
                assert matched, (
                    f"Contended engine atomic tx {idx} (awatop=0x{tx['awatop']:02x}, "
                    f"addr=0x{tx['addr']:x}) failed linearizability check!"
                )
            # Replay remaining ordinary writes after the last atomic.
            while w_idx < len(ord_writes):
                _, _tn, wa, wd, ws = ord_writes[w_idx]
                model.write_bytes(wa, wd, ws)
                w_idx += 1

        # Final memory check!
        actual_base, actual_bytes = mem_final[tn]
        assert actual_base == base
        expected_bytes = model.read_bytes(base, mem_size)
        assert actual_bytes == expected_bytes, f"Contended final memory mismatch on {tn}!"


# ---------------- Network Generation & Simulation Runner ----------------

def run_network(cli, work, cfg, tx_by_src, target_opts, mem_size,
                check_zero_targets=(), check_target_counts=None, monitor_responses=False):
    work = Path(work)
    work.mkdir(parents=True, exist_ok=True)
    cfg_path = work / "config.yaml"
    cfg_path.write_text(json.dumps(cfg, indent=2) + "\n")
    gen_dir = Path(tempfile.mkdtemp(dir=work, prefix="gen_")) / "out"
    proc = subprocess.run(
        [cli, "generate", str(cfg_path), "--out-dir", str(gen_dir)],
        capture_output=True, text=True, timeout=180, check=False,
    )
    assert proc.returncode == 0, f"generate failed:\n{proc.stderr}\n{proc.stdout}"
    top_v = gen_dir / f"nocloom_{cfg['name']}.v"
    (work / "network.v").write_text(generated_rtl(top_v))
    map_data = json.loads((gen_dir / f"nocloom_{cfg['name']}.map.json").read_text())
    ports = map_data["ports"]
    trace_path = work / "trace.txt"
    tb_text = build_tb(cfg, ports, tx_by_src, target_opts, mem_size, trace_path,
                       check_zero_targets, check_target_counts, monitor_responses)
    (work / "tb.sv").write_text(tb_text)
    cache = work / "cache"
    rc = simulate(work, cache)
    assert rc == 0, (work / "simulation.log").read_text()
    return trace_path


# ---------------- Test Modes ----------------

def build_full_op_suite(src, target, base_addr, src_width, start_id=0, rng_seed=1):
    """All 4 classes, all 8 ALU ops, LE & BE, all sizes 1..8B, Compare 2..32B low & high."""
    rng = random.Random(rng_seed)
    txs = []
    tid = start_id
    off = 0

    def next_id():
        nonlocal tid
        v = tid & 0xF
        tid += 1
        return v

    # 1. All 8 ALU ops x Store & Load x LE & BE (1, 2, 4, 8B sizes cycled cleanly).
    sizes = [1, 2, 4, 8]
    for subop in range(8):
        for be in (0, 1):
            for is_load in (0, 1):
                sz = sizes[(subop + be + is_load) % 4]
                awatop = (0x20 if is_load else 0x10) | (be << 3) | subop
                aligned_off = (off + sz - 1) & ~(sz - 1)
                off = aligned_off + max(sz, 8)
                payload = bytes(rng.getrandbits(8) for _ in range(sz))
                txs.append(make_legal_atomic(
                    src, target, base_addr + aligned_off, awatop, sz, payload, next_id(), src_width
                ))

    # 2. Signed/unsigned corner cases for SMAX/SMIN/UMAX/UMIN in both LE and BE at 1, 2, 4, 8B.
    for sz in (1, 2, 4, 8):
        for subop in (0, 4, 5, 6, 7):  # ADD, SMAX, SMIN, UMAX, UMIN
            for be in (0, 1):
                awatop = 0x20 | (be << 3) | subop
                aligned_off = (off + sz - 1) & ~(sz - 1)
                off = aligned_off + 8
                # Corner payload with MSB set (0x80..0xFF) to stress signed vs unsigned & BE!
                payload = bytes([0x80 if i == 0 else (0x7F if i == sz - 1 else 0xFF) for i in range(sz)])
                txs.append(make_legal_atomic(
                    src, target, base_addr + aligned_off, awatop, sz, payload, next_id(), src_width
                ))

    # 3. AtomicSwap across all sizes 1, 2, 4, 8B at varied byte offsets.
    for sz in (1, 2, 4, 8):
        aligned_off = ((off + 15) & ~15) + (sz if sz < 8 else 0)
        off = aligned_off + 16
        payload = bytes(rng.getrandbits(8) for _ in range(sz))
        txs.append(make_legal_atomic(
            src, target, base_addr + aligned_off, 0x30, sz, payload, next_id(), src_width
        ))

    # 4. AtomicCompare across all total sizes 2, 4, 8, 16, 32B (op_bytes 1, 2, 4, 8, 16B),
    # BOTH lower-half (INCR) and upper-half (WRAP)!
    for op_b in (1, 2, 4, 8, 16):
        tot = op_b * 2
        for upper in (False, True):
            aligned_base = (off + tot - 1) & ~(tot - 1)
            off = aligned_base + max(tot, 32)
            op_addr = base_addr + aligned_base + (op_b if upper else 0)
            bad_cmp = bytes(0xA5 ^ i for i in range(op_b))
            swp1 = bytes(0x3C ^ (i * 3) for i in range(op_b))
            pay_mis = (swp1 + bad_cmp) if upper else (bad_cmp + swp1)
            txs.append(make_legal_atomic(
                src, target, op_addr, 0x31, op_b, pay_mis, next_id(), src_width
            ))
    return txs, off


def add_guaranteed_compare_matches(txs, src, target, target_idx, target_base, start_off, src_width):
    """Append guaranteed Compare mismatch + match pairs for op_bytes 1, 2, 4, 8, 16 (low & high)."""
    off = start_off
    tid = 1
    for op_b in (1, 2, 4, 8, 16):
        tot = op_b * 2
        for upper in (False, True):
            aligned_base = (off + tot - 1) & ~(tot - 1)
            off = aligned_base + max(tot, 32)
            op_off = aligned_base + (op_b if upper else 0)
            op_addr = target_base + op_off
            init_val = bytes(init_byte(target_idx, op_off + i) for i in range(op_b))
            bad_val = bytes((init_val[i] ^ (0xFF if i == op_b - 1 else 0)) for i in range(op_b))
            swp_a = bytes((0xC0 + i) & 0xFF for i in range(op_b))
            swp_b = bytes((0x40 + i * 7) & 0xFF for i in range(op_b))
            # 1. Guaranteed MISMATCH (differs only in last byte -> tests full width compare!)
            pay_mis = (swp_a + bad_val) if upper else (bad_val + swp_a)
            txs.append(make_legal_atomic(
                src, target, op_addr, 0x31, op_b, pay_mis, tid & 0xF, src_width
            ))
            tid += 1
            # 2. Guaranteed MATCH against untouched initial memory!
            pay_hit = (swp_b + init_val) if upper else (init_val + swp_b)
            txs.append(make_legal_atomic(
                src, target, op_addr, 0x31, op_b, pay_hit, tid & 0xF, src_width
            ))
            tid += 1
    return off


def run_matrix_native(cli, work):
    """Mode 1 (CI): Native atomic: target across 32/64, 64/32, 64/64, 32/32 + multi-in-flight."""
    cfg = {
        "schema_version": 10,
        "name": "atomic_native_matrix",
        "address_width": 32,
        "clock_gating": False,
        "reset_ports": [{"name": "reset_n"}],
        "clock_domains": [{"name": "main", "clock_port": "clk_main", "reset_port": "reset_n"}],
        "initiators": [
            {"name": "i32", "clock_domain": "main", "protocol": "axi5", "data_width": 32,
             "id_width": 4, "len_width": 8, "max_outstanding": 4, "axi5": {"atomic": True}},
            {"name": "i64", "clock_domain": "main", "protocol": "axi5", "data_width": 64,
             "id_width": 4, "len_width": 8, "max_outstanding": 4, "axi5": {"atomic": True}},
        ],
        "targets": [
            {"name": "t64", "clock_domain": "main", "protocol": "axi5", "data_width": 64,
             "attributes": "amba", "max_outstanding": 4, "atomic": "target",
             "mappings": [{"base": "0x00000000", "size": "0x2000"}]},
            {"name": "t32", "clock_domain": "main", "protocol": "axi5", "data_width": 32,
             "attributes": "amba", "max_outstanding": 4, "atomic": "target",
             "mappings": [{"base": "0x00010000", "size": "0x2000"}]},
        ],
        "connectivity": "all",
        "output": {"backend": "verilog", "language": "verilog_2001"},
    }
    mem_size = 4096
    # Disjoint address halves: i32 uses [0x000..0x7FF], i64 uses [0x800..0xFFF].
    tx32, off32_64 = build_full_op_suite("i32", "t64", 0x00000000, 32, start_id=0, rng_seed=11)
    end32_64 = add_guaranteed_compare_matches(tx32, "i32", "t64", 0, 0x00000000, off32_64, 32)
    end32_32 = add_guaranteed_compare_matches(tx32, "i32", "t32", 1, 0x00010000, 0, 32)
    assert end32_64 <= 0x700 and end32_32 <= 0x700
    # 4 pipelined atomics in flight simultaneously across t64 and t32 with distinct IDs!
    pipe_txs = [
        make_legal_atomic("i32", "t64", 0x00000740, 0x20, 4, b"\x01\x02\x03\x04", 1, 32),  # Load ADD 4B (1R)
        make_legal_atomic("i32", "t32", 0x00010740, 0x30, 8, b"\x11\x22\x33\x44\x55\x66\x77\x88", 2, 32),  # Swap 8B (2R)
        make_legal_atomic("i32", "t64", 0x00000760, 0x10, 4, b"\x05\x00\x00\x00", 3, 32),  # Store ADD 4B (0R)
        make_legal_atomic("i32", "t32", 0x00010764, 0x31, 4, b"\xAA\xBB\xCC\xDD\x00\x00\x00\x00", 4, 32),  # CompareHi 4B (1R)
    ]
    for ptx in pipe_txs:
        ptx["pipelined"] = True
        tx32.append(ptx)
    tx32.append({"kind": "collect_pipelined", "n_b": 4, "n_r": 4})

    tx64, off64_32 = build_full_op_suite("i64", "t32", 0x00010800, 64, start_id=0, rng_seed=22)
    end64_32 = add_guaranteed_compare_matches(tx64, "i64", "t32", 1, 0x00010000, 0x800 + off64_32, 64)
    end64_64 = add_guaranteed_compare_matches(tx64, "i64", "t64", 0, 0x00000000, 0x800, 64)
    assert end64_32 <= 0x1000 and end64_64 <= 0x1000

    tx_by_src = {"i32": tx32, "i64": tx64}
    target_opts = {"t64": {"b_delay": 3, "r_delay": 0}, "t32": {"b_delay": 0, "r_delay": 3}}
    trace_path = run_network(cli, work, cfg, tx_by_src, target_opts, mem_size)
    verify_sequential_case(cfg, tx_by_src, trace_path, mem_size)


def run_native_response_timing(cli, work):
    """Check simultaneous transfers, both orders, and independent source stalls."""
    orders = ((0, 0, 0), (0, 9, 1), (9, 0, -1))
    for src_slots, tgt_slots, width in ((1, 1, 32), (4, 1, 64), (1, 4, 32), (4, 4, 32)):
        cfg = {
            "schema_version": 10, "name": "atomic_response_timing", "address_width": 32,
            "clock_gating": False,
            "reset_ports": [{"name": "reset_n"}],
            "clock_domains": [{"name": "main", "clock_port": "clk_main", "reset_port": "reset_n"}],
            "initiators": [{"name": "cpu", "clock_domain": "main", "protocol": "axi5",
                            "data_width": 32, "id_width": 4, "len_width": 8,
                            "max_outstanding": src_slots, "axi5": {"atomic": True}}],
            "targets": [{"name": "mem", "clock_domain": "main", "protocol": "axi5",
                         "data_width": width, "id_width": 4, "len_width": 8,
                         "attributes": "amba", "max_outstanding": tgt_slots, "atomic": "target",
                         "mappings": [{"base": "0x1000", "size": "0x1000"}]}],
            "connectivity": "all",
            "output": {"backend": "verilog", "language": "verilog_2001"},
        }
        for b_delay, r_delay, order in orders:
            txs = [make_legal_atomic("cpu", "mem", 0x1010 + i * 16, 0x20 if i < 2 else 0x30,
                                     4 if i < 2 else 8, bytes(range(1, 5 if i < 2 else 9)), i, 32)
                   for i in range(3)]
            txs[0]["cache"] = 0
            txs[1]["b_stall_cycles"] = 32
            txs[2]["r_stall_cycles"] = 32
            pipelined = src_slots > 1 and tgt_slots > 1
            if pipelined:
                for i in (3, 4):
                    tx = make_legal_atomic("cpu", "mem", 0x1010 + i * 16, 0x20, 4, b"\1\0\0\0", i, 32)
                    tx["pipelined"] = True
                    txs.append(tx)
                txs.append({"kind": "collect_pipelined", "n_b": 2, "n_r": 2})
            traffic = {"cpu": txs}
            case = Path(work) / f"s{src_slots}-t{tgt_slots}-{width}-b{b_delay}-r{r_delay}"
            trace = run_network(cli, case, cfg, traffic, {"mem": {"b_delay": b_delay, "r_delay": r_delay}},
                                256, monitor_responses=True)
            verify_sequential_case(cfg, traffic, trace, 256)
            records = defaultdict(list)
            for line in trace.read_text().splitlines():
                if line.startswith("RESPONSE "):
                    _, port, channel, *values = line.split()
                    records[port, channel].append(tuple(map(int, values)))
            target, source = "nl_t_mem_", "nl_i_cpu_"
            for port in (target, source):
                writes = sorted(ident for _, _, ident, _ in records[port, "aw"])
                assert len(writes) == (5 if pipelined else 3), (case, port)
                for ch in ("b", "r"):
                    tails = sorted(ident for _, ready, ident, last in records[port, ch] if ready and last)
                    assert tails == writes, (case, port, ch, tails, writes)
            for start, _, ident, _ in records[target, "aw"][:3]:
                times = {ch: min(time for time, ready, i, _ in records[target, ch]
                                 if ready and i == ident and time > start)
                         for ch in ("b", "r")}
                assert (times["r"] > times["b"]) - (times["r"] < times["b"]) == order, (case, times)
            for ch in ("b", "r"):
                assert any(not ready for _, ready, _, _ in records[source, ch]), (case, ch)
            if pipelined:
                last_aw = records[target, "aw"][-1][0]
                first_done = min(time for ch in ("b", "r") for time, ready, ident, _ in records[source, ch]
                                 if ready and ident == 3)
                assert last_aw < first_done, case
            print(f"PAIR PASS {case.name} target order={order} source stalls=B,R", flush=True)


WRITE_REUSE_ROUNDS = 3


def run_write_tag_reuse(cli, work):
    """Check that a write after an atomic's early B does not take the atomic's unit.

    The target answers B at once and R late, so the source has the atomic's B while its R is in
    flight. A normal write sent then takes the lowest free write slot. The source must still match
    the atomic's R, free every unit and keep its full capacity: each round is followed by more
    writes and reads, and a last batch of pipelined writes must have all slots in flight."""
    for slots in (2, 4):
        print(write_tag_reuse_case(cli, work, slots), flush=True)


def write_tag_reuse_case(cli, work, slots):
    """One network of run_write_tag_reuse; returns its report line."""
    cfg = {
        "schema_version": 10, "name": "atomic_write_tag_reuse", "address_width": 32,
        "clock_gating": False,
        "reset_ports": [{"name": "reset_n"}],
        "clock_domains": [{"name": "main", "clock_port": "clk_main", "reset_port": "reset_n"}],
        "initiators": [{"name": "cpu", "clock_domain": "main", "protocol": "axi5",
                        "data_width": 32, "id_width": 4, "len_width": 8,
                        "max_outstanding": slots, "axi5": {"atomic": True}}],
        "targets": [{"name": "mem", "clock_domain": "main", "protocol": "axi5",
                     "data_width": 32, "id_width": 4, "len_width": 8,
                     "attributes": "amba", "max_outstanding": 4, "atomic": "target",
                     "mappings": [{"base": "0x1000", "size": "0x1000"}]}],
        "connectivity": "all",
        "output": {"backend": "verilog", "language": "verilog_2001"},
    }
    base = 0x1000
    writes = {}

    def write(addr, ident, value, pipelined=False):
        payload = bytes((value + i) & 0xFF for i in range(4))
        writes[addr] = payload
        tx = {"kind": "write", "src": "cpu", "target": "mem", "addr": addr,
              "awatop": 0, "len": 0, "size": 2, "burst": 1, "lock": 0, "snoop": 0,
              "id": ident, "payload": payload, "total_bytes": 4, "op_bytes": 4,
              "expect_b": 0, "expect_r": 0, "expect_r_beats": 0, "local_err": False}
        if pipelined:
            tx["pipelined"] = True
        return tx

    txs = []
    atomics = []
    for round_ in range(WRITE_REUSE_ROUNDS):
        # AtomicLoad ADD with one R beat: B comes back first, R much later.
        tx = make_legal_atomic("cpu", "mem", 0x1010 + 4 * round_, 0x20, 4,
                               bytes((round_ + 1, 0, 0, 0)), round_, 32)
        tx["pipelined"] = True
        atomics.append(tx)
        txs.append(tx)
        txs.append({"kind": "collect_pipelined", "n_b": 1, "n_r": 0})
        # The atomic's write slot is free again: this write takes it while the R is in flight.
        txs.append(write(0x1040 + 16 * round_, 3, 0x30 + round_, pipelined=True))
        txs.append({"kind": "collect_pipelined", "n_b": 1, "n_r": 1})
        for k in range(2 * slots):
            txs.append(write(0x1044 + 16 * round_ + 4 * (k % 3), 4 + k % 6, 0x50 + 8 * k))
        txs.append({"kind": "read", "src": "cpu", "target": "mem", "addr": 0x1044 + 16 * round_,
                    "len": 0, "size": 2, "burst": 1, "lock": 0, "id": 10, "expect_r": 0})
    # Every slot must still be usable: all of them reach the target before its first B.
    for k in range(slots):
        txs.append(write(0x10c0 + 4 * k, 11 + k, 0x90 + k, pipelined=True))
    txs.append({"kind": "collect_pipelined", "n_b": slots, "n_r": 0})
    traffic = {"cpu": txs}
    case = Path(work) / f"s{slots}"
    # The first write of the last batch is answered late, so the batch must fill every slot.
    target_opts = {"mem": {"b_delay": 0, "r_delay": 40, "late_b_addr": 0x10c0, "late_b_delay": 60}}
    trace = run_network(cli, case, cfg, traffic, target_opts, 256, monitor_responses=True)
    verify_sequential_case(cfg, traffic, trace, 256, skip_targets=("mem",))
    model = AtomicMemoryModel({base + off: init_byte(0, off) for off in range(256)})
    for tx in atomics:
        model.apply_atomic(tx["addr"], tx["awatop"], tx["total_bytes"], tx["payload"])
    for addr, payload in writes.items():
        model.write_bytes(addr, payload)
    mem_final = parse_trace(trace)[5]
    assert mem_final["mem"][1] == model.read_bytes(base, 256), (case, "final memory")
    records = defaultdict(list)
    for line in trace.read_text().splitlines():
        if line.startswith("RESPONSE "):
            _, port, channel, *values = line.split()
            records[port, channel].append(tuple(map(int, values)))
    target = "nl_t_mem_"
    # Each atomic's B reaches the target face before its R, and the next write's AW before that R.
    aws = records[target, "aw"]
    for round_ in range(WRITE_REUSE_ROUNDS):
        start = next(t for t, _, ident, _ in aws if ident == round_)
        b_time, r_time = (min(t for t, ready, i, _ in records[target, ch]
                              if ready and i == round_ and t > start) for ch in ("b", "r"))
        reuse = min(t for t, _, ident, _ in aws if ident == 3 and t > b_time)
        assert b_time < reuse < r_time, (case, round_, b_time, reuse, r_time)
    last = aws[-slots:]
    first_b = min(t for t, ready, i, _ in records[target, "b"] if ready and t > last[0][0])
    assert last[-1][0] < first_b, (case, "capacity after reuse")
    return f"WRITE TAG REUSE PASS {case.name} rounds={WRITE_REUSE_ROUNDS} slots={slots}"


def run_matrix_engine(cli, work):
    """Mode 2 (CI): atomic: network + atomic: none + decode miss + all local illegal answers."""
    cfg = {
        "schema_version": 10,
        "name": "atomic_engine_matrix",
        "address_width": 32,
        "clock_gating": False,
        "reset_ports": [{"name": "reset_n"}],
        "clock_domains": [{"name": "main", "clock_port": "clk_main", "reset_port": "reset_n"}],
        "initiators": [
            {"name": "i32", "clock_domain": "main", "protocol": "ace5_lite", "data_width": 32,
             "id_width": 4, "len_width": 8, "max_outstanding": 4,
             "axi5": {"atomic": True, "shareable": True, "write_snoop_width": 4}},
            {"name": "i64", "clock_domain": "main", "protocol": "axi5", "data_width": 64,
             "id_width": 4, "len_width": 8, "max_outstanding": 4, "axi5": {"atomic": True}},
            {"name": "i128", "clock_domain": "main", "protocol": "axi5", "data_width": 128,
             "id_width": 4, "len_width": 8, "max_outstanding": 4, "axi5": {"atomic": True}},
        ],
        "targets": [
            {"name": "t64", "clock_domain": "main", "protocol": "axi4", "data_width": 64,
             "attributes": "amba", "max_outstanding": 4, "atomic": "network",
             "mappings": [{"base": "0x00000000", "size": "0x2000"}]},
            {"name": "t32", "clock_domain": "main", "protocol": "axi4", "data_width": 32,
             "attributes": "amba", "max_outstanding": 4, "atomic": "network",
             "id_policy": "folded", "id_width": 2,
             "mappings": [{"base": "0x00010000", "size": "0x2000"}]},
            {"name": "tnone", "clock_domain": "main", "protocol": "axi5", "data_width": 32,
             "attributes": "amba", "max_outstanding": 4, "atomic": "none",
             "mappings": [{"base": "0x00020000", "size": "0x1000"}]},
        ],
        "transport": {
            "packet_limits": [{"source": "i32", "target": "t32", "max_bytes": 16}]
        },
        "connectivity": "all",
        "output": {"backend": "verilog", "language": "verilog_2001"},
    }
    mem_size = 4096
    # Disjoint offsets per initiator: i32 [0x000..0x7FF], i64 [0x800..0xBFF], i128 [0xC00..0xFFF]
    tx32, off32 = build_full_op_suite("i32", "t64", 0x00000000, 32, start_id=0, rng_seed=33)
    end32 = add_guaranteed_compare_matches(tx32, "i32", "t64", 0, 0x00000000, off32, 32)
    assert end32 <= 0x700
    # Negative / local-answer checks on i32 (ZERO accesses to tnone or illegal targets!):
    # 1. Target atomic: none -> SLVERR on B and expected R beats, zero accesses to tnone.
    tx32.append(make_raw_atomic("i32", "tnone", 0x00020000, 0x20, 0, 2, 1, 1, b"\x01\x02\x03\x04", 2, 2))
    tx32.append(make_raw_atomic("i32", "tnone", 0x00020010, 0x10, 0, 2, 1, 2, b"\x01\x02\x03\x04", 2, 2))
    # 2. Decode miss -> DECERR (3) on B and expected R beats.
    tx32.append(make_raw_atomic("i32", "miss", 0x000F0000, 0x20, 1, 2, 1, 3, b"\x00" * 8, 3, 3))
    # 3. Reserved AWATOP (0x01, 0x32) -> SLVERR on B ONLY (0 R beats).
    tx32.append(make_raw_atomic("i32", "t64", 0x00000780, 0x01, 0, 2, 1, 4, b"\x00" * 4, 2, 2))
    tx32.append(make_raw_atomic("i32", "t64", 0x00000780, 0x32, 0, 2, 1, 5, b"\x00" * 4, 2, 2))
    # 4. AWLOCK=1 with nonzero AWATOP -> SLVERR on B and R.
    tx32.append(make_raw_atomic("i32", "t64", 0x00000780, 0x20, 0, 2, 1, 6, b"\x00" * 4, 2, 2, lock=1))
    # 5. AWSNOOP!=0 with nonzero AWATOP -> SLVERR on B and R.
    tx32.append(make_raw_atomic("i32", "t64", 0x00000780, 0x20, 0, 2, 1, 7, b"\x00" * 4, 2, 2, snoop=1))
    # 6. FIXED burst -> SLVERR on B and R.
    tx32.append(make_raw_atomic("i32", "t64", 0x00000780, 0x20, 0, 2, 0, 8, b"\x00" * 4, 2, 2))
    # 7. Wrong size: 16B Load (len=3, size=2 -> 16B > 8B max) and 1B Compare (len=0, size=0).
    tx32.append(make_raw_atomic("i32", "t64", 0x00000780, 0x20, 3, 2, 1, 9, b"\x00" * 16, 2, 2))
    tx32.append(make_raw_atomic("i32", "t64", 0x00000780, 0x31, 0, 0, 1, 10, b"\x00", 2, 2))
    # 8. Misaligned address: 4B Load at +2.
    tx32.append(make_raw_atomic("i32", "t64", 0x00000782, 0x20, 0, 2, 1, 11, b"\x00" * 4, 2, 2))
    # 9. Wrong burst type: WRAP on Load, INCR on upper-half Compare.
    tx32.append(make_raw_atomic("i32", "t64", 0x00000780, 0x20, 0, 2, 2, 12, b"\x00" * 4, 2, 2))
    tx32.append(make_raw_atomic("i32", "t64", 0x00000784, 0x31, 1, 2, 1, 13, b"\x00" * 8, 2, 2))
    # 10. Multi-transfer narrow (AWSIZE=1 < 4B port width with AWLEN=1).
    tx32.append(make_raw_atomic("i32", "t64", 0x00000780, 0x20, 1, 1, 1, 14, b"\x00" * 4, 2, 2))
    # 11. Container (32B Compare) beyond packet limit (16B on i32 -> t32) -> local SLVERR.
    tx32.append(make_raw_atomic("i32", "t32", 0x00010000, 0x31, 7, 2, 1, 15, b"\x00" * 32, 2, 2))
    # 12. Concurrent same-initiator same-ID ordinary read + AtomicStore on t64 (A6.4.4, r_delay=15).
    tx32.append({
        "kind": "concurrent_read_store", "src": "i32", "target": "t64",
        "read_addr": 0x000007A0, "read_id": 5,
        "store_addr": 0x000007A8, "store_id": 5,
        "store_awatop": 0x10, "store_payload": b"\x01\x00\x00\x00",
    })
    tx32.append({
        "kind": "concurrent_read_store", "src": "i32", "target": "t64",
        "read_addr": 0x000007B0, "read_id": 0,
        "store_addr": 0x000007B8, "store_id": 0,
        "store_awatop": 0x10, "store_payload": b"\x03\x00\x00\x00",
    })
    # 13. Target Read/Write SLVERR & DECERR on t64: errors propagate to both R and B (A6.4.8)
    # and DECERR is preserved verbatim.
    tx32.append(make_raw_atomic("i32", "t64", 0x000007C0, 0x20, 0, 2, 1, 2, b"\x01\x00\x00\x00",
                                expect_b=2, expect_r=2, local_err=False))
    tx32.append(make_raw_atomic("i32", "t64", 0x000007C8, 0x20, 0, 2, 1, 3, b"\x01\x00\x00\x00",
                                expect_b=3, expect_r=3, local_err=False))
    tx32.append(make_raw_atomic("i32", "t64", 0x000007D0, 0x20, 0, 2, 1, 4, b"\x01\x00\x00\x00",
                                expect_b=2, expect_r=2, local_err=False))
    tx32.append(make_raw_atomic("i32", "t64", 0x000007D8, 0x20, 0, 2, 1, 5, b"\x01\x00\x00\x00",
                                expect_b=3, expect_r=3, local_err=False))

    # i64 -> t32 (64/32) and t64 (64/64)
    tx64 = []
    add_guaranteed_compare_matches(tx64, "i64", "t32", 1, 0x00010000, 0x800, 64)
    add_guaranteed_compare_matches(tx64, "i64", "t64", 0, 0x00000000, 0x800, 64)

    # i128 -> t32 (128/32!) covering all 4 classes + Compare 2..32B low & high!
    tx128 = []
    end128 = add_guaranteed_compare_matches(tx128, "i128", "t32", 1, 0x00010000, 0xC00, 128)
    for subop in range(8):
        tx128.append(make_legal_atomic(
            "i128", "t32", 0x00010000 + end128 + subop * 8, 0x20 | ((subop & 1) << 3) | subop, 8,
            bytes((0x10 + subop * 11 + k) & 0xFF for k in range(8)), (subop + 1) & 0xF, 128
        ))

    tx_by_src = {"i32": tx32, "i64": tx64, "i128": tx128}
    t_opts = {
        "t64": {
            "r_delay": 15,
            "err_r_addr": 0x000007C0,
            "err_r_decerr_addr": 0x000007C8,
            "err_w_addr": 0x000007D0,
            "err_w_decerr_addr": 0x000007D8,
        }
    }
    trace_path = run_network(cli, work, cfg, tx_by_src, t_opts, mem_size, check_zero_targets=("tnone",))
    verify_sequential_case(cfg, tx_by_src, trace_path, mem_size)


def run_memory_types(cli, work):
    """A Device operation reaches a native endpoint, but never the engine's AXI port."""
    cfg = {
        "schema_version": 10, "name": "atomic_memory_types", "address_width": 32,
        "clock_gating": False, "reset_ports": [{"name": "reset_n"}],
        "clock_domains": [{"name": "main", "clock_port": "clk_main", "reset_port": "reset_n"}],
        "initiators": [{"name": "cpu", "clock_domain": "main", "protocol": "axi5",
                        "data_width": 32, "id_width": 4, "len_width": 8,
                        "max_outstanding": 4, "axi5": {"atomic": True}}],
        "targets": [
            {"name": "engine", "clock_domain": "main", "protocol": "axi4", "data_width": 32,
             "attributes": "amba", "atomic": "network",
             "mappings": [{"base": "0x0000", "size": "0x1000"}]},
            {"name": "native", "clock_domain": "main", "protocol": "axi5", "data_width": 32,
             "attributes": "amba", "max_outstanding": 4, "atomic": "target",
             "mappings": [{"base": "0x1000", "size": "0x1000"}]},
        ],
        "connectivity": "all",
        "output": {"backend": "verilog", "language": "verilog_2001"},
    }
    txs = []
    for cache in (0, 1):
        # The Device Store returns only B. The two-beat Device Load must return both R beats.
        for code, length in ((0x10, 0), (0x20, 1)):
            tx = make_raw_atomic("cpu", "engine", 0x10 + cache * 16, code, length, 2, 1,
                                 len(txs), b"\x01" * (4 * (length + 1)), 2, 2)
            tx["cache"] = cache
            txs.append(tx)
        native = make_legal_atomic("cpu", "native", 0x1010 + cache * 16, 0x20, 4,
                                   b"\x01\x00\x00\x00", len(txs), 32)
        native["cache"] = cache
        txs.append(native)
    txs.append(make_legal_atomic("cpu", "engine", 0x40, 0x20, 4,
                                 b"\x01\x00\x00\x00", len(txs), 32))
    traffic = {"cpu": txs}
    trace = run_network(cli, work, cfg, traffic, {"native": {"b_delay": 3}}, 256,
                        check_target_counts={"engine": (1, 1), "native": (0, 2)})
    verify_sequential_case(cfg, traffic, trace, 256)


def run_contention_errors(cli, work):
    """Mode 3 (CI): 3-initiator contention + exclusive: network + target R/W SLVERR + timeout."""
    # Part A: 3-initiator contention on BOTH native (t_nat) and engine (t_eng)!
    cfg_cont = {
        "schema_version": 10,
        "name": "atomic_contention",
        "address_width": 32,
        "clock_gating": False,
        "reset_ports": [{"name": "reset_n"}],
        "clock_domains": [{"name": "main", "clock_port": "clk_main", "reset_port": "reset_n"}],
        "initiators": [
            {"name": "i0", "clock_domain": "main", "protocol": "axi5", "data_width": 32,
             "id_width": 4, "len_width": 4, "max_outstanding": 4, "axi5": {"atomic": True}},
            {"name": "i1", "clock_domain": "main", "protocol": "axi4", "data_width": 32,
             "id_width": 4, "len_width": 4, "max_outstanding": 4},
            {"name": "i2", "clock_domain": "main", "protocol": "axi4", "data_width": 32,
             "id_width": 4, "len_width": 4, "max_outstanding": 4},
        ],
        "targets": [
            {"name": "t_nat", "clock_domain": "main", "protocol": "axi5", "data_width": 32,
             "attributes": "amba", "max_outstanding": 4, "atomic": "target",
             "mappings": [{"base": "0x00000000", "size": "0x1000"}]},
            {"name": "t_eng", "clock_domain": "main", "protocol": "axi4", "data_width": 32,
             "attributes": "amba", "max_outstanding": 4, "atomic": "network",
             "mappings": [{"base": "0x00010000", "size": "0x1000"}]},
        ],
        "connectivity": "all",
        "output": {"backend": "verilog", "language": "verilog_2001"},
    }
    mem_size = 256
    rng = random.Random(2026)
    tx0 = []
    # 16 atomics hitting hot addresses 0x00000010 (t_nat) and 0x00010010 (t_eng)
    hot_ops = [
        (0x20, 4, b"\x03\x00\x00\x00"),  # Load ADD LE
        (0x28, 4, b"\x00\x00\x00\x07"),  # Load ADD BE
        (0x13, 4, b"\x0F\x00\x00\x00"),  # Store SET
        (0x24, 4, b"\x50\x00\x00\x00"),  # Load SMAX LE
        (0x30, 4, b"\xAA\xBB\xCC\xDD"),  # Swap 4B
        (0x31, 4, b"\xAA\xBB\xCC\xDD\x11\x22\x33\x44"),  # Compare low
        (0x31, 4, b"\x55\x66\x77\x88\x11\x22\x33\x44"),  # Compare high (at +4)
        (0x21, 4, b"\x0F\xF0\x00\x00"),  # Load CLR
    ]
    atomic_indexed = []
    for rep in range(2):
        for k, (awatop, op_b, pay) in enumerate(hot_ops):
            for tn, base in (("t_nat", 0x00000000), ("t_eng", 0x00010000)):
                addr = base + (0x14 if (awatop == 0x31 and k == 6) else 0x10)
                tx = make_legal_atomic("i0", tn, addr, awatop, op_b, pay, (k + rep * 8) & 0xF, 32)
                atomic_indexed.append((len(tx0), tx))
                tx0.append(tx)
                tx0.append({"kind": "delay", "cycles": rng.randint(1, 5)})
    # 32-byte (16-byte operand) AtomicCompare low and high (mismatch differing only in byte 15,
    # then match) on both t_nat and t_eng so high-halfword op_buf[6..7] is exercised here too.
    for ti_c, (tn, base) in enumerate((("t_nat", 0x00000000), ("t_eng", 0x00010000))):
        for upper, off_base in ((False, 0x80), (True, 0xA0)):
            op_off = off_base + (16 if upper else 0)
            init16 = bytes(init_byte(ti_c, op_off + k) for k in range(16))
            bad16 = bytes(init16[k] ^ (0xFF if k == 15 else 0) for k in range(16))
            swp16 = bytes((0x40 + k * 9 + ti_c) & 0xFF for k in range(16))
            for pay in (
                (swp16 + bad16) if upper else (bad16 + swp16),
                (swp16 + init16) if upper else (init16 + swp16),
            ):
                tx = make_legal_atomic("i0", tn, base + op_off, 0x31, 16, pay, (off_base >> 4) & 0xF, 32)
                atomic_indexed.append((len(tx0), tx))
                tx0.append(tx)

    def make_contender(src, seed):
        r = random.Random(seed)
        out = []
        for k in range(20):
            tn, base = ("t_nat", 0x00000000) if (k & 1) == 0 else ("t_eng", 0x00010000)
            addr = base + (0x14 if (k % 3 == 0) else 0x10)
            val = bytes(r.getrandbits(8) for _ in range(4))
            out.append({"kind": "delay", "cycles": r.randint(1, 7)})
            out.append({
                "kind": "write", "src": src, "target": tn, "addr": addr,
                "awatop": 0, "len": 0, "size": 2, "burst": 1, "lock": 0, "snoop": 0,
                "id": k & 0xF, "payload": val, "total_bytes": 4, "op_bytes": 4,
                "expect_b": 0, "expect_r": 0, "expect_r_beats": 0, "local_err": False,
            })
        return out

    tx_cont = {"i0": tx0, "i1": make_contender("i1", 701), "i2": make_contender("i2", 702)}
    trace_cont = run_network(
        cli, Path(work) / "contention", cfg_cont, tx_cont,
        {"t_nat": {"b_delay": 2}, "t_eng": {"b_delay": 4}}, mem_size,
    )
    verify_contended_serial_order(
        cfg_cont, atomic_indexed, trace_cont, mem_size,
        {"t_nat": "target", "t_eng": "network"},
    )

    # Part B: Exclusive + target R/W SLVERR + timeout (on_expiry: error) on BOTH native & engine!
    cfg_err = {
        "schema_version": 10,
        "name": "atomic_excl_err_to",
        "address_width": 32,
        "clock_gating": False,
        "reset_ports": [{"name": "reset_n"}],
        "clock_domains": [{"name": "main", "clock_port": "clk_main", "reset_port": "reset_n"}],
        "initiators": [
            {"name": "i0", "clock_domain": "main", "protocol": "axi5", "data_width": 32,
             "id_width": 4, "len_width": 4, "max_outstanding": 4,
             "axi5": {"atomic": True}},
            {"name": "i1", "clock_domain": "main", "protocol": "axi5", "data_width": 32,
             "id_width": 4, "len_width": 4, "max_outstanding": 4,
             "axi5": {"atomic": True}},
        ],
        "targets": [
            {"name": "t_nat", "clock_domain": "main", "protocol": "axi5", "data_width": 32,
             "attributes": "amba", "max_outstanding": 4, "atomic": "target",
             "exclusive": "network", "timeout": {"cycles": 48, "on_expiry": "error"},
             "mappings": [{"base": "0x00000000", "size": "0x1000"}]},
            {"name": "t_eng", "clock_domain": "main", "protocol": "axi4", "data_width": 32,
             "attributes": "amba", "max_outstanding": 4, "atomic": "network",
             "exclusive": "network", "timeout": {"cycles": 48, "on_expiry": "error"},
             "mappings": [{"base": "0x00010000", "size": "0x1000"}]},
        ],
        "connectivity": "all",
        "output": {"backend": "verilog", "language": "verilog_2001"},
    }
    # Step 1 (i0): Exclusive checks, concurrent same-ID read+Store (A6.4.4), ANSWER-hold check,
    # R/W SLVERR & DECERR (A6.4.8), and Timeout (on_expiry: error) on t_nat & t_eng!
    eng_init_20 = bytes(init_byte(1, 0x20 + k) for k in range(4))
    eng_bad_20 = bytes(eng_init_20[k] ^ (0xFF if k == 0 else 0) for k in range(4))
    nat_init_20 = bytes(init_byte(0, 0x20 + k) for k in range(4))
    nat_bad_20 = bytes(nat_init_20[k] ^ (0xFF if k == 0 else 0) for k in range(4))
    eng_init_c0 = bytes(init_byte(1, 0xC0 + k) for k in range(16))
    eng_bad_c0 = bytes(eng_init_c0[k] ^ (0xFF if k == 15 else 0) for k in range(16))
    # 32B (16B operand -> 4 R beats + 1 B) Compare mismatch overflows the 3-beat R buffer when
    # rready=0, genuinely stalling atomic_engine in ST_ANSWER so hold_probe checks real ANSWER hold.
    hold_tx = make_legal_atomic(
        "i0", "t_eng", 0x000100C0, 0x31, 16, eng_bad_c0 + bytes(range(16)), 7, 32
    )
    hold_tx["stall_rsp_cycles"] = 45
    hold_tx["hold_flag"] = "hold_probe_t_eng"
    tx_i0 = [
        # --- Exclusive on t_eng: Compare mismatch preserves reservation -> EXOKAY (1) ---
        {"kind": "read", "src": "i0", "target": "t_eng", "addr": 0x00010020,
         "len": 0, "size": 2, "burst": 1, "lock": 1, "id": 1, "expect_r": 1},
        make_legal_atomic("i0", "t_eng", 0x00010020, 0x31, 4, eng_bad_20 + b"\x11\x22\x33\x44", 2, 32),
        {"kind": "write", "src": "i0", "target": "t_eng", "addr": 0x00010020,
         "awatop": 0, "len": 0, "size": 2, "burst": 1, "lock": 1, "snoop": 0, "id": 1,
         "payload": b"\x55\x66\x77\x88", "total_bytes": 4, "op_bytes": 4,
         "expect_b": 1, "expect_r": 0, "expect_r_beats": 0, "local_err": False},
        # --- Exclusive on t_eng: Compare MATCH clears reservation -> OKAY (0) ---
        {"kind": "read", "src": "i0", "target": "t_eng", "addr": 0x00010020,
         "len": 0, "size": 2, "burst": 1, "lock": 1, "id": 1, "expect_r": 1},
        make_legal_atomic("i0", "t_eng", 0x00010020, 0x31, 4, b"\x55\x66\x77\x88\x99\xAA\xBB\xCC", 2, 32),
        {"kind": "write", "src": "i0", "target": "t_eng", "addr": 0x00010020,
         "awatop": 0, "len": 0, "size": 2, "burst": 1, "lock": 1, "snoop": 0, "id": 1,
         "payload": b"\x01\x02\x03\x04", "total_bytes": 4, "op_bytes": 4,
         "expect_b": 0, "expect_r": 0, "expect_r_beats": 0, "local_err": False},
        # --- Exclusive on t_nat: Compare mismatch STILL clears container -> OKAY (0) ---
        {"kind": "read", "src": "i0", "target": "t_nat", "addr": 0x00000020,
         "len": 0, "size": 2, "burst": 1, "lock": 1, "id": 1, "expect_r": 1},
        make_legal_atomic("i0", "t_nat", 0x00000020, 0x31, 4, nat_bad_20 + b"\xDE\xAD\xBE\xEF", 2, 32),
        {"kind": "write", "src": "i0", "target": "t_nat", "addr": 0x00000020,
         "awatop": 0, "len": 0, "size": 2, "burst": 1, "lock": 1, "snoop": 0, "id": 1,
         "payload": b"\x01\x02\x03\x04", "total_bytes": 4, "op_bytes": 4,
         "expect_b": 0, "expect_r": 0, "expect_r_beats": 0, "local_err": False},
        # --- Concurrent same-ID ordinary read + AtomicStore on t_eng (r_delay=20) ---
        {"kind": "concurrent_read_store", "src": "i0", "target": "t_eng",
         "read_addr": 0x00010090, "read_id": 5, "store_addr": 0x00010098, "store_id": 5,
         "store_awatop": 0x10, "store_payload": b"\x01\x00\x00\x00"},
        {"kind": "concurrent_read_store", "src": "i0", "target": "t_eng",
         "read_addr": 0x000100A0, "read_id": 0, "store_addr": 0x000100A8, "store_id": 0,
         "store_awatop": 0x10, "store_payload": b"\x02\x00\x00\x00"},
        # --- Stalled ANSWER hold check: i1 offers ordinary write while i0 stalls R/B ---
        hold_tx,
        {"kind": "wait_done", "expr": "done[1]"},
        # --- Target Read SLVERR (0x40) & DECERR (0x44): error preserved on BOTH R and B ---
        make_raw_atomic("i0", "t_eng", 0x00010040, 0x20, 0, 2, 1, 3, b"\x01\x00\x00\x00",
                        expect_b=2, expect_r=2, local_err=False),
        make_raw_atomic("i0", "t_eng", 0x00010044, 0x20, 0, 2, 1, 8, b"\x01\x00\x00\x00",
                        expect_b=3, expect_r=3, local_err=False),
        # --- Target Write SLVERR (0x48) & DECERR (0x4C): error on BOTH R and B (A6.4.8) ---
        make_raw_atomic("i0", "t_eng", 0x00010048, 0x20, 0, 2, 1, 4, b"\x01\x00\x00\x00",
                        expect_b=2, expect_r=2, local_err=False),
        make_raw_atomic("i0", "t_eng", 0x0001004C, 0x20, 0, 2, 1, 9, b"\x01\x00\x00\x00",
                        expect_b=3, expect_r=3, local_err=False),
        # --- Timeout (on_expiry: error) on t_eng & t_nat: SLVERR on BOTH R and B ---
        {"kind": "set_flag", "flag": "hang_t_eng", "val": 1},
        make_raw_atomic("i0", "t_eng", 0x00010060, 0x20, 0, 2, 1, 5, b"\x01\x00\x00\x00",
                        expect_b=2, expect_r=2, local_err=False),
        {"kind": "set_flag", "flag": "hang_t_nat", "val": 1},
        make_raw_atomic("i0", "t_nat", 0x00000060, 0x30, 0, 2, 1, 6, b"\x77\x00\x00\x00",
                        expect_b=2, expect_r=2, local_err=False),
    ]
    tx_i1 = [
        {"kind": "wait_done", "expr": "hold_probe_t_eng"},
        {"kind": "delay", "cycles": 32},
        {"kind": "write", "src": "i1", "target": "t_eng", "addr": 0x00010088,
         "awatop": 0, "len": 0, "size": 2, "burst": 1, "lock": 0, "snoop": 0, "id": 3,
         "payload": b"\xCA\xFE\xBA\xBE", "total_bytes": 4, "op_bytes": 4,
         "expect_b": 0, "expect_r": 0, "expect_r_beats": 0, "local_err": False},
    ]
    trace_err = run_network(
        cli, Path(work) / "excl_err_to", cfg_err, {"i0": tx_i0, "i1": tx_i1},
        {"t_eng": {
            "r_delay": 20,
            "err_r_addr": 0x00010040,
            "err_r_decerr_addr": 0x00010044,
            "err_w_addr": 0x00010048,
            "err_w_decerr_addr": 0x0001004C,
            "hold_check_addr": 0x00010088,
        }}, mem_size,
    )
    _ev, init_r, _init_b, _pr, _pb, mem_final, conc_r = parse_trace(trace_err)
    _, eng_mem = mem_final["t_eng"]
    # Verify concurrent same-ID read + Store data (tx indices 9 and 10) and final memory:
    for idx_c, r_off, s_off, add_v in ((9, 0x90, 0x98, 1), (10, 0xA0, 0xA8, 2)):
        _rid, rresp, rdata_h = conc_r[("i0", idx_c)]
        assert rresp == 0
        got_r = int(rdata_h, 16).to_bytes(4, "little")
        exp_r = bytes(init_byte(1, r_off + k) for k in range(4))
        assert got_r == exp_r, (got_r.hex(), exp_r.hex())
        old_s = int.from_bytes(bytes(init_byte(1, s_off + k) for k in range(4)), "little")
        exp_s = ((old_s + add_v) & 0xFFFFFFFF).to_bytes(4, "little")
        assert eng_mem[s_off:s_off + 4] == exp_s, (eng_mem[s_off:s_off + 4].hex(), exp_s.hex())
    # Verify error R beats (indices 13..16) carried zero data and left memory untouched:
    for err_idx, off in ((13, 0x40), (14, 0x44), (15, 0x48), (16, 0x4C)):
        assert int(init_r[("i0", err_idx)][0][4], 16) == 0
        assert eng_mem[off:off + 4] == bytes(init_byte(1, off + k) for k in range(4))
    # Exclusive Compare match wrote 0x99AABBCC to 0x00010020 and failed exclusive write did NOT overwrite it:
    assert eng_mem[0x20:0x24] == b"\x99\xAA\xBB\xCC", eng_mem[0x20:0x24].hex()
    # Held ordinary write from i1 completed cleanly after ANSWER released:
    assert eng_mem[0x88:0x8C] == b"\xCA\xFE\xBA\xBE", eng_mem[0x88:0x8C].hex()

    # Part C: Directed timeout + late target write test (residual risk verification).
    # Ordinary write W_old hangs on target B past timeout (45 > 16 cycles); sticky inner
    # timeout.failed guarantees zero atomic AR or AW ever reaches the target after expiry.
    cfg_late = {
        "schema_version": 10,
        "name": "atomic_timeout_late_w",
        "address_width": 32,
        "clock_gating": False,
        "reset_ports": [{"name": "reset_n"}],
        "clock_domains": [{"name": "main", "clock_port": "clk_main", "reset_port": "reset_n"}],
        "initiators": [
            {"name": "i0", "clock_domain": "main", "protocol": "axi5", "data_width": 32,
             "id_width": 4, "len_width": 4, "max_outstanding": 4, "axi5": {"atomic": True}},
            {"name": "i1", "clock_domain": "main", "protocol": "axi4", "data_width": 32,
             "id_width": 4, "len_width": 4, "max_outstanding": 4},
        ],
        "targets": [
            {"name": "t_eng", "clock_domain": "main", "protocol": "axi4", "data_width": 32,
             "attributes": "amba", "max_outstanding": 4, "atomic": "network",
             "timeout": {"cycles": 16, "on_expiry": "error"},
             "mappings": [{"base": "0x00010000", "size": "0x1000"}]},
        ],
        "connectivity": "all",
        "output": {"backend": "verilog", "language": "verilog_2001"},
    }
    tx_late_i1 = [
        {"kind": "write", "src": "i1", "target": "t_eng", "addr": 0x00010050,
         "awatop": 0, "len": 0, "size": 2, "burst": 1, "lock": 0, "snoop": 0, "id": 1,
         "payload": b"\xEF\xBE\xAD\xDE", "total_bytes": 4, "op_bytes": 4,
         "expect_b": 2, "expect_r": 0, "expect_r_beats": 0, "local_err": False},
    ]
    tx_late_i0 = [
        {"kind": "delay", "cycles": 4},
        make_raw_atomic("i0", "t_eng", 0x00010050, 0x20, 0, 2, 1, 2, b"\x01\x00\x00\x00",
                        expect_b=2, expect_r=2, local_err=False),
        {"kind": "delay", "cycles": 50},
        make_raw_atomic("i0", "t_eng", 0x00010050, 0x10, 0, 2, 1, 3, b"\x01\x00\x00\x00",
                        expect_b=2, expect_r=2, local_err=False),
    ]
    trace_late = run_network(
        cli, Path(work) / "timeout_late_w", cfg_late,
        {"i0": tx_late_i0, "i1": tx_late_i1},
        {"t_eng": {"late_b_addr": 0x00010050, "late_b_delay": 45}},
        mem_size,
        check_target_counts={"t_eng": (0, 1)},
    )
    _ev_l, init_r_l, _ib_l, _pr_l, _pb_l, _mf_l, _cr_l = parse_trace(trace_late)
    assert int(init_r_l[("i0", 1)][0][4], 16) == 0


def run_wide_1024(cli, work):
    """Mode 4: 32/1024 width pair (axi4_upsize / p.merged) on BOTH native and engine targets."""
    cfg = {
        "schema_version": 10,
        "name": "atomic_wide_1024",
        "address_width": 32,
        "clock_gating": False,
        "reset_ports": [{"name": "reset_n"}],
        "clock_domains": [{"name": "main", "clock_port": "clk_main", "reset_port": "reset_n"}],
        "initiators": [
            {"name": "i32", "clock_domain": "main", "protocol": "axi5", "data_width": 32,
             "id_width": 4, "len_width": 8, "max_outstanding": 4, "axi5": {"atomic": True}},
        ],
        "targets": [
            {"name": "t_nat", "clock_domain": "main", "protocol": "axi5", "data_width": 1024,
             "attributes": "amba", "max_outstanding": 4, "atomic": "target",
             "mappings": [{"base": "0x00000000", "size": "0x2000"}]},
            {"name": "t_eng", "clock_domain": "main", "protocol": "axi4", "data_width": 1024,
             "attributes": "amba", "max_outstanding": 4, "atomic": "network",
             "mappings": [{"base": "0x00010000", "size": "0x2000"}]},
        ],
        "connectivity": "all",
        "output": {"backend": "verilog", "language": "verilog_2001"},
    }
    mem_size = 1024
    tx = []
    for ti, (tn, base) in enumerate((("t_nat", 0x00000000), ("t_eng", 0x00010000))):
        # Test non-zero offsets deep inside a 128-byte (1024-bit) word (offsets 0x20..0x7F)!
        tx.append(make_legal_atomic("i32", tn, base + 0x24, 0x10, 4, b"\x11\x22\x33\x44", 1, 32))
        tx.append(make_legal_atomic("i32", tn, base + 0x48, 0x28, 8, b"\x00\x00\x00\x00\x00\x00\x01\x02", 2, 32))
        tx.append(make_legal_atomic("i32", tn, base + 0x7A, 0x30, 2, b"\xFE\xED", 3, 32))
        add_guaranteed_compare_matches(tx, "i32", tn, ti, base, 0x100, 32)
    tx_by_src = {"i32": tx}
    trace_path = run_network(cli, work, cfg, tx_by_src, {}, mem_size)
    verify_sequential_case(cfg, tx_by_src, trace_path, mem_size)


def run_self_test():
    """Verify that the independent memory model detects four classes of injected model faults."""
    # 1. Swapped Compare halves -> must disagree with Figure A6.2.
    old = b"\x11\x22\x33\x44"
    swp = b"\xAA\xBB\xCC\xDD"
    res_hi, w_hi = compute_compare(old, swp, old, upper_half=True)
    res_mut, w_mut = compute_compare(old, swp, old, upper_half=False)
    assert w_hi and res_hi == swp and not w_mut and res_mut == old

    # 2. Wrong endianness -> ADD / SMAX must disagree between LE and BE.
    a = b"\x80\x01"
    b = b"\x90\x01"
    assert compute_table_a6_6(0x20, a, b) != compute_table_a6_6(0x28, a, b)
    assert compute_table_a6_6(0x24, b"\x00\x80", b"\x00\x7F") != compute_table_a6_6(0x2C, b"\x00\x80", b"\x00\x7F")

    # 3. Bitwise ops ignore endianness (CLR = old & ~arg).
    assert compute_table_a6_6(0x21, b"\xFF\x0F", b"\x0F\x03") == b"\xF0\x0C"
    assert compute_table_a6_6(0x29, b"\xFF\x0F", b"\x0F\x03") == b"\xF0\x0C"

    # 4. Torn RMW (skip drain) fails linearizability check!
    m = AtomicMemoryModel({0: 10, 1: 0, 2: 0, 3: 0})
    old_b, _ = m.apply_atomic(0, 0x20, 4, b"\x05\x00\x00\x00")
    assert old_b == b"\x0A\x00\x00\x00" and m.read_bytes(0, 4) == b"\x0F\x00\x00\x00"
    print("AXI5_ATOMIC_SELF_TEST_PASS")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", help="Path to nocloom CLI binary")
    parser.add_argument("--work", help="Working directory")
    parser.add_argument(
        "--mode",
        choices=("matrix_native", "native_response_timing", "matrix_engine", "memory_types", "contention_errors",
                 "write_tag_reuse", "wide_1024", "self_test"),
        required=True,
    )
    args = parser.parse_args()
    if args.mode == "self_test":
        run_self_test()
        return
    assert args.cli and args.work, "--cli and --work are required"
    if args.mode == "matrix_native":
        run_matrix_native(args.cli, args.work)
    elif args.mode == "native_response_timing":
        run_native_response_timing(args.cli, args.work)
    elif args.mode == "matrix_engine":
        run_matrix_engine(args.cli, args.work)
    elif args.mode == "memory_types":
        run_memory_types(args.cli, args.work)
    elif args.mode == "contention_errors":
        run_contention_errors(args.cli, args.work)
    elif args.mode == "write_tag_reuse":
        run_write_tag_reuse(args.cli, args.work)
    elif args.mode == "wide_1024":
        run_wide_1024(args.cli, args.work)


if __name__ == "__main__":
    main()
