#!/usr/bin/env python3
"""Round-trip burst-profile 64B/128B request and response width adapters."""

import argparse
import json
import math
from pathlib import Path
import subprocess
import sys

sys.dont_write_bytecode = True
from cross_hardware_sim import simulate


def first_beat_last(addr, size, bits):
    mask = (1 << bits) - 1
    beat_mask = (1 << size) - 1
    return (addr | beat_mask) & mask


def _req_cases(wide, narrow):
    """Wide request-run fragments exercising single-half, split-beat, multi-beat, wrap and error."""
    wbits = int(math.log2(wide))
    nbits = int(math.log2(narrow))
    half = narrow
    # (addr, reach, size, burst, write, prot, length, cache, aid, first, last, err, wrap_end)
    return [
        # Full-word single beat wider than half (e.g. 128B beat on 128x64, 64B beat on 64x32).
        (0x00001000, wide - 1, wbits, 1, 1, 0b010, 0, 0x3, 1, 1, 1, 0, 0),
        # Multi-beat INCR starting in low half and ending mid high half (second frag has nonzero extent).
        (0x00002000 + half - 16, wide - 1, 4, 1, 1, 0b001, 5, 0x2, 2, 1, 0, 0, 0),
        # Partial cross-half INCR ending below top of high half (second frag ends=0, nonzero extent).
        (0x00003000 + half - 8, half + 15, 3, 1, 0, 0b101, 3, 0x1, 3, 0, 1, 0, 0),
        # Full-word split beat with error set (checks error fan-out and merge).
        (0x00004000, wide - 1, wbits, 1, 1, 0b100, 0, 0x0, 0, 1, 1, 1, 0),
        # Low-half only run (single narrow transfer).
        (0x00005000 + 8, 15, 3, 1, 1, 0b011, 0, 0x0, 1, 1, 1, 0, 0),
        # High-half only run (single narrow transfer).
        (0x00006000 + half + 4, half + 11, 2, 1, 0, 0b110, 1, 0x4, 2, 1, 1, 0, 0),
        # Low-half WRAP ending at half boundary with wrap_end=1 (must not wait for high half).
        (0x00007000 + half - 8, half - 1, 3, 2, 1, 0b000, 1, 0x0, 3, 1, 0, 0, 1),
        # Full-word WRAP ending at wide boundary with wrap_end=1 (second frag carries wrap_end=1).
        (0x00008000, wide - 1, nbits, 2, 1, 0b111, 1, 0x0, 0, 0, 1, 0, 1),
    ]


def _req_expected_narrow(wide, narrow, case):
    addr, reach, size, burst, wr, prot, length, cache, aid, first, last, err, wrap_end = case
    nbits = int(math.log2(narrow))
    half = narrow
    low_used = (addr & half) == 0
    high_used = (not low_used) or ((reach & half) != 0)
    out = []
    if low_used and high_used:
        n1_reach = half - 1
        n1_ext = n1_reach ^ first_beat_last(addr, size, nbits)
        out.append((0, addr, n1_ext, 1, 0, first, 0, err))
        n2_addr = (addr & ~(half - 1)) | half
        n2_reach = reach & (half - 1)
        n2_ext = n2_reach ^ first_beat_last(n2_addr, size, nbits)
        n2_ends = 1 if n2_reach == half - 1 else 0
        out.append((1, n2_addr, n2_ext, n2_ends, wrap_end, 0, last, err))
    else:
        grp = 0 if low_used else 1
        n_reach = reach & (half - 1)
        n_ext = n_reach ^ first_beat_last(addr, size, nbits)
        n_ends = 1 if n_reach == half - 1 else 0
        out.append((grp, addr, n_ext, n_ends, wrap_end, first, last, err))
    return out


