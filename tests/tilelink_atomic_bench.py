"""Check TL-UH atomic messages against an independent TileLink memory model.

The bench sends ArithmeticData and LogicalData through generated networks and replays the order
that each target observed. The model is written from TileLink 1.8.1 sections 8.2.1 and 8.2.2.
It is separate from the AXI model of axi5_atomic_bench.py, and the two models must agree on every
operation that crosses the two protocols.
"""

import argparse
import json
from pathlib import Path
import random
import subprocess
import tempfile

from axi5_atomic_bench import (
    AtomicMemoryModel,
    compute_table_a6_6,
    extract_r_bytes,
    generate_initiator_driver,
    generate_target_model,
    generate_verilog_alu_func,
    init_byte,
    make_legal_atomic,
)
from cross_hardware_sim import simulate
from sim_engine import generated_rtl

ARITHMETIC, LOGICAL = 2, 3
PARAMS = {ARITHMETIC: ("MIN", "MAX", "MINU", "MAXU", "ADD"), LOGICAL: ("XOR", "OR", "AND", "SWAP")}
ALL_OPS = [(opcode, param) for opcode in (ARITHMETIC, LOGICAL) for param in range(len(PARAMS[opcode]))]

# The AXI5 form of each TileLink operation (IHI 0022 tables A6.8 and A6.9): AWATOP and whether the
# operand travels inverted. AND has no AXI5 operation, so it is CLR of the inverted operand.
TL_TO_AWATOP = {
    (ARITHMETIC, 0): (0x25, False), (ARITHMETIC, 1): (0x24, False), (ARITHMETIC, 2): (0x27, False),
    (ARITHMETIC, 3): (0x26, False), (ARITHMETIC, 4): (0x20, False),
    (LOGICAL, 0): (0x22, False), (LOGICAL, 1): (0x23, False), (LOGICAL, 2): (0x21, True),
    (LOGICAL, 3): (0x30, False),
}
# The TileLink form of each AXI5 operation, by AWATOP[2:0] of a Store or a Load.
AWATOP_TO_TL = {
    0: (ARITHMETIC, 4, False), 1: (LOGICAL, 2, True), 2: (LOGICAL, 0, False),
    3: (LOGICAL, 1, False), 4: (ARITHMETIC, 1, False), 5: (ARITHMETIC, 0, False),
    6: (ARITHMETIC, 3, False), 7: (ARITHMETIC, 2, False),
}


def tl_atomic(opcode, param, old, operand):
    """The value that a TileLink atomic message stores (little-endian operands)."""
    n = len(old)
    assert len(operand) == n
    a, b = int.from_bytes(old, "little"), int.from_bytes(operand, "little")
    top = 1 << (8 * n)

    def signed(x):
        return x - top if x >> (8 * n - 1) else x

    name = PARAMS[opcode][param]
    if name == "MIN":
        r = a if signed(a) <= signed(b) else b
    elif name == "MAX":
        r = a if signed(a) >= signed(b) else b
    elif name == "MINU":
        r = min(a, b)
    elif name == "MAXU":
        r = max(a, b)
    elif name == "ADD":
        r = (a + b) % top
    elif name == "XOR":
        r = a ^ b
    elif name == "OR":
        r = a | b
    elif name == "AND":
        r = a & b
    else:
        r = b
    return r.to_bytes(n, "little")


def invert(data):
    return bytes(x ^ 0xFF for x in data)


class Memory:
    def __init__(self, target_index, base, size):
        self.base = base
        self.data = bytearray(init_byte(target_index, k) for k in range(size))

    def read(self, address, n):
        return bytes(self.data[address - self.base:address - self.base + n])

    def write(self, address, data, mask=None):
        for k, value in enumerate(data):
            if mask is None or (mask >> k) & 1:
                self.data[address - self.base + k] = value


# ---------------- TileLink initiator model ----------------

def message(kind, address, size, source, data=b"", param=0, delay=0, gap=0, masks=None,
            corrupt=(), opcode=None, expect="ok", note=""):
    """One A message. size is log2 of its bytes; data holds the operand or the Put bytes."""
    return {"kind": kind, "address": address, "size": size, "source": source, "data": bytes(data),
            "param": param, "delay": delay, "gap": gap, "masks": masks, "corrupt": set(corrupt),
            "opcode": opcode, "expect": expect, "note": note}


