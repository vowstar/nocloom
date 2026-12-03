"""Prove the transfer counts of the link load report on the generated width adapters.

For each definition, the fixture emits the width adapters that its network plans, with the
parameters that the exchange gives them (a request deserializer with and without its merge gate).
Adapters with the same text are proved once. A harness drives one packet into an adapter as the
runs of the words before it: D bytes of beats of S bytes from start address o, at most four wide
words, with free stalls on both sides. Each handshake on the other side must carry the next run
of the packing rule of the link load report on the word after the adapter:

| Adapter | Run |
| --- | --- |
| Request deserializer or serializer, response serializer | Up to the next word or the packet end. One beat when the beats travel alone (the merge gate, or runs of single beats) |
| Response assembler, one response code | Up to the next word or the packet end |
| Response assembler, codes change between target words | That run, or a part of it that ends at a target word |

The runs of the rule are ceil((o mod W + D) / W) for a word of W bytes, D / min(S, W) for beats
alone (LoadReport.fill_eq_transfers). abc pdr proves the runs for every start, size, length, code
and stall sequence (sby prove mode, complete over the finite input space). A control task asserts
that no packet ends: it must fail, so the proved properties are not vacuous.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def log2(n):
    return n.bit_length() - 1


def harness(adapter, mode):
    """The SystemVerilog harness of one adapter and mode."""
    response, serializer = adapter['response'], adapter['serializer']
    wide, narrow = adapter['wide'], adapter['narrow']
    source, sink = ('wide', 'narrow') if serializer else ('narrow', 'wide')
    word_in = wide if serializer else narrow
    word_out = narrow if serializer else wide
    ports = adapter['ports']
    width = {p['name']: p['width'] for p in ports}
    aw = width[f'nl_{source}_address']
    bits_in, bits_out = log2(word_in), log2(word_out)

    def runs(prefix, word, at):
        """The run from `at`: up to the next word or the packet end, or one beat."""
        return [
            f'  wire [{aw - 1}:0] {prefix}_next = ({at} | {word - 1}) + 1;',
            f'  wire [{aw - 1}:0] {prefix}_word_end = {prefix}_next < last_end ? {prefix}_next'
            ' : last_end;',
            f'  wire [{aw - 1}:0] {prefix}_end = (join || beat > {word}) ? {prefix}_word_end'
            f' : {at} + beat;',
        ]
    lines = [
        'module harness(input clk);',
        '  reg init = 1;',
        '  always @(posedge clk) init <= 0;',
        '  wire rst_n = !init;',
        # One packet from a start in the first 256 bytes: the adapters read only low address bits.
        '  (* anyconst *) reg [7:0] start;',
        '  (* anyconst *) reg [2:0] size;',
        '  (* anyconst *) reg [8:0] beats;',
        '  (* anyconst *) reg join;',
        '  (* anyseq *) reg go, take;',
        '  (* anyseq *) reg [1:0] code;',
        f'  wire [{aw - 1}:0] base = start;',
        f'  wire [{aw - 1}:0] beat = 1 << size;',
        f'  wire [{aw - 1}:0] bytes = beats << size;',
        '  always @* begin',
        f'    assume(size >= 2 && beat <= {2 * wide});',
        f'    assume(beats != 0 && bytes <= {4 * wide});',
        '    assume((base & (beat - 1)) == 0);',
        '  end',
        f'  wire [{aw - 1}:0] last_end = base + bytes;',
        # The runs that the words before the adapter give.
        '  reg moved = 0, in_done = 0, held = 0;',
        f'  reg [{aw - 1}:0] at;',
        f'  wire [{aw - 1}:0] cur = moved ? at : base;',
        *runs('in', word_in, 'cur'),
        f'  wire [{bits_in - 1}:0] reach = in_end - 1;',
        f'  wire [{bits_in - 1}:0] first_last = cur | (beat - 1);',
        '  wire in_valid = rst_n && !in_done && (held || go);',
        '  wire in_ready;',
        '  wire in_fire = in_valid && in_ready;',
        '  reg [1:0] code_held;',
        '  wire [1:0] result = held ? code_held : code;',
        '  always @(posedge clk) begin',
        '    held <= in_valid && !in_ready;',
        '    code_held <= result;',
        '    if (in_fire) begin',
        '      at <= in_end;',
        '      moved <= 1;',
        '      if (in_end == last_end) in_done <= 1;',
        '    end',
        '  end',
        # The runs that must leave: the same rule on the word after the adapter.
        '  reg out_moved = 0, out_done = 0;',
        f'  reg [{aw - 1}:0] out_at;',
        f'  wire [{aw - 1}:0] out_cur = out_moved ? out_at : base;',
        *runs('out', word_out, 'out_cur'),
        '  wire out_valid, out_last;',
        f'  wire [{aw - 1}:0] out_address;',
        f'  wire [{bits_out - 1}:0] out_reach;',
        '  wire out_ready = rst_n && take;',
        '  wire out_fire = out_valid && out_ready;',
        f'  wire [{aw - 1}:0] out_stop = (out_address & ~{aw}\'d{word_out - 1}) + out_reach + 1;',
        '  always @(posedge clk) if (out_fire) begin',
        '    out_at <= out_stop;',
        '    out_moved <= 1;',
        '    if (out_last) out_done <= 1;',
        '  end',
        '  always @(posedge clk) if (rst_n) begin',
    ]
    if mode == 'control':
        lines.append('    assert(!(out_fire && out_last));')
    else:
        lines += [
            '    if (out_done) assert(!out_valid);',
            '    if (out_fire) begin',
            '      assert(out_address == out_cur);',
            '      assert(out_last == (out_stop == last_end));',
        ]
        if mode == 'codes':
            # A code change ends a run early at a target word: never beyond the run of the rule.
            lines += [
                '      assert(out_stop > out_cur && out_stop <= out_end);',
                f'      assert(out_stop == out_end || (out_stop & {word_in - 1}) == 0);',
            ]
        else:
            lines.append('      assert(out_stop == out_end);')
        lines.append('    end')
    lines.append('  end')
    # Without a merge gate a deserializer joins every run, and a response assembler gathers the
    # target words of a packet: the runs before it end at its narrow words.
    if not serializer and not any(p['signal'] == 'merge' for p in ports):
        lines.append('  always @* assume(join);')
    # Response runs keep one code unless the mode changes codes between target words.
    if response and mode != 'codes':
        lines.append('  always @* assume(code == 0 || held);')
    if not response:
        # The reach of a request run from its extent (width_adapter.hpp).
        lines.append(f'  wire [{bits_out - 1}:0] out_extent;')
        lines.append(f'  assign out_reach = out_extent ^ (out_address | (beat - 1));')
    connections = []
    for p in ports:
        name, signal, end = p['name'], p['signal'], p['endpoint']
        if signal == 'clock':
            value = 'clk'
        elif name.endswith('reset_n'):
            value = 'rst_n'
        elif not p['input']:
            value = {(sink, 'valid'): 'out_valid', (sink, 'last'): 'out_last',
                     (sink, 'address'): 'out_address',
                     (sink, 'reach'): 'out_reach', (sink, 'extent'): 'out_extent',
                     (source, 'ready'): 'in_ready'}.get((end, signal), '')
        elif end == sink and signal == 'ready':
            value = 'out_ready'
        elif signal == 'merge':
            value = 'join'
        elif end == source:
            value = {'valid': 'in_valid', 'first': 'cur == base', 'last': 'in_end == last_end',
                     'error': "1'b0", 'address': 'cur', 'size': 'size', 'burst': "2'd1",
                     'extent': 'first_last ^ reach', 'ends': f"reach == {word_in - 1}",
                     'wrap_end': "1'b0", 'cut': "1'b0", 'reach': 'reach',
                     'result': 'result'}.get(signal)
            if value is None:
                # A field that the rule does not read: free, and constant in the packet.
                lines.append(f'  (* anyconst *) reg [{p["width"] - 1}:0] free_{name};')
                value = f'free_{name}'
        else:
            raise SystemExit(f'unexpected port {name}')
        connections.append(f'    .{name}({value})')
    lines.append(f'  {adapter["module"]} dut (\n' + ',\n'.join(connections) + '\n  );')
    lines.append('endmodule')
    return '\n'.join(lines) + '\n'


def modes(adapter):
    if adapter['response'] and not adapter['serializer']:
        return ['contiguous', 'codes', 'control']
    return ['counts', 'control']


def prove(folder, rtl, top_text, timeout):
    folder.mkdir(parents=True)
    (folder / 'adapter.v').write_text(rtl)
    (folder / 'harness.sv').write_text(top_text)
    (folder / 'task.sby').write_text(
        f'[options]\nmode prove\ntimeout {timeout}\naigsmt none\n\n[engines]\nabc pdr\n\n[script]\n'
        'read_verilog adapter.v\nread -formal harness.sv\nprep -top harness\n\n'
        '[files]\nadapter.v\nharness.sv\n')
    result = subprocess.run(['sby', 'task.sby'], cwd=folder, capture_output=True, text=True,
                            timeout=timeout + 120)
    (folder / 'run.log').write_text(result.stdout + result.stderr)
    status = folder / 'task' / 'status'
    text = status.read_text().split()[0] if status.exists() else 'ERROR'
    if (text == 'PASS') != (result.returncode == 0):
        return 'ERROR'
    return text


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--fixture', required=True)
    p.add_argument('--work', required=True)
    p.add_argument('--timeout', type=int, default=600)
    p.add_argument('--only', default='')
    p.add_argument('--jobs', type=int, default=3)
    p.add_argument('definitions', nargs='+')
    args = p.parse_args()
    root = Path(args.work)
    root.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='run-', dir=root))
    seen, tasks = {}, []
    for k, definition in enumerate(args.definitions):
        out = work / f'adapters{k}'
        result = subprocess.run([args.fixture, definition, out], capture_output=True, text=True,
                                timeout=300)
        assert result.returncode == 0, (definition, result.stderr)
        for adapter in json.loads((out / 'adapters.json').read_text()):
            rtl = (out / f'{adapter["name"]}.v').read_text()
            digest = hashlib.sha256(rtl.encode()).hexdigest()[:12]
            if digest in seen or not adapter['name'].startswith(args.only):
                continue
            seen[digest] = adapter['name']
            for mode in modes(adapter):
                folder = work / f'{adapter["name"]}-{digest}-{mode}'
                tasks.append((folder, rtl, harness(adapter, mode),
                              'FAIL' if mode == 'control' else 'PASS'))

    def one(task):
        folder, rtl, text, expected = task
        status = prove(folder, rtl, text, args.timeout)
        print(f'{folder.name} {status}', flush=True)
        return None if status == expected else f'{folder.name}: {status}, expected {expected}'

    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        failures = [f for f in pool.map(one, tasks) if f]
    done = len(tasks)
    assert seen, 'No adapter found'
    if failures:
        print('FAILED\n' + '\n'.join(failures))
        return 1
    print(f'PASS {len(seen)} adapters, {done} tasks')
    return 0


if __name__ == '__main__':
    sys.exit(main())