def _write_req_bench(work, wide, narrow):
    lw = wide // 4
    ln = narrow // 4
    wb = int(math.log2(wide))
    nb = int(math.log2(narrow))
    cases = _req_cases(wide, narrow)
    ser_mod = f'nocloom_request_serializer_{wide}x{narrow}'
    des_mod = f'nocloom_request_deserializer_{wide}x{narrow}'

    lines = [
        '`timescale 1ns/1ps',
        'module tb;',
        'reg clk = 0; reg reset_n = 0;',
        'always #5 clk = ~clk;',
        'task fail; input [255:0] tag; begin',
        '  $display("ASSERT_FAIL:%0s", tag);',
        '  $fatal(1);',
        'end endtask',
        'reg w_valid = 0, w_first = 0, w_last = 0, w_error = 0, w_write = 0;',
        'reg w_ends = 0, w_wrap_end = 0;',
        'reg [31:0] w_address = 0; reg [2:0] w_protection = 0; reg [7:0] w_length = 0;',
        'reg [2:0] w_size = 0; reg [1:0] w_burst = 0; reg [3:0] w_cache = 0; reg [3:0] w_id = 0;',
        f'reg [{wb - 1}:0] w_extent = 0;',
        'wire w_ready;',
    ]
    for i in range(lw):
        lines.append(f'reg [31:0] w_data{i} = 0; reg [3:0] w_be{i} = 0;')
    lines += [
        'wire n_valid, n_ready, n_first, n_last, n_error, n_write, n_ends, n_wrap_end;',
        'reg inject_n2_err = 0;',
        'wire d_n_error = n_error | (inject_n2_err & !n_first);',
        'wire [31:0] n_address; wire [2:0] n_protection; wire [7:0] n_length;',
        'wire [2:0] n_size; wire [1:0] n_burst; wire [3:0] n_cache; wire [3:0] n_id;',
        f'wire [{nb - 1}:0] n_extent;',
    ]
    for i in range(ln):
        lines.append(f'wire [31:0] n_data{i}; wire [3:0] n_be{i};')
    lines += [
        'wire o_valid, o_first, o_last, o_error, o_write, o_ends, o_wrap_end;',
        'reg o_ready = 1;',
        'wire [31:0] o_address; wire [2:0] o_protection; wire [7:0] o_length;',
        'wire [2:0] o_size; wire [1:0] o_burst; wire [3:0] o_cache; wire [3:0] o_id;',
        f'wire [{wb - 1}:0] o_extent;',
    ]
    for i in range(lw):
        lines.append(f'wire [31:0] o_data{i}; wire [3:0] o_be{i};')

    ser_ports = [
        '.nl_clk(clk)', '.nl_reset_n(reset_n)',
        '.nl_wide_valid(w_valid)', '.nl_wide_ready(w_ready)',
        '.nl_wide_first(w_first)', '.nl_wide_last(w_last)', '.nl_wide_error(w_error)',
        '.nl_wide_address(w_address)', '.nl_wide_write(w_write)', '.nl_wide_protection(w_protection)',
        '.nl_wide_length(w_length)', '.nl_wide_size(w_size)', '.nl_wide_burst(w_burst)',
        '.nl_wide_cache(w_cache)', '.nl_wide_id(w_id)',
        '.nl_wide_extent(w_extent)', '.nl_wide_ends(w_ends)', '.nl_wide_wrap_end(w_wrap_end)',
        '.nl_narrow_valid(n_valid)', '.nl_narrow_ready(n_ready)',
        '.nl_narrow_first(n_first)', '.nl_narrow_last(n_last)', '.nl_narrow_error(n_error)',
        '.nl_narrow_address(n_address)', '.nl_narrow_write(n_write)', '.nl_narrow_protection(n_protection)',
        '.nl_narrow_length(n_length)', '.nl_narrow_size(n_size)', '.nl_narrow_burst(n_burst)',
        '.nl_narrow_cache(n_cache)', '.nl_narrow_id(n_id)',
        '.nl_narrow_extent(n_extent)', '.nl_narrow_ends(n_ends)', '.nl_narrow_wrap_end(n_wrap_end)',
    ]
    des_ports = [
        '.nl_clk(clk)', '.nl_reset_n(reset_n)',
        '.nl_narrow_valid(n_valid)', '.nl_narrow_ready(n_ready)',
        '.nl_narrow_first(n_first)', '.nl_narrow_last(n_last)', '.nl_narrow_error(d_n_error)',
        '.nl_narrow_address(n_address)', '.nl_narrow_write(n_write)', '.nl_narrow_protection(n_protection)',
        '.nl_narrow_length(n_length)', '.nl_narrow_size(n_size)', '.nl_narrow_burst(n_burst)',
        '.nl_narrow_cache(n_cache)', '.nl_narrow_id(n_id)',
        '.nl_narrow_extent(n_extent)', '.nl_narrow_ends(n_ends)', '.nl_narrow_wrap_end(n_wrap_end)',
        '.nl_wide_valid(o_valid)', '.nl_wide_ready(o_ready)',
        '.nl_wide_first(o_first)', '.nl_wide_last(o_last)', '.nl_wide_error(o_error)',
        '.nl_wide_address(o_address)', '.nl_wide_write(o_write)', '.nl_wide_protection(o_protection)',
        '.nl_wide_length(o_length)', '.nl_wide_size(o_size)', '.nl_wide_burst(o_burst)',
        '.nl_wide_cache(o_cache)', '.nl_wide_id(o_id)',
        '.nl_wide_extent(o_extent)', '.nl_wide_ends(o_ends)', '.nl_wide_wrap_end(o_wrap_end)',
    ]
    for i in range(lw):
        ser_ports += [f'.nl_wide_data{i}(w_data{i})', f'.nl_wide_be{i}(w_be{i})']
        des_ports += [f'.nl_wide_data{i}(o_data{i})', f'.nl_wide_be{i}(o_be{i})']
    for i in range(ln):
        ser_ports += [f'.nl_narrow_data{i}(n_data{i})', f'.nl_narrow_be{i}(n_be{i})']
        des_ports += [f'.nl_narrow_data{i}(n_data{i})', f'.nl_narrow_be{i}(n_be{i})']

    lines.append(f'{ser_mod} ser ({", ".join(ser_ports)});')
    lines.append(f'{des_mod} des ({", ".join(des_ports)});')

    # Narrow and wide capture queues (sized for all fragments).
    max_n = 32
    max_w = 16
    lines += [
        f'reg [31:0] cap_n_addr [0:{max_n - 1}];',
        f'reg [{nb - 1}:0] cap_n_ext [0:{max_n - 1}];',
        f'reg cap_n_ends [0:{max_n - 1}]; reg cap_n_we [0:{max_n - 1}];',
        f'reg cap_n_first [0:{max_n - 1}]; reg cap_n_last [0:{max_n - 1}]; reg cap_n_err [0:{max_n - 1}];',
        f'reg [31:0] cap_n_d0 [0:{max_n - 1}]; reg [31:0] cap_n_dlast [0:{max_n - 1}];',
        f'reg [31:0] cap_w_addr [0:{max_w - 1}];',
        f'reg [{wb - 1}:0] cap_w_ext [0:{max_w - 1}];',
        f'reg cap_w_ends [0:{max_w - 1}]; reg cap_w_we [0:{max_w - 1}];',
        f'reg cap_w_first [0:{max_w - 1}]; reg cap_w_last [0:{max_w - 1}]; reg cap_w_err [0:{max_w - 1}];',
        f'reg [31:0] cap_w_data [0:{max_w * lw - 1}]; reg [3:0] cap_w_be [0:{max_w * lw - 1}];',
        'integer n_got = 0; integer w_got = 0; integer cyc = 0; integer guard = 0;',
        'reg w_accepted = 0;',
        'always @(posedge clk) if (reset_n) begin',
        '  if (w_valid && w_ready) w_accepted <= 1;',
        '  if (n_valid && n_ready) begin',
        '    cap_n_addr[n_got] <= n_address;',
        '    cap_n_ext[n_got] <= n_extent;',
        '    cap_n_ends[n_got] <= n_ends;',
        '    cap_n_we[n_got] <= n_wrap_end;',
        '    cap_n_first[n_got] <= n_first;',
        '    cap_n_last[n_got] <= n_last;',
        '    cap_n_err[n_got] <= n_error;',
        '    cap_n_d0[n_got] <= n_data0;',
        f'    cap_n_dlast[n_got] <= n_data{ln - 1};',
        '    n_got <= n_got + 1;',
        '  end',
        '  if (o_valid && o_ready) begin',
        '    cap_w_addr[w_got] <= o_address;',
        '    cap_w_ext[w_got] <= o_extent;',
        '    cap_w_ends[w_got] <= o_ends;',
        '    cap_w_we[w_got] <= o_wrap_end;',
        '    cap_w_first[w_got] <= o_first;',
        '    cap_w_last[w_got] <= o_last;',
        '    cap_w_err[w_got] <= o_error;',
    ]
    for i in range(lw):
        lines.append(f'    cap_w_data[w_got * {lw} + {i}] <= o_data{i};')
        lines.append(f'    cap_w_be[w_got * {lw} + {i}] <= o_be{i};')
    lines += [
        '    w_got <= w_got + 1;',
        '  end',
        'end',
        'task step; begin @(posedge clk); #1; end endtask',
        'initial begin',
        '  reset_n = 0; o_ready = 1; w_valid = 0;',
        '  repeat (3) step();',
        '  if (n_valid || o_valid || w_ready || n_ready) fail("ADAPTER.RESET_SAFETY");',
        '  reset_n = 1; step();',
    ]

    n_cursor = 0
    for idx, case in enumerate(cases):
        addr, reach, size, burst, wr, prot, length, cache, aid, first, last, err, wrap_end = case
        ext = reach ^ first_beat_last(addr, size, wb)
        ends = 1 if reach == wide - 1 else 0
        start_s = (addr & (wide - 1)) // 4
        end_s = reach // 4
        exp_data = []
        exp_be = []
        for s in range(lw):
            if start_s <= s <= end_s:
                exp_data.append(0xA0000000 + (idx << 16) + (s << 4) + (s & 0xF))
                exp_be.append(((idx + s) % 15) + 1)
            else:
                exp_data.append(0)
                exp_be.append(0)
        lines.append(f'  // Case {idx}: addr=0x{addr:08x} reach={reach} size={size}')
        lines.append(
            f'  w_address = 32\'h{addr:08x}; w_extent = {wb}\'h{ext:x}; w_ends = {ends}; '
            f'w_wrap_end = {wrap_end}; w_write = {wr}; w_protection = 3\'b{prot:03b}; '
            f'w_length = 8\'h{length:02x}; w_size = 3\'d{size}; w_burst = 2\'d{burst}; '
            f'w_cache = 4\'h{cache:x}; w_id = 4\'d{aid}; '
            f'w_first = {first}; w_last = {last}; w_error = {err};'
        )
        for s in range(lw):
            lines.append(f'  w_data{s} = 32\'h{exp_data[s]:08x}; w_be{s} = 4\'h{exp_be[s]:x};')
        exp_n = _req_expected_narrow(wide, narrow, case)
        lines += [
            '  w_accepted = 0; w_valid = 1; guard = 0;',
            f'  while (w_got < {idx + 1}) begin',
            '    o_ready = ((cyc % 3) != 1); cyc = cyc + 1;',
            '    step();',
            '    if (w_accepted) w_valid = 0;',
            '    guard = guard + 1; if (guard > 64) fail("ADAPTER.HOLD_RELEASE");',
            '  end',
            '  w_valid = 0; o_ready = 1; step();',
            f'  if (n_got !== {n_cursor + len(exp_n)}) fail("ADAPTER.PACKET_BOUNDARY");',
        ]
        for j, (grp, na, ne, nends, nwe, nf, nl, nerr) in enumerate(exp_n):
            ni = n_cursor + j
            d0 = exp_data[grp * ln]
            dlast = exp_data[grp * ln + ln - 1]
            lines += [
                f'  if (cap_n_first[{ni}] !== 1\'b{nf} || cap_n_last[{ni}] !== 1\'b{nl}) fail("ADAPTER.PACKET_BOUNDARY");',
                f'  if (cap_n_addr[{ni}] !== 32\'h{na:08x} || cap_n_ext[{ni}] !== {nb}\'h{ne:x} || '
                f'cap_n_ends[{ni}] !== 1\'b{nends} || cap_n_we[{ni}] !== 1\'b{nwe}) fail("ADAPTER.NARROW_META");',
                f'  if (cap_n_err[{ni}] !== 1\'b{nerr}) fail("ADAPTER.ERR_MERGE");',
                f'  if (cap_n_d0[{ni}] !== 32\'h{d0:08x} || cap_n_dlast[{ni}] !== 32\'h{dlast:08x}) fail("ADAPTER.BYTE_CONSERVATION");',
            ]
        n_cursor += len(exp_n)
        lines += [
            f'  if (cap_w_first[{idx}] !== 1\'b{first} || cap_w_last[{idx}] !== 1\'b{last}) fail("ADAPTER.PACKET_BOUNDARY");',
            f'  if (cap_w_addr[{idx}] !== 32\'h{addr:08x} || cap_w_ext[{idx}] !== {wb}\'h{ext:x} || '
            f'cap_w_ends[{idx}] !== 1\'b{ends} || cap_w_we[{idx}] !== 1\'b{wrap_end}) fail("ADAPTER.WIDE_META");',
            f'  if (cap_w_err[{idx}] !== 1\'b{err}) fail("ADAPTER.ERR_MERGE");',
        ]
        for s in range(lw):
            lines.append(
                f'  if (cap_w_data[{idx * lw + s}] !== 32\'h{exp_data[s]:08x} || '
                f'cap_w_be[{idx * lw + s}] !== 4\'h{exp_be[s]:x}) fail("ADAPTER.BYTE_CONSERVATION");'
            )

    # Extra case: error injected only on second narrow fragment so des.error_or is exercised.
    err_idx = len(cases)
    lines += [
        f'  // Case {err_idx}: second-fragment error merge check',
        f'  w_address = 32\'h00009000; w_extent = {wb}\'h0; w_ends = 1; w_wrap_end = 0;',
        f'  w_write = 1; w_protection = 3\'b000; w_length = 8\'h00; w_size = 3\'d{wb};',
        '  w_burst = 2\'d1; w_cache = 4\'h0; w_id = 4\'d1; w_first = 1; w_last = 1; w_error = 0;',
    ]
    for s in range(lw):
        lines.append(f'  w_data{s} = 32\'h90000000 + {s}; w_be{s} = 4\'hf;')
    lines += [
        '  inject_n2_err = 1; w_accepted = 0; w_valid = 1; guard = 0;',
        f'  while (w_got < {err_idx + 1}) begin',
        '    o_ready = 1; step();',
        '    if (w_accepted) w_valid = 0;',
        '    guard = guard + 1; if (guard > 64) fail("ADAPTER.HOLD_RELEASE");',
        '  end',
        '  w_valid = 0; inject_n2_err = 0; step();',
        f'  if (cap_w_err[{err_idx}] !== 1\'b1) fail("ADAPTER.ERR_MERGE");',
        f'  $display("WIDTH_ADAPTER_PASS deliveries=%0d narrow=%0d", w_got, n_got);',
        '  $finish;',
        'end',
        'endmodule',
    ]
    (work / 'tb.sv').write_text('\n'.join(lines) + '\n', encoding='utf-8')
    return len(cases) + 1, n_cursor + 2