def a_beats(msg, width):
    """(data, mask, corrupt) of each A beat."""
    lanes = width // 8
    n = 1 << msg["size"]
    count = max(1, n // lanes) if msg["kind"] != "get" else 1
    beats = []
    for k in range(count):
        lane0 = msg["address"] % lanes if n < lanes else 0
        word = mask = 0
        for j in range(min(n, lanes)):
            index = k * lanes + j
            value = msg["data"][index] if index < len(msg["data"]) else 0
            word |= value << (8 * (lane0 + j))
            mask |= 1 << (lane0 + j)
        if msg["masks"] is not None:
            mask = msg["masks"][k]
        beats.append((word, mask, int(k in msg["corrupt"])))
    return beats


def a_opcode(msg):
    if msg["opcode"] is not None:
        return msg["opcode"]
    return {"get": 4, "put": 0, "arith": ARITHMETIC, "logic": LOGICAL}[msg["kind"]]


def tl_initiator_model(icfg, index, ports, script, stall):
    """A scripted A sender, a D receiver with random stalls and the D protocol checks."""
    name, width = icfg["name"], icfg["data_width"]
    lanes = width // 8
    p = f"nl_i_{name}_"
    source_bits = ports[p + "a_source"]["width"]
    size_bits = ports[p + "a_size"]["width"]
    sources = 1 << source_bits
    body = []
    for idx, msg in enumerate(script):
        if msg["kind"] == "delay":
            body.append(f"    repeat ({msg['cycles']}) @(negedge clk_main);")
            continue
        if msg["kind"] == "idle":
            body.append(f"    {name}_g = 0; while ({name}_inflight != 0) begin @(negedge clk_main); "
                        f"{name}_g = {name}_g + 1; if ({name}_g > 60000) begin "
                        f'$display("ASSERT_FAIL: {name} IDLE_HANG at {idx}"); $finish; end end')
            continue
        if msg["kind"] == "set":
            body.append(f"    {msg['flag']} = {msg['value']};")
            continue
        n = 1 << msg["size"]
        response_beats = max(1, n // lanes) if msg["kind"] != "put" else 1
        response_opcode = 0 if msg["kind"] == "put" else 1
        source = msg["source"]
        beats = a_beats(msg, width)
        body.append(f"    // {idx}: {msg['kind']} {msg['note']}")
        if msg["delay"]:
            body.append(f"    repeat ({msg['delay']}) @(negedge clk_main);")
        body.append(f"    if ({name}_busy[{source}]) begin "
                    f'$display("ASSERT_FAIL: {name} SCRIPT_SOURCE_REUSE at {idx}"); $finish; end')
        body.append(f"    {p}a_opcode = 3'd{a_opcode(msg)}; {p}a_param = 3'd{msg['param']}; "
                    f"{p}a_size = {size_bits}'d{msg['size']}; {p}a_source = {source_bits}'d{source}; "
                    f"{p}a_address = 32'h{msg['address']:x};")
        for k, (word, mask, corrupt) in enumerate(beats):
            body.append(f"    {p}a_data = {width}'h{word:x}; {p}a_mask = {lanes}'h{mask:x}; "
                        f"{p}a_corrupt = 1'b{corrupt}; {p}a_valid = 1; @(posedge clk_main);")
            body.append(f"    {name}_g = 0; while (!{p}a_ready) begin {name}_g = {name}_g + 1; "
                        f"if ({name}_g > 20000) begin "
                        f'$display("ASSERT_FAIL: {name} A_HANG at {idx}"); $finish; end '
                        f"@(posedge clk_main); end")
            if k == 0:
                body.append(f"    {name}_busy[{source}] = 1; {name}_a_done[{source}] = 0; "
                            f"{name}_index[{source}] = {idx}; {name}_opcode[{source}] = {response_opcode}; "
                            f"{name}_size[{source}] = {msg['size']}; {name}_beats[{source}] = {response_beats}; "
                            f"{name}_inflight = {name}_inflight + 1; "
                            f'$fwrite(trace_fd, "TL_A {name} {idx} {source}\\n");')
            if k == len(beats) - 1:
                body.append(f"    {name}_a_done[{source}] = 1;")
            body.append(f"    @(negedge clk_main); {p}a_valid = 0;")
            if msg["gap"]:
                body.append(f"    repeat ({msg['gap']}) @(negedge clk_main);")
    ready = f"({name}_lfsr[2:0] != 3'd0)" if stall else "1'b1"
    # The script sets {name}_hold to stop taking D beats, so responses back up into the network.
    return f"""
  // ---------------- TileLink initiator {name} ({width} bits) ----------------
  integer {name}_g, {name}_inflight, {name}_k, {name}_d_left, {name}_d_beat;
  reg {name}_busy [0:{sources - 1}];
  reg {name}_a_done [0:{sources - 1}];
  integer {name}_index [0:{sources - 1}];
  integer {name}_opcode [0:{sources - 1}];
  integer {name}_size [0:{sources - 1}];
  integer {name}_beats [0:{sources - 1}];
  reg {name}_d_active, {name}_d_denied, {name}_hold;
  reg [{source_bits - 1}:0] {name}_d_source;
  reg [15:0] {name}_lfsr;
  initial begin : run_{name}
    {name}_inflight = 0; {name}_d_active = 0; {name}_d_left = 0; {name}_d_beat = 0; {name}_hold = 0;
    {name}_lfsr = 16'h{0xACE1 + 77 * index:04x};
    for ({name}_k = 0; {name}_k < {sources}; {name}_k = {name}_k + 1) begin
      {name}_busy[{name}_k] = 0; {name}_a_done[{name}_k] = 0;
    end
    wait (reset_n);
    repeat (3) @(negedge clk_main);
{chr(10).join(body)}
    {name}_g = 0;
    while ({name}_inflight != 0) begin
      @(negedge clk_main);
      {name}_g = {name}_g + 1;
      if ({name}_g > 60000) begin $display("ASSERT_FAIL: {name} D_HANG inflight=%0d", {name}_inflight); $finish; end
    end
    done[{index}] = 1;
  end
  always @(negedge clk_main) begin : ready_{name}
    {name}_lfsr <= {{{name}_lfsr[14:0], {name}_lfsr[15] ^ {name}_lfsr[13] ^ {name}_lfsr[12] ^ {name}_lfsr[10]}};
    {p}d_ready <= reset_n && !{name}_hold && {ready};
  end
  // D after the last A beat, the beat count of the size, one denied value in a message and
  // corrupt on every denied data beat (TileLink 1.8.1 sections 4.2 and 4.4).
  always @(posedge clk_main) begin : check_{name}
    if (reset_n && {p}d_valid && {p}d_ready) begin
      if (!{name}_d_active) begin
        if (!{name}_busy[{p}d_source]) begin $display("ASSERT_FAIL: {name} D_WITHOUT_A source=%0d", {p}d_source); $finish; end
        if (!{name}_a_done[{p}d_source]) begin $display("ASSERT_FAIL: {name} D_BEFORE_LAST_A source=%0d", {p}d_source); $finish; end
        {name}_d_source = {p}d_source; {name}_d_denied = {p}d_denied;
        {name}_d_left = {name}_beats[{p}d_source]; {name}_d_beat = 0; {name}_d_active = 1;
      end
      if ({p}d_source != {name}_d_source) begin $display("ASSERT_FAIL: {name} D_INTERLEAVED"); $finish; end
      if ({p}d_denied != {name}_d_denied) begin $display("ASSERT_FAIL: {name} D_DENIED_CHANGED"); $finish; end
      if ({p}d_opcode != {name}_opcode[{name}_d_source] || {p}d_size != {name}_size[{name}_d_source] || {p}d_param != 0) begin
        $display("ASSERT_FAIL: {name} D_FORM opcode=%0d size=%0d", {p}d_opcode, {p}d_size); $finish; end
      if (({p}d_opcode == 1 && {p}d_denied && !{p}d_corrupt) || ({p}d_opcode != 1 && {p}d_corrupt)) begin
        $display("ASSERT_FAIL: {name} D_CORRUPT_RULE"); $finish; end
      $fwrite(trace_fd, "TL_D {name} %0d %0d %0d %0d %0d %0x\\n", {name}_index[{name}_d_source],
              {name}_d_beat, {p}d_opcode, {p}d_denied, {p}d_corrupt, {p}d_data);
      {name}_d_beat = {name}_d_beat + 1;
      {name}_d_left = {name}_d_left - 1;
      if ({name}_d_left == 0) begin
        {name}_d_active = 0; {name}_busy[{name}_d_source] = 0; {name}_inflight = {name}_inflight - 1;
      end
    end
  end
"""


# ---------------- TileLink target model ----------------

TL_ALU = r"""
function automatic [63:0] tl_alu(input [2:0] opcode, input [2:0] param, input integer nbytes,
                                 input [63:0] old_v, input [63:0] arg_v);
  reg signed [63:0] sa, sb;
  reg [63:0] ua, ub, r, keep;
  integer shift;
  begin
    shift = 64 - 8 * nbytes;
    keep = 64'hFFFFFFFFFFFFFFFF >> shift;
    ua = old_v & keep; ub = arg_v & keep;
    sa = ua << shift; sa = sa >>> shift;
    sb = ub << shift; sb = sb >>> shift;
    r = ub;
    if (opcode == 3'd2) begin
      case (param)
        3'd0: r = (sa <= sb) ? ua : ub;
        3'd1: r = (sa >= sb) ? ua : ub;
        3'd2: r = (ua <= ub) ? ua : ub;
        3'd3: r = (ua >= ub) ? ua : ub;
        default: r = ua + ub;
      endcase
    end else begin
      case (param)
        3'd0: r = ua ^ ub;
        3'd1: r = ua | ub;
        3'd2: r = ua & ub;
        default: r = ub;
      endcase
    end
    tl_alu = r & keep;
  end
endfunction
"""


def tl_target_model(tcfg, ports, mem_size, opts):
    """A TL-UH target with memory. It checks every A message and executes atomic messages."""
    name, width = tcfg["name"], tcfg["data_width"]
    lanes = width // 8
    p = f"nl_t_{name}_"
    base = int(tcfg["mappings"][0]["base"], 0)
    has_source = (p + "a_source") in ports
    source_bits = ports[p + "a_source"]["width"] if has_source else 1
    source = f"{p}a_source" if has_source else "1'b0"
    size_bits = ports[p + "a_size"]["width"]
    deny = opts.get("deny", -1)
    # A target that breaks section 4.4: denied data beats without corrupt.
    plain = opts.get("deny_plain", -1)
    corrupt = opts.get("corrupt", -1)
    corrupt_beat = opts.get("corrupt_beat", 0)
    delay = opts.get("d_delay", 1)
    stall = opts.get("a_stall", True)
    # d_pause = (beats, cycles, address): after that many D beats the target shows no D beat for
    # that many cycles. The atomic message at the address must reach it with at least 20 of them
    # left, so it waits for D while no D beat is offered.
    pause_beats, pause_cycles, late = opts.get("d_pause", (0, 0, None))
    hold_atomic = "" if late is None else f"""
          if (({name}_m_opcode == 3'd2 || {name}_m_opcode == 3'd3) && 32'h{base:x} + {name}_m_address == 32'h{late:x} &&
              !({name}_paused && {name}_q_wait > 20)) begin
            $display("ASSERT_FAIL: {name} ATOMIC_OUTSIDE_PAUSE beats=%0d wait=%0d", {name}_d_beats, {name}_q_wait); $finish; end"""
    pause = "" if late is None else f"""
      if ({p}d_valid && {p}d_ready) begin
        {name}_d_beats = {name}_d_beats + 1;
        if ({name}_d_beats == {pause_beats}) begin {name}_q_wait = {pause_cycles}; {name}_paused = 1; end
      end
      if ({name}_paused && {name}_q_wait == 0) {name}_paused = 0;"""
    # With on_expiry: report, timed_out may rise only while the script hangs this target. The
    # target resumes when it rises, and a hang that it does not report fails.
    watch = "" if not opts.get("watch_timeout") else f"""
  integer {name}_hung;
  reg {name}_expired;
  initial begin {name}_hung = 0; {name}_expired = 0; end
  always @(posedge clk_main) begin : watch_{name}
    if (reset_n && {p}timed_out && !{name}_expired) begin
      if (!hang_{name}) begin $display("ASSERT_FAIL: {name} FALSE_TIMEOUT at %0t", $time); $finish; end
      {name}_expired = 1; hang_{name} = 0; {name}_hung = 0;
      $fwrite(trace_fd, "TL_TIMEOUT {name}\\n");
    end
    if (!{p}timed_out) {name}_expired = 0;
    if (hang_{name}) {name}_hung = {name}_hung + 1;
    if ({name}_hung > 200) begin $display("ASSERT_FAIL: {name} HANG_NOT_REPORTED"); $finish; end
  end
"""
    a_ready = f"({name}_lfsr[1:0] != 2'd0)" if stall else "1'b1"
    d_source = f"{p}d_source <= {name}_q_source[{name}_q_head];" if has_source else ""
    d_sink = f"{p}d_sink = 0;" if (p + "d_sink") in ports else ""
    init = "\n".join(f"    mem_{name}[{k}] = 8'h{init_byte(opts['index'], k):02x};"
                     for k in range(mem_size))
    return f"""
  // ---------------- TileLink target {name} ({width} bits) ----------------
  reg [2:0] {name}_m_opcode, {name}_m_param;
  reg [{size_bits - 1}:0] {name}_m_size;
  reg [{source_bits - 1}:0] {name}_m_source;
  reg [31:0] {name}_m_address;
  integer {name}_m_beat, {name}_n, {name}_count, {name}_i, {name}_k, {name}_lane, {name}_off;
  reg [7:0] {name}_m_data [0:4095];
  reg {name}_m_mask [0:4095];
  reg [{source_bits - 1}:0] {name}_q_source [0:255];
  reg [2:0] {name}_q_opcode [0:255];
  reg [{size_bits - 1}:0] {name}_q_size [0:255];
  reg [{width - 1}:0] {name}_q_data [0:255];
  reg {name}_q_denied [0:255];
  reg {name}_q_corrupt [0:255];
  integer {name}_q_head, {name}_q_tail, {name}_q_count, {name}_q_wait;
  reg [63:0] {name}_old, {name}_arg, {name}_new;
  reg [{width - 1}:0] {name}_word;
  reg {name}_refuse, {name}_spoil, {name}_plain, {name}_paused;
  integer {name}_d_beats;
  reg [15:0] {name}_lfsr;
  initial begin : init_{name}
    acc_count_{name} = 0; aw_count_{name} = 0; ar_count_{name} = 0;
    hang_{name} = 0; hold_probe_{name} = 0;
    {name}_m_beat = 0; {name}_q_head = 0; {name}_q_tail = 0; {name}_q_count = 0; {name}_q_wait = 0;
    {name}_d_beats = 0; {name}_paused = 0;
    {name}_lfsr = 16'h{0x1D0F + 97 * opts['index']:04x};
    {p}a_ready = 0; {p}d_valid = 0; {p}d_opcode = 0; {p}d_param = 0; {p}d_size = 0;
    {p}d_denied = 0; {p}d_corrupt = 0; {p}d_data = 0; {d_sink}
{init}
  end
  always @(posedge clk_main) begin : step_{name}
    if (!reset_n) begin
      {name}_m_beat = 0; {name}_q_head = 0; {name}_q_tail = 0; {name}_q_count = 0; {name}_q_wait = 0;
    end else begin
      if ({name}_q_wait > 0) {name}_q_wait = {name}_q_wait - 1;{pause}
      if ({p}d_valid && {p}d_ready) begin
        {name}_q_head = ({name}_q_head + 1) % 256; {name}_q_count = {name}_q_count - 1;
      end
      if ({p}a_valid && {p}a_ready) begin
        {name}_n = 1 << {p}a_size;
        {name}_count = ({p}a_opcode < 4 && {name}_n > {lanes}) ? {name}_n / {lanes} : 1;
        if ({name}_m_beat == 0) begin
          {name}_m_opcode = {p}a_opcode; {name}_m_param = {p}a_param; {name}_m_size = {p}a_size;
          {name}_m_source = {source}; {name}_m_address = {p}a_address;
          if ({p}a_address % {name}_n != 0 || {p}a_opcode > 4) begin
            $display("ASSERT_FAIL: {name} A_FORM opcode=%0d address=%0x size=%0d", {p}a_opcode, {p}a_address, {p}a_size); $finish; end
        end else if ({p}a_opcode != {name}_m_opcode || {p}a_param != {name}_m_param || {p}a_size != {name}_m_size ||
                     {source} != {name}_m_source || {p}a_address != {name}_m_address) begin
          $display("ASSERT_FAIL: {name} A_CONTROL_CHANGED"); $finish;
        end
        if ({p}a_corrupt) begin $display("ASSERT_FAIL: {name} A_CORRUPT"); $finish; end
        {name}_lane = ({name}_n >= {lanes}) ? 0 : ({p}a_address % {lanes});
        for ({name}_i = 0; {name}_i < {lanes} && {name}_i < {name}_n; {name}_i = {name}_i + 1) begin
          {name}_m_data[{name}_m_beat * {lanes} + {name}_i] = {p}a_data[({name}_lane + {name}_i) * 8 +: 8];
          {name}_m_mask[{name}_m_beat * {lanes} + {name}_i] = {p}a_mask[{name}_lane + {name}_i];
        end
        // Every message but PutPartialData selects exactly its own byte lanes (section 4.5).
        for ({name}_i = 0; {name}_i < {lanes}; {name}_i = {name}_i + 1) begin
          if ({p}a_opcode != 1 && {p}a_mask[{name}_i] !=
              ({name}_i >= {name}_lane && {name}_i < {name}_lane + {name}_n)) begin
            $display("ASSERT_FAIL: {name} A_MASK opcode=%0d mask=%0x", {p}a_opcode, {p}a_mask); $finish; end
        end
        {name}_m_beat = {name}_m_beat + 1;
        if ({name}_m_beat == {name}_count) begin
          acc_count_{name} = acc_count_{name} + 1;
          {name}_off = {name}_m_address;
          {name}_refuse = 0; {name}_spoil = 0; {name}_plain = 0;
          {name}_count = ({name}_n > {lanes}) ? {name}_n / {lanes} : 1;
          if ({name}_m_opcode == 3'd2 || {name}_m_opcode == 3'd3) begin
            aw_count_{name} = aw_count_{name} + 1;
            if ({name}_n > 8 || ({name}_m_opcode == 3'd2 && {name}_m_param > 4) ||
                ({name}_m_opcode == 3'd3 && {name}_m_param > 3)) begin
              $display("ASSERT_FAIL: {name} ATOMIC_FORM opcode=%0d param=%0d size=%0d", {name}_m_opcode, {name}_m_param, {name}_m_size); $finish; end
            {name}_plain = (32'h{base:x} + {name}_m_address) == 32'h{plain & 0xFFFFFFFF:x};
            {name}_refuse = {name}_plain || (32'h{base:x} + {name}_m_address) == 32'h{deny & 0xFFFFFFFF:x};
            {name}_spoil = (32'h{base:x} + {name}_m_address) == 32'h{corrupt & 0xFFFFFFFF:x};
            {name}_old = 64'd0; {name}_arg = 64'd0;
            for ({name}_i = 0; {name}_i < {name}_n; {name}_i = {name}_i + 1) begin
              {name}_old[{name}_i * 8 +: 8] = mem_{name}[{name}_off + {name}_i];
              {name}_arg[{name}_i * 8 +: 8] = {name}_m_data[{name}_i];
            end
            {name}_new = tl_alu({name}_m_opcode, {name}_m_param, {name}_n, {name}_old, {name}_arg);
            if (!{name}_refuse)
              for ({name}_i = 0; {name}_i < {name}_n; {name}_i = {name}_i + 1)
                mem_{name}[{name}_off + {name}_i] = {name}_new[{name}_i * 8 +: 8];
            $fwrite(trace_fd, "TL_TGT_ATOM {name} %0d %0d %08x %0d %0d ", {name}_m_opcode, {name}_m_param,
                    32'h{base:x} + {name}_m_address, {name}_n, {name}_refuse);
            for ({name}_i = 0; {name}_i < {name}_n; {name}_i = {name}_i + 1)
              $fwrite(trace_fd, "%02x", {name}_m_data[{name}_i]);
            $fwrite(trace_fd, "\\n");
          end else if ({name}_m_opcode == 3'd4) begin
            ar_count_{name} = ar_count_{name} + 1;
          end else begin
            aw_count_{name} = aw_count_{name} + 1;
            $fwrite(trace_fd, "TL_TGT_PUT {name} %08x %0d ", 32'h{base:x} + {name}_m_address, {name}_n);
            for ({name}_i = 0; {name}_i < {name}_n; {name}_i = {name}_i + 1) begin
              if ({name}_m_mask[{name}_i]) mem_{name}[{name}_off + {name}_i] = {name}_m_data[{name}_i];
              $fwrite(trace_fd, "%02x%0d", {name}_m_data[{name}_i], {name}_m_mask[{name}_i]);
            end
            $fwrite(trace_fd, "\\n");
          end
          // The response: one AccessAck, or the data beats of a Get or of an atomic message.
          if ({name}_m_opcode == 3'd0 || {name}_m_opcode == 3'd1) {name}_count = 1;
          for ({name}_k = 0; {name}_k < {name}_count; {name}_k = {name}_k + 1) begin
            {name}_word = {width}'d0;
            for ({name}_i = 0; {name}_i < {lanes} && {name}_i < {name}_n; {name}_i = {name}_i + 1) begin
              if ({name}_m_opcode == 3'd4)
                {name}_word[({name}_lane + {name}_i) * 8 +: 8] = mem_{name}[{name}_off + {name}_k * {lanes} + {name}_i];
              else if ({name}_m_opcode >= 3'd2 && !{name}_refuse)
                {name}_word[({name}_lane + {name}_i) * 8 +: 8] = {name}_old[({name}_k * {lanes} + {name}_i) * 8 +: 8];
            end
            {name}_q_source[{name}_q_tail] = {name}_m_source;
            {name}_q_opcode[{name}_q_tail] = ({name}_m_opcode < 2) ? 3'd0 : 3'd1;
            {name}_q_size[{name}_q_tail] = {name}_m_size;
            {name}_q_data[{name}_q_tail] = {name}_word;
            {name}_q_denied[{name}_q_tail] = {name}_refuse;
            {name}_q_corrupt[{name}_q_tail] = ({name}_refuse && !{name}_plain) ||
                                              ({name}_spoil && {name}_k == {corrupt_beat});
            {name}_q_tail = ({name}_q_tail + 1) % 256; {name}_q_count = {name}_q_count + 1;
          end
          if ({name}_q_wait == 0) {name}_q_wait = {delay};{hold_atomic}
          {name}_m_beat = 0;
        end
      end
    end
  end
  always @(negedge clk_main) begin : drive_{name}
    {name}_lfsr <= {{{name}_lfsr[14:0], {name}_lfsr[15] ^ {name}_lfsr[13] ^ {name}_lfsr[12] ^ {name}_lfsr[10]}};
    if (!reset_n) begin
      {p}a_ready <= 0; {p}d_valid <= 0;
    end else begin
      {p}a_ready <= !hang_{name} && ({name}_q_count < 200) && {a_ready};
      if (!hang_{name} && {name}_q_count > 0 && {name}_q_wait == 0) begin
        {p}d_valid <= 1;
        {p}d_opcode <= {name}_q_opcode[{name}_q_head]; {p}d_size <= {name}_q_size[{name}_q_head];
        {p}d_data <= {name}_q_data[{name}_q_head]; {p}d_denied <= {name}_q_denied[{name}_q_head];
        {p}d_corrupt <= {name}_q_corrupt[{name}_q_head]; {d_source}
      end else begin
        {p}d_valid <= 0;
      end
    end
  end
{watch}"""


# ---------------- Testbench and run ----------------

def is_tl(endpoint):
    return endpoint["protocol"] == "tl_uh"


def build_tb(cfg, ports, scripts, target_opts, mem_size, trace_path, untouched=(), stall=True):
    by_name = {port["name"]: port for port in ports}
    decls, clear = [], []
    for target in cfg["targets"]:
        t = target["name"]
        decls += [f"  reg [7:0] mem_{t} [0:{mem_size - 1}];", f"  integer acc_count_{t};",
                  f"  integer aw_count_{t};", f"  integer ar_count_{t};", f"  reg hang_{t};",
                  f"  reg hold_probe_{t};"]
    for port in ports:
        if port["direction"] == "input":
            decls.append(f"  reg [{port['width'] - 1}:0] {port['name']};")
            if port["name"] not in ("clk_main", "reset_n"):
                clear.append(f"    {port['name']} = 0;")
        else:
            decls.append(f"  wire [{port['width'] - 1}:0] {port['name']};")
    connect = ", ".join(f".{port['name']}({port['name']})" for port in ports)
    count = len(cfg["initiators"])
    target_models = []
    for index, target in enumerate(cfg["targets"]):
        opts = dict(target_opts.get(target["name"], {}), index=index)
        target_models.append(tl_target_model(target, by_name, mem_size, opts) if is_tl(target)
                      else generate_target_model(target, index, by_name, mem_size, opts))
    drivers = []
    for index, initiator in enumerate(cfg["initiators"]):
        script = scripts.get(initiator["name"], [])
        drivers.append(tl_initiator_model(initiator, index, by_name, script, stall) if is_tl(initiator)
                       else generate_initiator_driver(initiator, index, by_name, script))
    dumps = []
    for target in cfg["targets"]:
        t = target["name"]
        dumps.append(f'    $fwrite(trace_fd, "MEM_FINAL {t} ");')
        dumps.append(f'    for (dump_i = 0; dump_i < {mem_size}; dump_i = dump_i + 1) '
                     f'$fwrite(trace_fd, "%02x", mem_{t}[dump_i]);')
        dumps.append('    $fwrite(trace_fd, "\\n");')
        dumps.append(f'    $fwrite(trace_fd, "COUNT {t} %0d %0d %0d\\n", acc_count_{t}, aw_count_{t}, ar_count_{t});')
    checks = [f'    if (acc_count_{t} != 0) begin $display("ASSERT_FAIL: {t} had %0d accesses", '
              f"acc_count_{t}); $finish; end" for t in untouched]
    return f"""`timescale 1ns/1ps
module tb;
{chr(10).join(decls)}
  reg [{count - 1}:0] done;
  integer trace_fd, dump_i, watchdog;
{generate_verilog_alu_func()}
{TL_ALU}
  nocloom_{cfg['name']} dut ({connect});
  always #5 clk_main = ~clk_main;
  initial begin
    trace_fd = $fopen("{trace_path}", "w");
    clk_main = 0; reset_n = 0; done = 0;
{chr(10).join(clear)}
    repeat (4) @(negedge clk_main);
    reset_n = 1;
    watchdog = 0;
    while (done != {count}'b{'1' * count}) begin
      @(posedge clk_main);
      watchdog = watchdog + 1;
      if (watchdog > 400000) begin $display("ASSERT_FAIL: GLOBAL_TIMEOUT done=%b", done); $finish; end
    end
    repeat (8) @(posedge clk_main);
{chr(10).join(checks)}
{chr(10).join(dumps)}
    $fclose(trace_fd);
    $display("AXI_NETWORK_PASS");
    $finish;
  end
{"".join(target_models)}
{"".join(drivers)}
endmodule
"""


def run_network(cli, work, cfg, scripts, target_opts=None, mem_size=4096, untouched=(), stall=True):
    work = Path(work)
    work.mkdir(parents=True, exist_ok=True)
    (work / "config.yaml").write_text(json.dumps(cfg, indent=2) + "\n")
    out = Path(tempfile.mkdtemp(dir=work, prefix="gen_")) / "out"
    proc = subprocess.run([cli, "generate", str(work / "config.yaml"), "--out-dir", str(out)],
                          capture_output=True, text=True, timeout=300, check=False)
    assert proc.returncode == 0, f"generate failed:\n{proc.stderr}\n{proc.stdout}"
    (work / "network.v").write_text(generated_rtl(out / f"nocloom_{cfg['name']}.v"))
    ports = json.loads((out / f"nocloom_{cfg['name']}.map.json").read_text())["ports"]
    trace = work / "trace.txt"
    (work / "tb.sv").write_text(build_tb(cfg, ports, scripts, target_opts or {}, mem_size, trace,
                                         untouched, stall))
    rc = simulate(work, work / "cache")
    assert rc == 0, f"Simulation failed (rc={rc}) in {work}"
    return parse_trace(trace)


def parse_trace(path):
    trace = {"events": {}, "d": {}, "a": [], "final": {}, "count": {}, "b": {}, "r": {}, "order": [],
             "timeouts": []}
    for line in Path(path).read_text().splitlines():
        part = line.split()
        if not part:
            continue
        tag = part[0]
        if tag == "TGT_ORD_W":
            lanes = int(part[3])
            trace["events"].setdefault(part[1], []).append(
                ("write", int(part[2], 16), int(part[4], 16).to_bytes(lanes, "little"), int(part[5], 16)))
        elif tag == "TGT_ATOM":
            trace["events"].setdefault(part[1], []).append(
                ("axi", int(part[2], 16), int(part[3], 16), int(part[4]), int(part[5]), int(part[6]),
                 int(part[7]), bytes.fromhex(part[8])))
        elif tag == "TL_TGT_ATOM":
            trace["events"].setdefault(part[1], []).append(
                ("tl", int(part[2]), int(part[3]), int(part[4], 16), int(part[5]), int(part[6]),
                 bytes.fromhex(part[7])))
        elif tag == "TL_TGT_PUT":
            n = int(part[3])
            text = part[4]
            data = bytes(int(text[3 * k:3 * k + 2], 16) for k in range(n))
            mask = sum(int(text[3 * k + 2]) << k for k in range(n))
            trace["events"].setdefault(part[1], []).append(("write", int(part[2], 16), data, mask))
        elif tag == "TL_A":
            trace["a"].append((part[1], int(part[2])))
        elif tag == "TL_D":
            if int(part[3]) == 0:
                trace["order"].append((part[1], int(part[2])))
            trace["d"].setdefault((part[1], int(part[2])), []).append(
                (int(part[3]), int(part[4]), int(part[5]), int(part[6]), int(part[7], 16)))
        elif tag == "INIT_B":
            trace["b"][(part[1], int(part[2]))] = int(part[4])
        elif tag == "INIT_R":
            trace["r"].setdefault((part[1], int(part[2])), []).append(part[7])
        elif tag == "TL_TIMEOUT":
            trace["timeouts"].append(part[1])
        elif tag == "MEM_FINAL":
            trace["final"][part[1]] = bytes.fromhex(part[2])
        elif tag == "COUNT":
            trace["count"][part[1]] = tuple(int(x) for x in part[2:5])
    return trace


def d_bytes(msg, beats, width):
    """The bytes of the D data beats of a message, and its (denied, corrupt) flags per beat."""
    lanes = width // 8
    n = 1 << msg["size"]
    out = bytearray()
    for k, (_beat, _opcode, _denied, _corrupt, word) in enumerate(beats):
        lane0 = msg["address"] % lanes if n < lanes else 0
        for j in range(min(n, lanes)):
            out.append((word >> (8 * (lane0 + j))) & 0xFF)
    return bytes(out), [(b[2], b[3]) for b in beats]


def target_of(cfg, address):
    for index, target in enumerate(cfg["targets"]):
        base = int(target["mappings"][0]["base"], 0)
        if base <= address < base + int(target["mappings"][0]["size"], 0):
            return index, target
    return None, None


def expected_axi_form(target_width, n):
    """AWLEN and AWSIZE of an atomic of n bytes at an AXI target (one transfer when it fits)."""
    lanes = target_width // 8
    return (0, n.bit_length() - 1) if n <= lanes else (n // lanes - 1, lanes.bit_length() - 1)


def check_network(cfg, scripts, trace, mem_size=4096, target_opts=None):
    """Replay what each target observed and compare every answer with the model."""
    target_opts = target_opts or {}
    memories = {}
    pending = {}  # target -> atomic messages in the order of their A handshakes
    widths = {i["name"]: i["data_width"] for i in cfg["initiators"]}
    accepted = {}
    for name, idx in trace["a"]:
        accepted.setdefault(name, []).append(idx)
    tl_atomics = 0
    for index, target in enumerate(cfg["targets"]):
        memories[target["name"]] = Memory(index, int(target["mappings"][0]["base"], 0), mem_size)
        pending[target["name"]] = []
    # The atomic requests that must reach a target, per target, in issue order of each initiator.
    for initiator in cfg["initiators"]:
        name = initiator["name"]
        script = scripts.get(name, [])
        if is_tl(initiator):
            for idx in accepted.get(name, []):
                msg = script[idx]
                if msg["kind"] in ("arith", "logic") and msg["expect"] in ("ok", "denied_target", "corrupt_target", "any"):
                    _i, target = target_of(cfg, msg["address"])
                    pending[target["name"]].append(("tl", name, idx, msg))
        else:
            for idx, tx in enumerate(script):
                if tx.get("kind") == "atomic" and not tx["local_err"]:
                    _i, target = target_of(cfg, tx["addr"])
                    pending[target["name"]].append(("axi", name, idx, tx))
    answers = {}  # (initiator, idx) -> expected old bytes
    for target in cfg["targets"]:
        t = target["name"]
        memory = memories[t]
        mode = target.get("atomic", "none")
        events = trace["events"].get(t, [])
        queue = list(pending[t])
        if mode == "network":
            check_engine(target, memory, events, queue, trace, widths, answers)
        else:
            for event in events:
                if event[0] == "write":
                    lanes = len(event[2])
                    memory.write(event[1], event[2], event[3])
                    continue
                address = event[2] if event[0] == "axi" else event[3]
                match = next((q for q in queue if request_address(q) == address), None)
                assert match is not None, f"{t}: unexpected atomic at 0x{address:x}: {event}"
                queue.remove(match)
                kind, name, idx, req = match
                opcode, param, operand, returns = request_operation(kind, req)
                n = len(operand)
                old = memory.read(address, n)
                new = tl_atomic(opcode, param, old, operand)
                if event[0] == "axi":
                    _tag, awatop, _addr, awlen, awsize, awburst, total, payload = event
                    want, inverted = TL_TO_AWATOP[(opcode, param)]
                    if kind == "axi":
                        want, inverted = req["awatop"], False
                        sent = req["payload"]
                    else:
                        sent = invert(operand) if inverted else operand
                    assert (awatop, payload, total, awburst) == (want, sent, n, 1), (
                        f"{t}: wrong AXI form of {kind} request {idx}: {event}, want 0x{want:02x}")
                    assert (awlen, awsize) == expected_axi_form(target["data_width"], n), event
                    # The AXI model and the TileLink model must store the same value.
                    assert compute_table_a6_6(awatop, old, payload) == new, (opcode, param, event)
                else:
                    _tag, got_opcode, got_param, _addr, got_n, refused, got_operand = event
                    assert (got_opcode, got_param, got_n, got_operand) == (opcode, param, n, operand), (
                        f"{t}: wrong TileLink message for {kind} request {idx}: {event}, "
                        f"want {(opcode, param, n, operand.hex())}")
                    if refused:
                        new = old
                memory.write(address, new)
                if returns:
                    answers[(name, idx)] = old
                tl_atomics += kind == "tl"
            assert not queue, f"{t}: atomic requests never reached the target: {[q[2] for q in queue]}"
        final = trace["final"][t]
        assert final == bytes(memory.data), f"{t}: final memory differs from the model"
    return answers, memories


def request_address(q):
    return q[3]["address"] if q[0] == "tl" else q[3]["addr"]


def request_operation(kind, req):
    """(TileLink opcode, param, operand, returns data) of a request of either protocol."""
    if kind == "tl":
        return a_opcode(req), req["param"], req["data"], True
    awatop = req["awatop"]
    if awatop == 0x30:
        return LOGICAL, 3, req["payload"], True
    opcode, param, inverted = AWATOP_TO_TL[awatop & 7]
    return opcode, param, invert(req["payload"]) if inverted else req["payload"], awatop >= 0x20


def check_engine(target, memory, events, queue, trace, widths, answers):
    """The adapter executes the operation: find the point where each one read and wrote."""
    writes = [e for e in events if e[0] == "write"]
    assert len(writes) == len(events), f"{target['name']}: an engine target saw an atomic request"
    at = 0
    lanes = target["data_width"] // 8
    for kind, name, idx, req in queue:
        opcode, param, operand, returns = request_operation(kind, req)
        address = request_address((kind, name, idx, req))
        n = len(operand)
        got = None
        if kind == "tl":
            got, _flags = d_bytes(req, trace["d"][(name, idx)], widths[name])
        elif returns:
            got = extract_r_bytes(req, trace["r"][(name, idx)], widths[name])
        beats = max(1, n // lanes)
        while True:
            old = memory.read(address, n)
            new = tl_atomic(opcode, param, old, operand)
            if (got is None or got == old) and at + beats <= len(writes):
                trial = Memory(0, memory.base, 0)
                trial.data = bytearray(memory.data)
                inside = True
                for k in range(beats):
                    _tag, where, data, mask = writes[at + k]
                    inside = inside and (address & ~(lanes - 1)) <= where < address + n
                    if inside:
                        trial.write(where, data, mask)
                if inside and trial.read(address, n) == new and trial.data[:address - memory.base] == \
                        memory.data[:address - memory.base] and trial.data[address - memory.base + n:] == \
                        memory.data[address - memory.base + n:]:
                    memory.data = trial.data
                    at += beats
                    break
            assert at < len(writes), (
                f"{target['name']}: no serial point for {kind} request {idx} at 0x{address:x}")
            _tag, where, data, mask = writes[at]
            memory.write(where, data, mask)
            at += 1
        if returns:
            answers[(name, idx)] = old
    for _tag, where, data, mask in writes[at:]:
        memory.write(where, data, mask)


def check_tl_answers(cfg, scripts, trace, answers, memories):
    """Every D message of every TileLink initiator: beats, flags and data."""
    for initiator in cfg["initiators"]:
        if not is_tl(initiator):
            continue
        name, width = initiator["name"], initiator["data_width"]
        lanes = width // 8
        script = scripts.get(name, [])
        for idx, msg in enumerate(script):
            if msg["kind"] not in ("arith", "logic", "get", "put"):
                continue
            beats = trace["d"].get((name, idx))
            assert beats, f"{name}: message {idx} ({msg['note']}) has no D response"
            n = 1 << msg["size"]
            want_beats = 1 if msg["kind"] == "put" else max(1, n // lanes)
            assert len(beats) == want_beats, (name, idx, len(beats), want_beats)
            data, flags = d_bytes(msg, beats, width)
            expect = msg["expect"]
            if expect == "any":
                continue
            if msg["kind"] == "put":
                assert flags == [(int(expect != "ok"), 0)], (name, idx, flags)
                continue
            if expect in ("denied", "denied_target"):
                assert all(f == (1, 1) for f in flags), (name, idx, msg["note"], flags)
                assert all(b[4] == 0 for b in beats), (name, idx, "denied data must be zero")
            elif expect == "corrupt_target":
                # The corrupt bytes of the target's beat fail every initiator beat that holds them.
                first, last = msg["corrupt_bytes"]
                step = min(n, lanes)
                bad = [int(j * step < last and first < (j + 1) * step) for j in range(want_beats)]
                assert flags == [(0, b) for b in bad], (name, idx, msg["note"], flags, bad)
                want = answers[(name, idx)]
                for j in range(want_beats):
                    if bad[j]:
                        assert beats[j][4] == 0, (name, idx, "corrupt beat data must be zero")
                    else:
                        assert data[j * step:(j + 1) * step] == want[j * step:(j + 1) * step]
            else:
                assert all(f == (0, 0) for f in flags), (name, idx, msg["note"], flags)
                if msg["kind"] == "get":
                    want = msg.get("want")
                    if want is not None:
                        assert data == want, (
                            f"{name}: Get {idx} ({msg['note']}) returned {data.hex()}, want {want.hex()}")
                else:
                    want = answers[(name, idx)]
                    assert data == want, (
                        f"{name}: atomic {idx} ({msg['note']}) returned {data.hex()}, want {want.hex()}")


def base_config(name, initiators, targets, gated=False):
    cfg = {
        "schema_version": 10, "name": name, "address_width": 32, "clock_gating": gated,
        "reset_ports": [{"name": "reset_n"}],
        "clock_domains": [{"name": "main", "clock_port": "clk_main", "reset_port": "reset_n"}],
        "initiators": initiators, "targets": targets, "connectivity": "all",
        "output": {"backend": "verilog", "language": "verilog_2001"},
    }
    if gated:
        # Clock gates on every zone. The bench holds the test input low.
        cfg["test_ports"] = [{"name": "test"}]
        cfg["clock_domains"][0]["test_port"] = "test"
    return cfg


def tl_initiator(name, width, slots=4, **more):
    return dict({"name": name, "clock_domain": "main", "protocol": "tl_uh", "data_width": width,
                 "max_transfer_bytes": 64, "source_width": 3, "max_outstanding": slots,
                 "atomic": True}, **more)


def axi_initiator(name, width, protocol="axi4", **more):
    return dict({"name": name, "clock_domain": "main", "protocol": protocol, "data_width": width,
                 "id_width": 4, "len_width": 8, "max_outstanding": 4}, **more)


def target(name, protocol, width, base, atomic=None, **more):
    out = {"name": name, "clock_domain": "main", "protocol": protocol, "data_width": width,
           "mappings": [{"base": f"0x{base:08x}", "size": "0x1000"}]}
    if protocol != "tl_uh":
        out.update({"attributes": "amba", "max_outstanding": 4})
    if atomic:
        out["atomic"] = atomic
    out.update(more)
    return out


MATRIX_TARGETS = [
    ("nat64", "axi5", 64, 0x00000, "target"), ("nat32", "axi5", 32, 0x10000, "target"),
    ("eng64", "axi4", 64, 0x20000, "network"), ("eng32", "axi4", 32, 0x30000, "network"),
    ("tlt64", "tl_uh", 64, 0x40000, "target"), ("tlt32", "tl_uh", 32, 0x50000, "target"),
]


def matrix_script(rng, width):
    """Every operation and size at every target, then the local answers."""
    script = []
    source = 0
    for t_index, (_name, _protocol, _width, base, _mode) in enumerate(MATRIX_TARGETS):
        offset = 0x40
        for opcode, param in ALL_OPS:
            for size in range(4):
                n = 1 << size
                # Operands that separate signed from unsigned and that carry across bytes.
                top = rng.choice((0x7F, 0x80, 0xFF, 0x01))
                operand = bytes([rng.getrandbits(8) for _ in range(n - 1)] + [top])
                address = base + offset + (rng.randrange(8 // n) * n)
                offset += 8
                script.append(message("arith" if opcode == ARITHMETIC else "logic", address, size,
                                      source, operand, param, delay=rng.randrange(3),
                                      gap=rng.randrange(2),
                                      note=f"{PARAMS[opcode][param]} {n} bytes target {t_index}"))
                source = (source + 1) % 8
            script.append({"kind": "idle"})
        # The same location three times: each operation reads what the one before it stored.
        for opcode, param in ((ARITHMETIC, 4), (LOGICAL, 2), (ARITHMETIC, 0)):
            script.append(message("arith" if opcode == ARITHMETIC else "logic", base + 0x800, 3,
                                  source, bytes(rng.getrandbits(8) for _ in range(8)), param,
                                  note="chain"))
            source = (source + 1) % 8
        script.append({"kind": "idle"})
    return script


def local_script(rng, width, none_base, miss_base, target_base, follow):
    """Requests that the initiator answers itself: each one is denied without target access."""
    lanes = width // 8
    full = (1 << lanes) - 1
    data8 = bytes(range(1, 9))
    cases = [
        message("arith", target_base + 0x10, 4, 0, bytes(16), 4, note="16 bytes", expect="denied"),
        message("logic", target_base + 0x21, 1, 1, data8[:2], 0, note="unaligned", expect="denied"),
        message("arith", target_base + 0x30, 2, 2, data8[:4], 4, masks=[full & 0x7],
                note="partial mask", expect="denied"),
        message("arith", target_base + 0x40, 0, 3, data8[:1], 4, masks=[0],
                note="empty mask", expect="denied"),
        message("logic", target_base + 0x50, 2, 4, data8[:4], 3, corrupt=(0,),
                note="corrupt beat", expect="denied"),
        message("arith", target_base + 0x60, 2, 5, data8[:4], 5, note="reserved param 5",
                expect="denied"),
        message("arith", target_base + 0x60, 2, 6, data8[:4], 6, note="reserved param 6",
                expect="denied"),
        message("arith", target_base + 0x60, 2, 7, data8[:4], 7, note="reserved param 7",
                expect="denied"),
        message("logic", target_base + 0x60, 2, 0, data8[:4], 4, note="reserved param 4",
                expect="denied"),
        message("logic", target_base + 0x60, 2, 1, data8[:4], 5, note="reserved param 5",
                expect="denied"),
        message("logic", target_base + 0x60, 2, 2, data8[:4], 6, note="reserved param 6",
                expect="denied"),
        message("logic", target_base + 0x60, 2, 3, data8[:4], 7, note="reserved param 7",
                expect="denied"),
        message("logic", none_base + 0x80, 2, 0, data8[:4], 3, note="target without atomics",
                expect="denied"),
        message("arith", none_base + 0x88, 3, 1, data8, 4, note="target without atomics 8",
                expect="denied"),
        message("arith", miss_base + 0x100, 2, 2, data8[:4], 4, note="decode miss",
                expect="denied"),
        message("logic", miss_base + 0x108, 3, 3, data8, 3, note="decode miss 8", expect="denied"),
    ]
    if width == 32:
        cases += [
            message("arith", target_base + 0x70, 3, 4, data8, 4, masks=[0xF, 0x7],
                    note="second beat partial mask", expect="denied"),
            message("logic", target_base + 0x78, 3, 5, data8, 3, corrupt=(1,),
                    note="second beat corrupt", expect="denied"),
            message("arith", target_base + 0x70, 3, 6, data8, 4, masks=[0x3, 0xF],
                    note="first beat partial mask", expect="denied"),
        ]
    else:
        cases += [
            message("arith", target_base + 0x70, 3, 4, data8, 4, masks=[0x7F],
                    note="partial mask 8", expect="denied"),
            message("logic", target_base + 0x78, 3, 5, data8, 3, corrupt=(0,),
                    note="corrupt 8", expect="denied"),
        ]
    script = []
    for case in cases:
        case["delay"] = rng.randrange(2)
        script.append(case)
        # A Put and a legal message right behind each refused one show that nothing is left over.
        # The Put starts in the cycle after the last A beat of the refused message: the initiator
        # keeps a_valid high from one message to the next.
        written = bytes(rng.getrandbits(8) for _ in range(8))
        script.append(message("put", follow - 0x10, 3, (case["source"] + 2) % 8, written,
                              note=f"Put right after {case['note']}"))
        script.append(message("logic", follow, 3, (case["source"] + 3) % 8,
                              bytes(rng.getrandbits(8) for _ in range(8)), 3, note="after refusal"))
        script.append({"kind": "idle"})
        get = message("get", follow - 0x10, 3, (case["source"] + 4) % 8, note="Get of the Put after refusal")
        get["want"] = written
        script.append(get)
        script.append({"kind": "idle"})
    return script


def run_matrix(cli, work, width):
    rng = random.Random(3100 + width)
    targets = [target(*t) for t in MATRIX_TARGETS]
    targets[5]["max_outstanding"] = 4
    targets.append(target("non", "axi4", 32, 0x60000))
    cfg = base_config(f"tl_atomic_matrix{width}", [tl_initiator("tl", width)], targets)
    script = matrix_script(rng, width)
    # The refused requests name locations of a native target that nothing else in this run uses.
    locals_ = local_script(rng, width, 0x60000, 0x90000, 0x10000 + 0x900, 0x10000 + 0xFF8)
    script += locals_
    scripts = {"tl": script}
    trace = run_network(cli, work, cfg, scripts, untouched=("non",))
    answers, memories = check_network(cfg, scripts, trace)
    check_tl_answers(cfg, scripts, trace, answers, memories)
    # A refused request reaches no target: the native target saw only the legal ones.
    legal = sum(1 for m in script
                if (m["kind"] == "put" or (m["kind"] in ("arith", "logic") and m["expect"] == "ok"))
                and 0x10000 <= m["address"] < 0x20000)
    assert trace["count"]["nat32"][1] == legal, (trace["count"]["nat32"], legal)
    if width == 32:
        run_small_transfers(cli, Path(work) / "small")
    print(f"TL_ATOMIC_MATRIX{width}_PASS {sum(1 for m in script if m['kind'] in ('arith', 'logic'))} messages")


def run_small_transfers(cli, work):
    """Initiators of both widths with max_transfer_bytes 4: an atomic message of 1, 2 or 4 bytes
    reaches its target, one of 8 bytes is denied without target access. An initiator with an
    explicit atomic: false denies every atomic message, and an atomic decode miss stays local
    when the initiator has a default_target."""
    rng = random.Random(3150)
    targets = [target("nat32", "axi5", 32, 0x10000, "target"),
               target("tlt64", "tl_uh", 64, 0x40000, "target", max_outstanding=2),
               target("spare", "axi4", 32, 0x60000)]
    initiators = [tl_initiator("s32", 32, max_transfer_bytes=4, default_target="spare"),
                  tl_initiator("s64", 64, max_transfer_bytes=4, size_width=2),
                  tl_initiator("off", 32, atomic=False)]
    cfg = base_config("tl_atomic_small", initiators, targets)
    scripts = {}
    for k, name in enumerate(("s32", "s64")):
        script = []
        source = 0

        def take():
            nonlocal source
            source = (source + 1) % 8
            return source

        for base in (0x10000, 0x40000):
            area = base + 0x400 * (k + 1)
            for size in range(3):
                n = 1 << size
                opcode = rng.choice((ARITHMETIC, LOGICAL))
                script.append(message("arith" if opcode == ARITHMETIC else "logic", area + 8 * size, size,
                                      take(), bytes(rng.getrandbits(8) for _ in range(n)),
                                      rng.randrange(len(PARAMS[opcode])), note=f"{n} bytes under the limit"))
            for kind, param in (("arith", 4), ("logic", 3)):
                script.append(message(kind, area + 0x40, 3, take(), bytes(rng.getrandbits(8) for _ in range(8)),
                                      param, note="8 bytes over max_transfer_bytes", expect="denied"))
                written = bytes(rng.getrandbits(8) for _ in range(4))
                script.append(message("put", area + 0x80, 2, take(), written, note="Put right after the refusal"))
                script.append(message("logic", area + 0x88, 2, take(), bytes(rng.getrandbits(8) for _ in range(4)),
                                      3, note="atomic right after the refusal"))
                script.append({"kind": "idle"})
                get = message("get", area + 0x80, 2, take(), note="Get of the Put")
                get["want"] = written
                script.append(get)
                script.append({"kind": "idle"})
        scripts[name] = script
    # A miss of s32 goes to spare, but an atomic miss never does.
    scripts["s32"] += [message("arith", 0x90000, 2, 1, bytes((1, 2, 3, 4)), 4,
                               note="decode miss with default_target", expect="denied"),
                       message("logic", 0x90008, 3, 2, bytes(range(8)), 3,
                               note="8-byte decode miss with default_target", expect="denied"),
                       {"kind": "idle"}]
    script = []
    for size in range(4):
        n = 1 << size
        script.append(message(rng.choice(("arith", "logic")), 0x10000 + 0xC00 + 8 * size, size, size,
                              bytes(rng.getrandbits(8) for _ in range(n)), rng.randrange(4),
                              note="initiator with atomic: false", expect="denied"))
    written = bytes(rng.getrandbits(8) for _ in range(8))
    script += [message("put", 0x10000 + 0xC40, 3, 4, written, note="Put of the initiator without atomics"),
               {"kind": "idle"}]
    get = message("get", 0x10000 + 0xC40, 3, 5, note="Get of the initiator without atomics")
    get["want"] = written
    script.append(get)
    scripts["off"] = script
    trace = run_network(cli, work, cfg, scripts, untouched=("spare",))
    answers, memories = check_network(cfg, scripts, trace)
    check_tl_answers(cfg, scripts, trace, answers, memories)
    # Each target saw the Puts and the legal atomic messages and nothing else.
    for tname, low in (("nat32", 0x10000), ("tlt64", 0x40000)):
        legal = sum(1 for script in scripts.values() for m in script
                    if (m["kind"] == "put" or (m["kind"] in ("arith", "logic") and m["expect"] == "ok"))
                    and low <= m["address"] < low + 0x1000)
        assert trace["count"][tname][1] == legal, (tname, trace["count"][tname], legal)


def axi_ops(src, name, base, width, rng, start):
    """Store, Load and Swap from an AXI5 initiator, with every operation and size."""
    txs = []
    offset = start
    tid = 0
    for sub in range(8):
        for load in (0, 1):
            for size in range(4):
                n = 1 << size
                payload = bytes([rng.getrandbits(8) for _ in range(n - 1)] + [rng.choice((0x7F, 0x80, 0xFF))])
                address = base + offset + rng.randrange(8 // n) * n
                offset += 8
                # Bitwise operations take either byte order.
                big = rng.getrandbits(1) if sub in (1, 2, 3) else 0
                txs.append(make_legal_atomic(src, name, address, (0x20 if load else 0x10) | (big << 3) | sub,
                                             n, payload, tid & 0xF, width))
                tid += 1
    for size in range(4):
        n = 1 << size
        address = base + offset + rng.randrange(8 // n) * n
        offset += 8
        txs.append(make_legal_atomic(src, name, address, 0x30, n,
                                     bytes(rng.getrandbits(8) for _ in range(n)), tid & 0xF, width))
        tid += 1
    return txs, offset


def refused_ops(src, name, base, width, start):
    """AtomicCompare and big-endian arithmetic: a TL-UH target has no such operation."""
    txs = []
    offset = start
    tid = 0
    for half in (1, 2, 4, 8, 16):
        for upper in (0, 1):
            total = 2 * half
            address = base + offset + (half if upper else 0)
            offset += 32
            tx = make_legal_atomic(src, name, address, 0x31, half, bytes(range(total)), tid & 0xF, width)
            tx.update({"expect_b": 2, "expect_r": 2, "local_err": True})
            txs.append(tx)
            tid += 1
    for sub in (0, 4, 5, 6, 7):
        for load in (0, 1):
            address = base + offset
            offset += 8
            tx = make_legal_atomic(src, name, address, (0x20 if load else 0x10) | 0x8 | sub, 4,
                                   bytes((1, 2, 3, 4)), tid & 0xF, width)
            tx.update({"expect_b": 2, "expect_r": 2, "local_err": True})
            txs.append(tx)
            tid += 1
    return txs


def run_reverse(cli, work):
    """AXI5 initiators of three widths to TL-UH targets of both widths."""
    rng = random.Random(3131)
    targets = [target("tlt64", "tl_uh", 64, 0x40000, "target", max_outstanding=1),
               target("tlt32", "tl_uh", 32, 0x50000, "target", max_outstanding=4),
               target("pool64", "tl_uh", 64, 0x60000, "target", max_outstanding=3),
               target("one32", "tl_uh", 32, 0x70000, "target", max_outstanding=1)]
    initiators = [axi_initiator(f"i{w}", w, "axi5", axi5={"atomic": True}) for w in (32, 64, 128)]
    cfg = base_config("tl_atomic_reverse", initiators, targets, gated=True)
    scripts = {}
    for k, w in enumerate((32, 64, 128)):
        txs = []
        for t in targets:
            base = int(t["mappings"][0]["base"], 0) + 0x400 * k
            ops, end = axi_ops(f"i{w}", t["name"], base, w, rng, 0)
            assert end <= 0x280
            txs += ops
            txs += refused_ops(f"i{w}", t["name"], base, w, 0x280)[:6 if k else 20]
        scripts[f"i{w}"] = txs
    trace = run_network(cli, work, cfg, scripts)
    answers, _memories = check_network(cfg, scripts, trace)
    for name, txs in scripts.items():
        width = int(name[1:])
        for idx, tx in enumerate(txs):
            assert trace["b"][(name, idx)] == tx["expect_b"]
            if tx["local_err"]:
                continue
            if tx["expect_r_beats"]:
                got = extract_r_bytes(tx, trace["r"][(name, idx)], width)
                assert got == answers[(name, idx)], (
                    f"{name}: atomic {idx} awatop 0x{tx['awatop']:02x} returned {got.hex()}, "
                    f"want {answers[(name, idx)].hex()}")
    total = sum(len(v) for v in scripts.values())
    print(f"TL_ATOMIC_REVERSE_PASS {total} transactions")


def run_errors(cli, work, width):
    """A denied or corrupt answer of a TL-UH target, and a write error of an AXI5 target."""
    rng = random.Random(3200 + width)
    targets = [target("nat64", "axi5", 64, 0x00000, "target"),
               target("tlt64", "tl_uh", 64, 0x40000, "target", max_outstanding=1),
               target("tlt32", "tl_uh", 32, 0x50000, "target", max_outstanding=4),
               target("eng32", "axi4", 32, 0x30000, "network"),
               target("late", "axi5", 32, 0x70000, "target",
                      timeout={"cycles": 32, "on_expiry": "error"}),
               target("slowr", "axi5", 32, 0x80000, "target")]
    # One message slot on the 64-bit port and two on the 32-bit port: every message waits at A.
    cfg = base_config(f"tl_atomic_errors{width}",
                      [tl_initiator("tl", width, slots=1 if width == 64 else 2),
                       axi_initiator("ax", 64, "axi5", axi5={"atomic": True})],
                      targets)
    # The failed write response of nat64 comes 30 cycles after the returned beats, and slowr
    # returns its beats 30 cycles after its write response: D must wait for both.
    opts = {"nat64": {"err_w_addr": 0x00000 + 0x100, "late_b_addr": 0x00000 + 0x100, "late_b_delay": 30},
            "slowr": {"r_delay": 30},
            "eng32": {"err_r_addr": 0x30000 + 0x140, "err_w_addr": 0x30000 + 0x148},
            "tlt64": {"deny": 0x40000 + 0x100, "corrupt": 0x40000 + 0x108, "corrupt_beat": 0,
                      "deny_plain": 0x40000 + 0x110},
            "tlt32": {"deny": 0x50000 + 0x100, "corrupt": 0x50000 + 0x108, "corrupt_beat": 1}}
    script = []
    source = 0
    for base, tname in ((0x40000, "tlt64"), (0x50000, "tlt32")):
        for size in (2, 3):
            n = 1 << size
            script.append(message("arith", base + 0x100, size, source, bytes(rng.getrandbits(8) for _ in range(n)),
                                  4, note=f"denied by {tname}", expect="denied_target"))
            source = (source + 1) % 8
            msg = message("logic", base + 0x108, size, source, bytes(rng.getrandbits(8) for _ in range(n)),
                          3, note=f"corrupt beat from {tname}", expect="corrupt_target")
            # The target spoils one of its own D beats: its bytes, or nothing when the message
            # has no such beat.
            t_lanes = 8 if tname == "tlt64" else 4
            spoiled = opts[tname]["corrupt_beat"]
            t_beats = max(1, n // t_lanes)
            if spoiled < t_beats:
                msg["corrupt_bytes"] = (spoiled * min(n, t_lanes), (spoiled + 1) * min(n, t_lanes))
            else:
                msg["expect"] = "ok"
            script.append(msg)
            source = (source + 1) % 8
            script.append(message("arith", base + 0x100, size, source, bytes(n), 4,
                                  note="denied again: the location kept its value",
                                  expect="denied_target"))
            source = (source + 1) % 8
            script.append({"kind": "idle"})
    script.append(message("arith", 0x00000 + 0x100, 2, source, bytes((1, 0, 0, 0)), 4,
                          note="write error of the AXI5 target", expect="denied_target"))
    script.append({"kind": "idle"})
    script.append(message("logic", 0x00000 + 0x108, 3, 1, bytes(range(8)), 3, note="after the error"))
    for size in (2, 3):
        script.append(message("logic", 0x80000 + 0x40 + 8 * size, size, 6 + (size & 1),
                              bytes(rng.getrandbits(8) for _ in range(1 << size)), 3,
                              note="returned beats long after the write response"))
        script.append({"kind": "idle"})
    # The adapter of eng32 executes the operation: a failed read writes nothing, and a failed
    # write stores nothing. Both deny the message.
    script.append(message("arith", 0x30000 + 0x140, 2, 2, bytes((1, 0, 0, 0)), 4,
                          note="read error at the adapter", expect="denied"))
    script.append(message("logic", 0x30000 + 0x148, 2, 3, bytes((9, 9, 9, 9)), 3,
                          note="write error at the adapter", expect="denied"))
    script.append(message("arith", 0x30000 + 0x150, 2, 4, bytes((1, 0, 0, 0)), 4, note="adapter after errors"))
    script.append({"kind": "idle"})
    # A target that stops: the watchdog answers the message, and the target sees nothing.
    script.append({"kind": "set", "flag": "hang_late", "value": 1})
    script.append(message("logic", 0x70000 + 0x40, 3, 5, bytes(range(8)), 3,
                          note="target timeout", expect="denied"))
    script.append({"kind": "idle"})
    scripts = {"tl": script}
    # The same refusals through an AXI5 initiator: SLVERR on B and R for denied, R alone for corrupt.
    tx_denied = make_legal_atomic("ax", "tlt64", 0x40000 + 0x100, 0x20, 4, bytes((1, 2, 3, 4)), 1, 64)
    tx_denied.update({"expect_b": 2, "expect_r": 2})
    tx_corrupt = make_legal_atomic("ax", "tlt64", 0x40000 + 0x108, 0x30, 4, bytes((5, 6, 7, 8)), 2, 64)
    tx_corrupt.update({"expect_b": 0, "expect_r": 2})
    tx_store = make_legal_atomic("ax", "tlt64", 0x40000 + 0x100, 0x10, 4, bytes((1, 2, 3, 4)), 3, 64)
    tx_store.update({"expect_b": 2})
    # Denied alone must fail the returned beats, also from a target that leaves corrupt clear.
    tx_plain = make_legal_atomic("ax", "tlt64", 0x40000 + 0x110, 0x20, 4, bytes((1, 2, 3, 4)), 4, 64)
    tx_plain.update({"expect_b": 2, "expect_r": 2})
    scripts["ax"] = [{"kind": "wait_done", "expr": "done[0]"}, tx_denied, tx_corrupt, tx_store, tx_plain]
    trace = run_network(cli, work, cfg, scripts, opts, untouched=("late",))
    for (name, idx), value in sorted(trace["b"].items()):
        assert value == scripts[name][idx]["expect_b"], (name, idx, value)
    # An AXI5 target reports its write error after it executes, so the replay still applies the
    # operation and the final memory still matches.
    answers, memories = check_network(cfg, scripts, trace)
    check_tl_answers(cfg, scripts, trace, answers, memories)
    run_no_atomic_target(cli, Path(work) / "local", width)
    run_pool_watchdog(cli, Path(work) / "watchdog", width)
    print(f"TL_ATOMIC_ERRORS{width}_PASS")


# The Gets of rd, in bytes. Their D beats from a 32-bit TL-UH target fill its two receive registers
# and the response path while the 64-bit initiator rd takes none.
POOL_READS = (8, 8, 8, 8, 8)


def run_pool_watchdog(cli, work, width):
    """A TL-UH target with packet contexts and a watchdog that reports. While the responses of other
    messages fill its receive registers, the D beat of an atomic message has nowhere to go: a target
    that delays it does not time out. A target that stops does."""
    targets = [target("pool", "tl_uh", 32, 0x50000, "target", max_outstanding=8,
                      timeout={"cycles": 16, "on_expiry": "report"})]
    initiators = [tl_initiator("tl", width), tl_initiator("rd", 64, slots=8, atomic=False)]
    cfg = base_config(f"tl_atomic_watchdog{width}", initiators, targets)
    # rd stops taking D, and the D beats of its Gets fill the receive registers. After the last of
    # them the target shows no D beat for 80 cycles. The atomic message reaches it in that time and
    # waits for D with no free receive register: no timeout. rd takes D again later.
    reader = [{"kind": "set", "flag": "rd_hold", "value": 1}]
    for k, n in enumerate(POOL_READS):
        get = message("get", 0x50000 + 0x400 + 8 * k, n.bit_length() - 1, k, note="Get that rd does not take yet")
        get["want"] = bytes(init_byte(0, 0x400 + 8 * k + j) for j in range(n))
        reader.append(get)
    reader += [{"kind": "delay", "cycles": 200}, {"kind": "set", "flag": "rd_hold", "value": 0},
               {"kind": "idle"}]
    script = [{"kind": "delay", "cycles": 30},
              message("logic", 0x50000 + 0x100, 2, 0, bytes((1, 2, 3, 4)), 3,
                      note="atomic behind full receive registers"),
              {"kind": "idle"},
              message("arith", 0x50000 + 0x108, 3, 1, bytes(range(8)), 4, note="atomic with free registers"),
              {"kind": "idle"},
              {"kind": "set", "flag": "hang_pool", "value": 1},
              message("arith", 0x50000 + 0x110, 2, 2, bytes((5, 0, 0, 0)), 4, note="atomic at a stopped target"),
              {"kind": "idle"}]
    scripts = {"tl": script, "rd": reader}
    beats = sum(max(1, n // 4) for n in POOL_READS)
    opts = {"pool": {"d_pause": (beats, 80, 0x50100), "watch_timeout": True}}
    trace = run_network(cli, work, cfg, scripts, opts, stall=False)
    answers, memories = check_network(cfg, scripts, trace)
    check_tl_answers(cfg, scripts, trace, answers, memories)
    assert trace["timeouts"] == ["pool"], trace["timeouts"]


def run_no_atomic_target(cli, work, width):
    """No target takes atomic transactions: the network has no atomic fields, every atomic message
    is denied without target access, and Gets and Puts around them keep their data."""
    rng = random.Random(3400 + width)
    targets = [target("mem", "axi4", 64, 0x00000), target("csr", "tl_uh", 32, 0x50000, max_outstanding=2)]
    cfg = base_config(f"tl_atomic_local{width}", [tl_initiator("tl", width)], targets)
    script = []
    source = 0
    for index, base in enumerate((0x00000, 0x50000)):
        for size in range(4):
            n = 1 << size
            written = bytes(rng.getrandbits(8) for _ in range(4))
            script.append(message("put", base + 0x100, 2, source % 8, written, note="Put before the atomic"))
            script.append({"kind": "idle"})
            script.append(message(rng.choice(("arith", "logic")), base + 0x100 + (8 if n == 8 else 0), size,
                                  (source + 1) % 8, bytes(rng.getrandbits(8) for _ in range(n)),
                                  rng.randrange(4), note="no target with atomics", expect="denied"))
            get = message("get", base + 0x100, 2, (source + 2) % 8, note="Get after the atomic")
            get["want"] = written
            script.append(get)
            source += 3
            script.append({"kind": "idle"})
    scripts = {"tl": script}
    trace = run_network(cli, work, cfg, scripts)
    answers, memories = check_network(cfg, scripts, trace)
    check_tl_answers(cfg, scripts, trace, answers, memories)
    # The targets saw the Puts and the Gets and nothing else.
    for name in ("mem", "csr"):
        assert trace["count"][name][1] == 4, (name, trace["count"][name])


def run_contention(cli, work, width):
    """Atomic messages with Gets, Puts and other initiators' writes at the same time."""
    rng = random.Random(3300 + width)
    targets = [target("nat64", "axi5", 64, 0x00000, "target"),
               target("eng32", "axi4", 32, 0x30000, "network"),
               target("tlt32", "tl_uh", 32, 0x50000, "target", max_outstanding=4),
               target("tlt64", "tl_uh", 64, 0x40000, "target", max_outstanding=1)]
    cfg = base_config(f"tl_atomic_contention{width}",
                      [tl_initiator("tl", width, slots=8, max_transfer_bytes=256, size_width=4),
                       axi_initiator("w0", 32), axi_initiator("w1", 64)],
                      targets, gated=width == 32)
    lanes = width // 8
    script = []
    source = [0]

    def take():
        source[0] = (source[0] + 1) % 8
        return source[0]

    def known(t_index, base, offset, n):
        return bytes(init_byte(t_index, offset + k) for k in range(n))

    order = {"nat64": 0, "eng32": 1, "tlt32": 2, "tlt64": 3}
    for tname, base in (("nat64", 0x00000), ("eng32", 0x30000), ("tlt32", 0x50000), ("tlt64", 0x40000)):
        t_index = order[tname]
        hot = base + 0x200
        for round_ in range(6):
            size = rng.choice((2, 3, 3))
            n = 1 << size
            # Single-beat Gets and one long Get of locations that nothing writes: their data is
            # known, so a returned beat that reaches the wrong message shows at once.
            for k in range(2):
                offset = 0x400 + 8 * rng.randrange(32)
                get = message("get", base + offset, lanes.bit_length() - 1, take(), delay=rng.randrange(2),
                              note=f"single Get beside an atomic at {tname}")
                get["want"] = known(t_index, base, offset, lanes)
                script.append(get)
            script.append(message(rng.choice(("arith", "logic")), hot, size, take(),
                                  bytes(rng.getrandbits(8) for _ in range(n)), rng.randrange(4),
                                  delay=rng.randrange(2), gap=rng.randrange(2),
                                  note=f"atomic at the shared location of {tname}"))
            if round_ % 2 == 0:
                offset = 0x600 + 16 * rng.randrange(8)
                long = message("get", base + offset, 4, take(), note=f"16-byte Get beside an atomic at {tname}")
                long["want"] = known(t_index, base, offset, 16)
                script.append(long)
            # A Put to the shared location and a Put elsewhere, behind and ahead of atomics.
            script.append(message("put", hot, 2, take(), bytes(rng.getrandbits(8) for _ in range(4)),
                                  note="Put to the shared location"))
            script.append(message("arith", hot, size, take(), bytes(rng.getrandbits(8) for _ in range(n)), 4,
                                  note="ADD right behind a Put"))
            get = message("get", hot, 2, take(), note="Get of the shared location", expect="ok")
            script.append(get)
            if round_ % 3 == 2:
                script.append({"kind": "idle"})
        script.append({"kind": "idle"})
    # A 256-byte Get returns in several packets. The returned beat of an atomic message that
    # starts right behind it arrives between those packets, while the Get owns D.
    bases = {"nat64": 0x00000, "eng32": 0x30000, "tlt32": 0x50000, "tlt64": 0x40000}
    for long_target, atomic_target in (("eng32", "nat64"), ("nat64", "tlt64"), ("tlt32", "eng32"),
                                       ("tlt64", "tlt32"), ("tlt32", "tlt32"), ("nat64", "nat64"),
                                       ("eng32", "tlt32"), ("tlt32", "nat64")):
        for size in (2, 3):
            offset = 0x800 + 0x100 * rng.randrange(4)
            long = message("get", bases[long_target] + offset, 8, take(),
                           note=f"256-byte Get at {long_target} around an atomic at {atomic_target}")
            long["want"] = known(order[long_target], bases[long_target], offset, 256)
            script.append(long)
            script.append(message(rng.choice(("arith", "logic")), bases[atomic_target] + 0x208, size, take(),
                                  bytes(rng.getrandbits(8) for _ in range(1 << size)), rng.randrange(4),
                                  delay=rng.randrange(3), note=f"atomic inside a long Get of {long_target}"))
            script.append({"kind": "idle"})
    # A slow atomic message does not hold a Get of another source: the Get answers first.
    passing = []
    for size in (2, 3):
        slow = message("logic", bases["tlt64"] + 0x210, size, take(),
                       bytes(rng.getrandbits(8) for _ in range(1 << size)), 3, note="slow atomic at tlt64")
        script.append(slow)
        get = message("get", bases["nat64"] + 0x900, 4, take(), delay=2, note="16-byte Get that passes a slow atomic")
        get["want"] = known(order["nat64"], bases["nat64"], 0x900, 16)
        script.append(get)
        passing.append((len(script) - 1, len(script) - 2))
        script.append({"kind": "idle"})
    scripts = {"tl": script}
    # Two AXI initiators write the shared locations while the TL-UH initiator runs.
    for k, (name, w) in enumerate((("w0", 32), ("w1", 64))):
        txs = []
        for round_ in range(40):
            tname, base = rng.choice((("nat64", 0x00000), ("eng32", 0x30000), ("tlt32", 0x50000),
                                      ("tlt64", 0x40000)))
            data = bytes(rng.getrandbits(8) for _ in range(4))
            txs.append({"kind": "delay", "cycles": rng.randrange(1, 12)})
            txs.append({"kind": "write", "src": name, "target": tname, "addr": base + 0x200 + 4 * rng.randrange(2),
                        "awatop": 0, "len": 0, "size": 2, "burst": 1, "lock": 0, "snoop": 0,
                        "id": (round_ + k) & 0xF, "payload": data, "total_bytes": 4, "op_bytes": 4,
                        "expect_b": 0, "expect_r": 0, "expect_r_beats": 0, "local_err": False})
        scripts[name] = txs
    # The target of tlt64 answers 60 cycles after each message.
    trace = run_network(cli, work, cfg, scripts, {"tlt64": {"d_delay": 60}})
    answers, memories = check_network(cfg, scripts, trace)
    check_tl_answers(cfg, scripts, trace, answers, memories)
    for get, slow in passing:
        assert trace["order"].index(("tl", get)) < trace["order"].index(("tl", slow)), (
            f"the Get {get} waited for the atomic message {slow}")
    atomics = sum(1 for m in script if m["kind"] in ("arith", "logic"))
    print(f"TL_ATOMIC_CONTENTION{width}_PASS {atomics} atomic messages")


def run_self_test():
    """The two models agree on every operation that crosses the protocols."""
    rng = random.Random(31)
    for n in (1, 2, 4, 8):
        corners = [bytes(n), bytes([0xFF] * n), bytes([0] * (n - 1) + [0x80]), bytes([0xFF] * (n - 1) + [0x7F])]
        values = corners + [bytes(rng.getrandbits(8) for _ in range(n)) for _ in range(40)]
        for old in values:
            for operand in values:
                for (opcode, param), (awatop, inverted) in TL_TO_AWATOP.items():
                    sent = invert(operand) if inverted else operand
                    want = tl_atomic(opcode, param, old, operand)
                    assert compute_table_a6_6(awatop, old, sent) == want, (opcode, param, n)
                    # Without the inversion, AND must differ from CLR for some operand.
                for sub, (opcode, param, inverted) in AWATOP_TO_TL.items():
                    sent = invert(operand) if inverted else operand
                    for cls in (0x10, 0x20):
                        assert tl_atomic(opcode, param, old, sent) == compute_table_a6_6(cls | sub, old, operand)
                assert tl_atomic(LOGICAL, 3, old, operand) == compute_table_a6_6(0x30, old, operand)
    # The two tables are inverse to each other.
    for (opcode, param), (awatop, inverted) in TL_TO_AWATOP.items():
        if awatop != 0x30:
            assert AWATOP_TO_TL[awatop & 7] == (opcode, param, inverted)
    assert len(set(v[0] for v in TL_TO_AWATOP.values())) == 9
    # Operations that a wrong table entry would swap give different results here.
    assert compute_table_a6_6(0x21, b"\xF0", b"\x3C") != tl_atomic(LOGICAL, 2, b"\xF0", b"\x3C")
    assert tl_atomic(ARITHMETIC, 0, b"\x80", b"\x01") == b"\x80"  # MIN is signed
    assert tl_atomic(ARITHMETIC, 2, b"\x80", b"\x01") == b"\x01"  # MINU is not
    assert tl_atomic(ARITHMETIC, 1, b"\x80", b"\x01") == b"\x01"
    assert tl_atomic(ARITHMETIC, 3, b"\x80", b"\x01") == b"\x80"
    assert tl_atomic(ARITHMETIC, 4, b"\xFF\x00", b"\x01\x00") == b"\x00\x01"
    memory = AtomicMemoryModel({0: 0x0F})
    old, _ = memory.apply_atomic(0, 0x21, 1, invert(b"\x3C"))
    assert old == b"\x0F" and memory.read_bytes(0, 1) == tl_atomic(LOGICAL, 2, b"\x0F", b"\x3C")
    print("TL_ATOMIC_SELF_TEST_PASS")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli")
    parser.add_argument("--work")
    parser.add_argument("--mode", required=True,
                        choices=("self_test", "matrix32", "matrix64", "reverse", "errors32", "errors64",
                                 "contention32", "contention64"))
    args = parser.parse_args()
    if args.mode == "self_test":
        run_self_test()
        return
    assert args.cli and args.work, "--cli and --work are required"
    if args.mode.startswith("matrix"):
        run_matrix(args.cli, args.work, int(args.mode[-2:]))
    elif args.mode == "reverse":
        run_reverse(args.cli, args.work)
    elif args.mode.startswith("errors"):
        run_errors(args.cli, args.work, int(args.mode[-2:]))
    else:
        run_contention(args.cli, args.work, int(args.mode[-2:]))


if __name__ == "__main__":
    main()