def _write_rsp_bench(work, wide, narrow):
    """Round-trip 2:1 response serializer -> response assembler including >64B full-word runs."""
    lw = wide // 4
    ln = narrow // 4
    wb = int(math.log2(wide))
    nb = int(math.log2(narrow))
    half = narrow
    ser_mod = f'nocloom_response_serializer_{wide}x{narrow}'
    des_mod = f'nocloom_response_deserializer_{wide}x{narrow}'
    # (addr, reach, result, aid, first, last, cut, err, wrap_end)
    cases = [
        # Full wide word spanning both halves.
        (0x00010000, wide - 1, 0, 1, 1, 1, 0, 0, 0),
        # Cross-half partial run ending mid high half (checks high-half reach & second addr).
        (0x00020000 + half - 12, half + 19, 0, 2, 1, 0, 0, 0, 0),
        # Cross-half run with cut=1 and wrap_end=1 on second half.
        (0x00030000, wide - 1, 0, 3, 0, 0, 1, 0, 1),
        # Low-half only run with last=1.
        (0x00040000 + 8, 23, 0, 0, 1, 1, 0, 0, 0),
        # High-half only run with last=1.
        (0x00050000 + half + 4, half + 15, 0, 1, 1, 1, 0, 0, 0),
        # Full-word error response (result=2 SLVERR): assembler zeroes payload data.
        (0x00060000, wide - 1, 2, 2, 1, 1, 0, 1, 0),
    ]

    lines = [
        '`timescale 1ns/1ps',
        'module tb;',
        'reg clk = 0; reg reset_n = 0;',
        'always #5 clk = ~clk;',
        'task fail; input [255:0] tag; begin',
        '  $display("ASSERT_FAIL:%0s", tag);',
        '  $fatal(1);',
        'end endtask',
        'reg w_valid = 0, w_first = 0, w_last = 0, w_cut = 0, w_error = 0, w_wrap_end = 0;',
        'reg [31:0] w_address = 0; reg [1:0] w_result = 0; reg [1:0] w_id = 0;',
        f'reg [{wb - 1}:0] w_reach = 0;',
        'wire w_ready;',
    ]
    for i in range(lw):
        lines.append(f'reg [31:0] w_data{i} = 0;')
    lines += [
        'wire n_valid, n_ready, n_first, n_last, n_cut, n_error, n_wrap_end;',
        'wire [31:0] n_address; wire [1:0] n_result; wire [1:0] n_id;',
        f'wire [{nb - 1}:0] n_reach;',
    ]
    for i in range(ln):
        lines.append(f'wire [31:0] n_data{i};')
    lines += [
        'wire o_valid, o_first, o_last, o_cut, o_error, o_wrap_end;',
        'reg o_ready = 1;',
        'wire [31:0] o_address; wire [1:0] o_result; wire [1:0] o_id;',
        f'wire [{wb - 1}:0] o_reach;',
    ]
    for i in range(lw):
        lines.append(f'wire [31:0] o_data{i};')

    ser_ports = [
        '.nl_clk(clk)', '.nl_reset_n(reset_n)',
        '.nl_wide_valid(w_valid)', '.nl_wide_ready(w_ready)',
        '.nl_wide_first(w_first)', '.nl_wide_last(w_last)', '.nl_wide_cut(w_cut)',
        '.nl_wide_error(w_error)', '.nl_wide_address(w_address)', '.nl_wide_result(w_result)',
        '.nl_wide_id(w_id)', '.nl_wide_reach(w_reach)', '.nl_wide_wrap_end(w_wrap_end)',
        '.nl_narrow_valid(n_valid)', '.nl_narrow_ready(n_ready)',
        '.nl_narrow_first(n_first)', '.nl_narrow_last(n_last)', '.nl_narrow_cut(n_cut)',
        '.nl_narrow_error(n_error)', '.nl_narrow_address(n_address)', '.nl_narrow_result(n_result)',
        '.nl_narrow_id(n_id)', '.nl_narrow_reach(n_reach)', '.nl_narrow_wrap_end(n_wrap_end)',
    ]
    des_ports = [
        '.nl_clk(clk)', '.nl_reset_n(reset_n)',
        '.nl_narrow_valid(n_valid)', '.nl_narrow_ready(n_ready)',
        '.nl_narrow_first(n_first)', '.nl_narrow_last(n_last)', '.nl_narrow_cut(n_cut)',
        '.nl_narrow_error(n_error)', '.nl_narrow_address(n_address)', '.nl_narrow_result(n_result)',
        '.nl_narrow_id(n_id)', '.nl_narrow_reach(n_reach)', '.nl_narrow_wrap_end(n_wrap_end)',
        '.nl_wide_valid(o_valid)', '.nl_wide_ready(o_ready)',
        '.nl_wide_first(o_first)', '.nl_wide_last(o_last)', '.nl_wide_cut(o_cut)',
        '.nl_wide_error(o_error)', '.nl_wide_address(o_address)', '.nl_wide_result(o_result)',
        '.nl_wide_id(o_id)', '.nl_wide_reach(o_reach)', '.nl_wide_wrap_end(o_wrap_end)',
    ]
    for i in range(lw):
        ser_ports.append(f'.nl_wide_data{i}(w_data{i})')
        des_ports.append(f'.nl_wide_data{i}(o_data{i})')
    for i in range(ln):
        ser_ports.append(f'.nl_narrow_data{i}(n_data{i})')
        des_ports.append(f'.nl_narrow_data{i}(n_data{i})')

    lines.append(f'{ser_mod} ser ({", ".join(ser_ports)});')
    lines.append(f'{des_mod} des ({", ".join(des_ports)});')

    max_n = 32
    max_w = 16
    lines += [
        f'reg [31:0] cap_n_addr [0:{max_n - 1}];',
        f'reg [{nb - 1}:0] cap_n_reach [0:{max_n - 1}];',
        f'reg cap_n_first [0:{max_n - 1}]; reg cap_n_last [0:{max_n - 1}];',
        f'reg cap_n_cut [0:{max_n - 1}]; reg cap_n_we [0:{max_n - 1}];',
        f'reg [31:0] cap_n_d0 [0:{max_n - 1}]; reg [31:0] cap_n_dlast [0:{max_n - 1}];',
        f'reg [31:0] cap_w_addr [0:{max_w - 1}];',
        f'reg [{wb - 1}:0] cap_w_reach [0:{max_w - 1}];',
        f'reg [1:0] cap_w_res [0:{max_w - 1}]; reg [1:0] cap_w_id [0:{max_w - 1}];',
        f'reg cap_w_first [0:{max_w - 1}]; reg cap_w_last [0:{max_w - 1}];',
        f'reg cap_w_cut [0:{max_w - 1}]; reg cap_w_err [0:{max_w - 1}]; reg cap_w_we [0:{max_w - 1}];',
        f'reg [31:0] cap_w_data [0:{max_w * lw - 1}];',
        'integer n_got = 0; integer w_got = 0; integer cyc = 0; integer guard = 0;',
        'reg w_accepted = 0;',
        'always @(posedge clk) if (reset_n) begin',
        '  if (w_valid && w_ready) w_accepted <= 1;',
        '  if (n_valid && n_ready) begin',
        '    cap_n_addr[n_got] <= n_address;',
        '    cap_n_reach[n_got] <= n_reach;',
        '    cap_n_first[n_got] <= n_first;',
        '    cap_n_last[n_got] <= n_last;',
        '    cap_n_cut[n_got] <= n_cut;',
        '    cap_n_we[n_got] <= n_wrap_end;',
        '    cap_n_d0[n_got] <= n_data0;',
        f'    cap_n_dlast[n_got] <= n_data{ln - 1};',
        '    n_got <= n_got + 1;',
        '  end',
        '  if (o_valid && o_ready) begin',
        '    cap_w_addr[w_got] <= o_address;',
        '    cap_w_reach[w_got] <= o_reach;',
        '    cap_w_res[w_got] <= o_result;',
        '    cap_w_id[w_got] <= o_id;',
        '    cap_w_first[w_got] <= o_first;',
        '    cap_w_last[w_got] <= o_last;',
        '    cap_w_cut[w_got] <= o_cut;',
        '    cap_w_err[w_got] <= o_error;',
        '    cap_w_we[w_got] <= o_wrap_end;',
    ]
    for i in range(lw):
        lines.append(f'    cap_w_data[w_got * {lw} + {i}] <= o_data{i};')
    lines += [
        '    w_got <= w_got + 1;',
        '  end',
        'end',
        'task step; begin @(posedge clk); #1; end endtask',
        'initial begin',
        '  reset_n = 0; o_ready = 1; w_valid = 0;',
        '  repeat (3) step();',
        '  if (n_valid || o_valid || w_ready || n_ready) fail("ADAPTER.RESET_SAFETY");',
        '  reset_n = 1; step();',
    ]

    n_cursor = 0
    for idx, case in enumerate(cases):
        addr, reach, res, aid, first, last, cut, err, wrap_end = case
        start_s = (addr & (wide - 1)) // 4
        end_s = reach // 4
        in_data = [
            (0xC0000000 + (idx << 16) + (s << 4) + (s & 0xF)) if start_s <= s <= end_s else 0
            for s in range(lw)
        ]
        failed = (err != 0) or (res != 0)
        exp_wide_data = [0 if failed else v for v in in_data]
        low_used = (addr & half) == 0
        high_used = (not low_used) or ((reach & half) != 0)
        exp_n = []
        if low_used and high_used:
            exp_n.append((0, addr, half - 1, first, 0, 0, 0))
            exp_n.append((1, (addr & ~(half - 1)) | half, reach & (half - 1), 0, last, cut, wrap_end))
        else:
            grp = 0 if low_used else 1
            exp_n.append((grp, addr, reach & (half - 1), first, last, cut, wrap_end))
        lines.append(
            f'  w_address = 32\'h{addr:08x}; w_reach = {wb}\'h{reach:x}; w_result = 2\'d{res}; '
            f'w_id = 2\'d{aid}; w_first = {first}; w_last = {last}; w_cut = {cut}; '
            f'w_error = {err}; w_wrap_end = {wrap_end};'
        )
        for s in range(lw):
            lines.append(f'  w_data{s} = 32\'h{in_data[s]:08x};')
        lines += [
            '  w_accepted = 0; w_valid = 1; guard = 0;',
            f'  while (w_got < {idx + 1}) begin',
            '    o_ready = ((cyc % 3) != 2); cyc = cyc + 1;',
            '    step();',
            '    if (w_accepted) w_valid = 0;',
            '    guard = guard + 1; if (guard > 64) fail("ADAPTER.RSP_HOLD_RELEASE");',
            '  end',
            '  w_valid = 0; o_ready = 1; step();',
            f'  if (n_got !== {n_cursor + len(exp_n)}) fail("ADAPTER.RSP_NARROW_COUNT");',
        ]
        for j, (grp, na, nr, nf, nl, nc, nwe) in enumerate(exp_n):
            ni = n_cursor + j
            d0 = in_data[grp * ln]
            dlast = in_data[grp * ln + ln - 1]
            lines += [
                f'  if (cap_n_addr[{ni}] !== 32\'h{na:08x} || cap_n_reach[{ni}] !== {nb}\'h{nr:x} || '
                f'cap_n_first[{ni}] !== 1\'b{nf} || cap_n_last[{ni}] !== 1\'b{nl} || '
                f'cap_n_cut[{ni}] !== 1\'b{nc} || cap_n_we[{ni}] !== 1\'b{nwe}) fail("ADAPTER.RSP_NARROW_META");',
                f'  if (cap_n_d0[{ni}] !== 32\'h{d0:08x} || cap_n_dlast[{ni}] !== 32\'h{dlast:08x}) fail("ADAPTER.RSP_BYTE_CONSERVATION");',
            ]
        n_cursor += len(exp_n)
        lines += [
            f'  if (cap_w_addr[{idx}] !== 32\'h{addr:08x} || cap_w_reach[{idx}] !== {wb}\'h{reach:x} || '
            f'cap_w_res[{idx}] !== 2\'d{res} || cap_w_id[{idx}] !== 2\'d{aid} || '
            f'cap_w_first[{idx}] !== 1\'b{first} || cap_w_last[{idx}] !== 1\'b{last} || '
            f'cap_w_cut[{idx}] !== 1\'b{cut} || cap_w_err[{idx}] !== 1\'b{err} || '
            f'cap_w_we[{idx}] !== 1\'b{wrap_end}) fail("ADAPTER.RSP_WIDE_META");',
        ]
        for s in range(lw):
            lines.append(
                f'  if (cap_w_data[{idx * lw + s}] !== 32\'h{exp_wide_data[s]:08x}) '
                'fail("ADAPTER.RSP_BYTE_CONSERVATION");'
            )

    lines += [
        f'  $display("WIDTH_ADAPTER_PASS deliveries=%0d narrow=%0d", w_got, n_got);',
        '  $finish;',
        'end',
        'endmodule',
    ]
    (work / 'tb.sv').write_text('\n'.join(lines) + '\n', encoding='utf-8')
    return len(cases), n_cursor


def _write_assembler_bench(work, wide, narrow):
    """Test multi-ratio response assembler (up to 32:1) including full gather and result flush."""
    lw = wide // 4
    ln = narrow // 4
    groups = wide // narrow
    wb = int(math.log2(wide))
    nb = int(math.log2(narrow))
    des_mod = f'nocloom_response_deserializer_{wide}x{narrow}'

    lines = [
        '`timescale 1ns/1ps',
        'module tb;',
        'reg clk = 0; reg reset_n = 0;',
        'always #5 clk = ~clk;',
        'task fail; input [255:0] tag; begin',
        '  $display("ASSERT_FAIL:%0s", tag);',
        '  $fatal(1);',
        'end endtask',
        'reg n_valid = 0, n_first = 0, n_last = 0, n_cut = 0, n_error = 0, n_wrap_end = 0;',
        'reg [31:0] n_address = 0; reg [1:0] n_result = 0; reg [1:0] n_id = 0;',
        f'reg [{nb - 1}:0] n_reach = 0;',
        'wire n_ready;',
    ]
    for i in range(ln):
        lines.append(f'reg [31:0] n_data{i} = 0;')
    lines += [
        'wire o_valid, o_first, o_last, o_cut, o_error, o_wrap_end;',
        'reg o_ready = 1;',
        'wire [31:0] o_address; wire [1:0] o_result; wire [1:0] o_id;',
        f'wire [{wb - 1}:0] o_reach;',
    ]
    for i in range(lw):
        lines.append(f'wire [31:0] o_data{i};')

    des_ports = [
        '.nl_clk(clk)', '.nl_reset_n(reset_n)',
        '.nl_narrow_valid(n_valid)', '.nl_narrow_ready(n_ready)',
        '.nl_narrow_first(n_first)', '.nl_narrow_last(n_last)', '.nl_narrow_cut(n_cut)',
        '.nl_narrow_error(n_error)', '.nl_narrow_address(n_address)', '.nl_narrow_result(n_result)',
        '.nl_narrow_id(n_id)', '.nl_narrow_reach(n_reach)', '.nl_narrow_wrap_end(n_wrap_end)',
        '.nl_wide_valid(o_valid)', '.nl_wide_ready(o_ready)',
        '.nl_wide_first(o_first)', '.nl_wide_last(o_last)', '.nl_wide_cut(o_cut)',
        '.nl_wide_error(o_error)', '.nl_wide_address(o_address)', '.nl_wide_result(o_result)',
        '.nl_wide_id(o_id)', '.nl_wide_reach(o_reach)', '.nl_wide_wrap_end(o_wrap_end)',
    ]
    for i in range(ln):
        des_ports.append(f'.nl_narrow_data{i}(n_data{i})')
    for i in range(lw):
        des_ports.append(f'.nl_wide_data{i}(o_data{i})')
    lines.append(f'{des_mod} des ({", ".join(des_ports)});')

    lines += [
        'reg [31:0] cap_addr [0:7];',
        f'reg [{wb - 1}:0] cap_reach [0:7];',
        'reg [1:0] cap_res [0:7]; reg cap_first [0:7]; reg cap_last [0:7];',
        'reg cap_err [0:7]; reg cap_we [0:7];',
        f'reg [31:0] cap_data [0:{8 * lw - 1}];',
        'integer w_got = 0; integer guard = 0;',
        'reg n_accepted = 0;',
        'always @(posedge clk) if (reset_n) begin',
        '  if (n_valid && n_ready) n_accepted <= 1;',
        '  if (o_valid && o_ready) begin',
        '    cap_addr[w_got] <= o_address; cap_reach[w_got] <= o_reach;',
        '    cap_res[w_got] <= o_result; cap_first[w_got] <= o_first;',
        '    cap_last[w_got] <= o_last; cap_err[w_got] <= o_error;',
        '    cap_we[w_got] <= o_wrap_end;',
    ]
    for i in range(lw):
        lines.append(f'    cap_data[w_got * {lw} + {i}] <= o_data{i};')
    lines += [
        '    w_got <= w_got + 1;',
        '  end',
        'end',
        'task step; begin @(posedge clk); #1; end endtask',
        'task send_beat; begin',
        '  n_accepted = 0; n_valid = 1; guard = 0;',
        '  while (!n_accepted) begin',
        '    step();',
        '    guard = guard + 1; if (guard > 32) fail("ADAPTER.ASM_STALL");',
        '  end',
        '  n_valid = 0;',
        'end endtask',
        'initial begin',
        '  reset_n = 0; o_ready = 1; n_valid = 0;',
        '  repeat (3) step();',
        '  reset_n = 1; step();',
        '  // Phase 1: full multi-group gather across all groups.',
    ]
    # Phase 1: send all `groups` beats from base 0x0010_0000.
    base1 = 0x00100000
    for g in range(groups):
        lines.append(
            f'  n_address = 32\'h{base1 + g * narrow:08x}; n_reach = {nb}\'h{narrow - 1:x}; '
            f'n_result = 2\'d0; n_id = 2\'d1; n_first = {1 if g == 0 else 0}; '
            f'n_last = {1 if g == groups - 1 else 0}; n_cut = 0; n_error = 0; n_wrap_end = 0;'
        )
        for j in range(ln):
            val = 0xD1000000 + ((g * ln + j) << 4) + (g & 0xF)
            lines.append(f'  n_data{j} = 32\'h{val:08x};')
        lines.append('  send_beat();')
    lines += [
        '  step();',
        '  if (w_got !== 1) fail("ADAPTER.ASM_GATHER_COUNT");',
        f'  if (cap_addr[0] !== 32\'h{base1:08x} || cap_reach[0] !== {wb}\'h{wide - 1:x} || '
        'cap_first[0] !== 1\'b1 || cap_last[0] !== 1\'b1 || cap_res[0] !== 2\'d0 || '
        'cap_err[0] !== 1\'b0 || cap_we[0] !== 1\'b0) fail("ADAPTER.ASM_GATHER_META");',
    ]
    for s in range(lw):
        g = s // ln
        val = 0xD1000000 + (s << 4) + (g & 0xF)
        lines.append(f'  if (cap_data[{s}] !== 32\'h{val:08x}) fail("ADAPTER.ASM_GATHER_DATA");')

    # Phase 2: result flush (group 0 OKAY, group 1 OKAY, group 2 SLVERR with last=1).
    base2 = 0x00200000
    flush_at = min(2, groups - 1)
    lines.append('  // Phase 2: outcome change flushes stored lower groups then emits error group.')
    for g in range(flush_at):
        lines.append(
            f'  n_address = 32\'h{base2 + g * narrow:08x}; n_reach = {nb}\'h{narrow - 1:x}; '
            f'n_result = 2\'d0; n_id = 2\'d2; n_first = {1 if g == 0 else 0}; '
            'n_last = 0; n_cut = 0; n_error = 0; n_wrap_end = 0;'
        )
        for j in range(ln):
            lines.append(f'  n_data{j} = 32\'h{0xE2000000 + g * ln + j:08x};')
        lines.append('  send_beat();')
    lines.append(
        f'  n_address = 32\'h{base2 + flush_at * narrow:08x}; n_reach = {nb}\'h{narrow - 1:x}; '
        'n_result = 2\'d2; n_id = 2\'d2; n_first = 0; n_last = 1; n_cut = 0; n_error = 0; n_wrap_end = 0;'
    )
    for j in range(ln):
        lines.append(f'  n_data{j} = 32\'hBAD0000{j:x};')
    lines.append('  send_beat();')
    lines += [
        '  step();',
        '  if (w_got !== 3) fail("ADAPTER.ASM_FLUSH_COUNT");',
        # Flushed run: address=base2, reach=flush_at*narrow - 1, first=1, last=0, wrap_end=1, res=0.
        f'  if (cap_addr[1] !== 32\'h{base2:08x} || cap_reach[1] !== {wb}\'h{flush_at * narrow - 1:x} || '
        'cap_first[1] !== 1\'b1 || cap_last[1] !== 1\'b0 || cap_we[1] !== 1\'b1 || '
        'cap_res[1] !== 2\'d0) fail("ADAPTER.ASM_FLUSH_META");',
        # Following error beat: address=base2+flush_at*narrow, reach=(flush_at+1)*narrow-1, last=1, res=2, data=0.
        f'  if (cap_addr[2] !== 32\'h{base2 + flush_at * narrow:08x} || '
        f'cap_reach[2] !== {wb}\'h{(flush_at + 1) * narrow - 1:x} || '
        'cap_first[2] !== 1\'b0 || cap_last[2] !== 1\'b1 || cap_res[2] !== 2\'d2) fail("ADAPTER.ASM_ERR_META");',
    ]
    for s in range(lw):
        exp1 = (0xE2000000 + s) if s < flush_at * ln else 0
        lines.append(f'  if (cap_data[{lw + s}] !== 32\'h{exp1:08x}) fail("ADAPTER.ASM_FLUSH_DATA");')
        lines.append(f'  if (cap_data[{2 * lw + s}] !== 32\'h0) fail("ADAPTER.ASM_ERR_ZERO");')

    lines += [
        f'  $display("WIDTH_ADAPTER_PASS deliveries=%0d narrow=%0d", w_got, {groups + flush_at + 1});',
        '  $finish;',
        'end',
        'endmodule',
    ]
    (work / 'tb.sv').write_text('\n'.join(lines) + '\n', encoding='utf-8')
    return 3, groups + flush_at + 1


def _run_case(root, fixture, label, cmd_args, write_fn, expected_fail=None, prepare=False):
    work = root / label
    work.mkdir(parents=True, exist_ok=True)
    subprocess.run([str(fixture), str(work)] + cmd_args, check=True, timeout=60)
    (work / 'network.v').write_bytes((work / 'adapter.v').read_bytes())
    w_tot, n_tot = write_fn(work)
    pass_line = f'WIDTH_ADAPTER_PASS deliveries={w_tot} narrow={n_tot}'
    (work / 'scenario.json').write_text(
        json.dumps({'case': label, 'expected_fail': expected_fail}) + '\n', encoding='utf-8'
    )
    if prepare:
        return {'case': label, 'status': 'PREPARED', 'expected_fail': expected_fail}
    rc = simulate(work, root / 'compiled')
    log = (work / 'simulation.log').read_text(encoding='utf-8')
    if expected_fail:
        if f'ASSERT_FAIL:{expected_fail}' not in log.splitlines() or 'WIDTH_ADAPTER_PASS' in log:
            raise RuntimeError(f'Designated checker {expected_fail} was not triggered: {work}\n{log}')
        return {'case': label, 'status': 'CAUGHT', 'simulation_exit': rc, 'expected_fail': expected_fail}
    if rc or pass_line not in log or 'ASSERT_FAIL:' in log:
        raise RuntimeError(f'Case {label} failed: {work}\n{log}')
    return {'case': label, 'status': 'PASS', 'simulation_exit': rc, 'expected_fail': None}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--fixture', required=True)
    p.add_argument('--work', required=True)
    p.add_argument('--wide', type=int, required=True)
    p.add_argument('--narrow', type=int, required=True)
    p.add_argument('--prepare', action='store_true')
    args = p.parse_args()

    fixture = Path(args.fixture).resolve()
    root = Path(args.work).resolve()
    rows = []

    # Request burst-run round-trip + three fault controls + byte-identity restore.
    req_writer = lambda w: _write_req_bench(w, args.wide, args.narrow)
    rows.append(_run_case(root, fixture, 'req_baseline', [str(args.wide), str(args.narrow), 'runs'],
                          req_writer, None, args.prepare))
    for fault, marker in [('premature_last', 'ADAPTER.PACKET_BOUNDARY'),
                          ('lane_shift', 'ADAPTER.BYTE_CONSERVATION'),
                          ('drop_err', 'ADAPTER.ERR_MERGE')]:
        rows.append(_run_case(root, fixture, f'req_{fault}',
                              [str(args.wide), str(args.narrow), 'runs', fault],
                              req_writer, marker, args.prepare))
    restored = root / 'req_restored'
    restored.mkdir(parents=True, exist_ok=True)
    subprocess.run([str(fixture), str(restored), str(args.wide), str(args.narrow), 'runs'],
                   check=True, timeout=60)
    (restored / 'network.v').write_bytes((restored / 'adapter.v').read_bytes())
    req_writer(restored)
    for name in ('network.v', 'tb.sv'):
        if (root / 'req_baseline' / name).read_bytes() != (restored / name).read_bytes():
            raise RuntimeError(f'Recovery did not restore baseline {name}')
    rows.append({'case': 'req_restored', 'status': 'PASS', 'proven_by': 'byte_identity'})

    # Response burst-run 2:1 round-trip (serializer + assembler) + fault controls.
    rsp_writer = lambda w: _write_rsp_bench(w, args.wide, args.narrow)
    rows.append(_run_case(root, fixture, 'rsp_baseline',
                          [str(args.wide), str(args.narrow), 'response_runs'],
                          rsp_writer, None, args.prepare))
    for fault, marker in [('premature_last', 'ADAPTER.RSP_NARROW_COUNT'),
                          ('lane_shift', 'ADAPTER.RSP_BYTE_CONSERVATION')]:
        rows.append(_run_case(root, fixture, f'rsp_{fault}',
                              [str(args.wide), str(args.narrow), 'response_runs', fault],
                              rsp_writer, marker, args.prepare))

    # Multi-ratio response assemblers (up to 32:1 for 128B -> 4B).
    asm_narrows = [4, 32] if args.wide == 128 else [4]
    for asm_n in asm_narrows:
        asm_writer = lambda w, n=asm_n: _write_assembler_bench(w, args.wide, n)
        rows.append(_run_case(root, fixture, f'rsp_asm_{args.wide}x{asm_n}',
                              [str(args.wide), str(asm_n), 'response_assembler'],
                              asm_writer, None, args.prepare))

    if not args.prepare:
        (root / 'results.json').write_text(json.dumps(rows, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
