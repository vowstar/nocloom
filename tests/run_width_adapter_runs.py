#!/usr/bin/env python3
"""Round-trip request runs through one width adapter hop, with three fault controls.

The generator lowers every width adapter with a burst profile, so its fragments
are runs (src/core/width_adapter.hpp, request runs). This test drives INCR
packets of 4-byte beats as wide runs through the serializer and the
deserializer back to back. A model of the two run rules gives every expected
narrow run and every expected wide run:

- the serializer sends a run over both halves as two runs and any other run as
  one;
- the deserializer joins a run that ends at the half boundary, and is not its
  packet's last, with the run that follows.

Lanes outside a run carry nonzero filler at the wide input. The checks compare
the lanes of each run and need zero in the half that a wide output run does not
use. The wide output stalls on a fixed pseudo-random pattern, and a stalled
payload must stay stable.
"""

import argparse
import json
from pathlib import Path
import subprocess
import sys

sys.dont_write_bytecode = True
from cross_hardware_sim import simulate

LANE = 4
CONTROL = ('write', 'protection', 'length', 'size', 'burst', 'cache', 'id')


class Draw:
    """A fixed linear congruential sequence: the stimulus is the same on every run."""

    def __init__(self, seed):
        self.state = seed

    def below(self, limit):
        self.state = (self.state * 1103515245 + 12345) % (1 << 31)
        return (self.state >> 8) % limit


def packet_runs(wide, narrow, draw, packets):
    """Wide runs of the packets; the first two packets are the fault controls' anchors."""
    runs = []
    for p in range(packets):
        if p == 0:
            # One run over the whole word, its packet's last: the first narrow run must not be.
            start, beats, splits = 0x1000, wide // LANE, 'none'
        elif p == 1:
            # Two runs that meet at the half boundary with different error flags.
            start, beats, splits = 0x2000, wide // LANE, 'half'
        else:
            start = 0x1000 * (p + 1) + LANE * draw.below(wide // LANE)
            beats = 1 + draw.below(2 * wide // LANE + 3)
            splits = ('none', 'half', 'beat')[draw.below(3)]
        control = dict(write=1, protection=p % 8, length=beats - 1, size=2, burst=1,
                       cache=(3 * p) % 16, id=p % 16)
        pieces, at, end = [], start, start + beats * LANE
        while at < end:
            word_end = min(end, (at // wide + 1) * wide)
            cuts = [word_end]
            half = at // wide * wide + narrow
            if splits == 'half' and at < half < word_end:
                cuts = [half, word_end]
            elif splits == 'beat' and word_end - at > LANE:
                cuts = [at + LANE * (1 + draw.below((word_end - at) // LANE - 1)), word_end]
            for cut in cuts:
                pieces.append((at, cut))
                at = cut
        for k, (low, high) in enumerate(pieces):
            index = len(runs)
            error = k % 2 if p == 1 else int(draw.below(4) == 0)
            lanes = {lane: (0xD0000000 | index << 8 | lane, (index + lane) % 15 + 1)
                     for lane in range(low % wide // LANE, (high - 1) % wide // LANE + 1)}
            runs.append(dict(control, address=low, reach=(high - 1) % wide, first=int(k == 0),
                             last=int(k == len(pieces) - 1), error=error, lanes=lanes))
    return runs


def serialized(run, wide, narrow):
    """The narrow runs of one wide run: its low part, then its part from the half boundary."""
    offset, slots = run['address'] % wide, narrow // LANE
    low = {lane: v for lane, v in run['lanes'].items() if lane < slots}
    high = {lane - slots: v for lane, v in run['lanes'].items() if lane >= slots}
    if offset < narrow <= run['reach']:
        return [dict(run, reach=narrow - 1, last=0, lanes=low),
                dict(run, address=run['address'] - offset + narrow, reach=run['reach'] - narrow,
                     first=0, lanes=high)]
    return [dict(run, reach=run['reach'] % narrow, lanes=high if offset >= narrow else low)]


def deserialized(narrow_runs, wide, narrow):
    """The wide runs of a narrow run sequence. A lane value None must be zero."""
    out, held, slots = [], None, narrow // LANE
    for run in narrow_runs:
        in_low = run['address'] % wide < narrow
        if held is None and in_low and run['reach'] == narrow - 1 and not run['last']:
            held = run
            continue
        if held is not None:
            lanes = dict(held['lanes'])
            lanes.update({lane + slots: v for lane, v in run['lanes'].items()})
            out.append(dict(held, reach=narrow + run['reach'], last=run['last'],
                            error=held['error'] | run['error'], lanes=lanes))
            held = None
            continue
        shift = 0 if in_low else slots
        lanes = {lane + shift: v for lane, v in run['lanes'].items()}
        lanes.update({lane: None for lane in range(slots - shift, 2 * slots - shift)})
        out.append(dict(run, reach=run['reach'] + (0 if in_low else narrow), lanes=lanes))
    assert held is None
    return out


def extent(run, word):
    """A request run carries its reach as the difference from its first beat's last byte."""
    return run['reach'] ^ ((run['address'] | (LANE - 1)) % word)


def bits(word):
    return (word - 1).bit_length()


def load_case(index, run, wide):
    lanes = wide // LANE
    lines = [f"    {index}: begin",
             f"      w_address=32'h{run['address']:08X}; w_extent={extent(run, wide)};"
             f" w_ends={int(run['reach'] == wide - 1)};"
             f" w_wrap_end=0; w_first={run['first']}; w_last={run['last']};"
             f" w_error={run['error']};"]
    lines.append('      ' + ' '.join(f"w_{name}={run[name]};" for name in CONTROL))
    for lane in range(lanes):
        # Filler on a lane outside the run: no checked lane may take its value.
        data, be = run['lanes'].get(lane, (0xBAD00000 | index << 8 | lane, 0xF))
        lines.append(f"      w_data{lane}=32'h{data:08X}; w_be{lane}=4'h{be:X};")
    lines.append('    end')
    return lines


def check_case(index, run, word, side):
    lines = [f"    {index}: begin",
             f"      if({side}_first!=={run['first']} || {side}_last!=={run['last']})"
             ' fail("ADAPTER.PACKET_BOUNDARY");',
             f"      if({side}_error!=={run['error']}) fail(\"ADAPTER.ERR_MERGE\");",
             f"      if({side}_address!==32'h{run['address']:08X} || {side}_extent!=={extent(run, word)}"
             f" || {side}_ends!=={int(run['reach'] == word - 1)} || {side}_wrap_end!==0)"
             ' fail("ADAPTER.CONTROL_FIELD");',
             '      if(' + ' || '.join(f"{side}_{name}!=={run[name]}" for name in CONTROL) +
             ') fail("ADAPTER.CONTROL_FIELD");']
    for lane, value in sorted(run['lanes'].items()):
        data, be = value or (0, 0)
        lines.append(f"      if({side}_data{lane}!==32'h{data:08X} || {side}_be{lane}!==4'h{be:X})"
                     ' fail("ADAPTER.BYTE_CONSERVATION");')
    lines.append('    end')
    return lines


def face(prefix, word, kind):
    names = [('valid', 1), ('first', 1), ('last', 1), ('error', 1), ('address', 32), ('write', 1),
             ('protection', 3), ('length', 8), ('size', 3), ('burst', 2), ('cache', 4), ('id', 4),
             ('extent', bits(word)), ('ends', 1), ('wrap_end', 1)]
    for lane in range(word // LANE):
        names += [(f'data{lane}', 32), (f'be{lane}', 4)]
    return [f"{kind} {'' if width == 1 else f'[{width - 1}:0] '}{prefix}_{name};"
            for name, width in names], [name for name, _ in names]


def write_bench(work, wide, narrow, seed=20):
    stimulus = packet_runs(wide, narrow, Draw(seed), 24)
    narrow_runs = [part for run in stimulus for part in serialized(run, wide, narrow)]
    wide_runs = deserialized(narrow_runs, wide, narrow)
    wide_decl, wide_names = face('w', wide, 'reg')
    narrow_decl, narrow_names = face('n', narrow, 'wire')
    out_decl, out_names = face('o', wide, 'wire')
    payload = lambda prefix, names: '{' + ', '.join(f'{prefix}_{n}' for n in names[1:]) + '}'
    ports = lambda module_side, prefix, names: ', '.join(
        f'.nl_{module_side}_{n}({prefix}_{n})' for n in names)
    text = f"""`timescale 1ns/1ps
module tb;
reg clk=0, reset_n=0;
always #5 clk=~clk;
{chr(10).join(wide_decl)}
{chr(10).join(narrow_decl)}
{chr(10).join(out_decl)}
wire w_ready, n_ready;
reg [15:0] chance=16'hACE1;
// The wide output stalls on a fixed sequence, and with it the narrow link and the wide input.
wire o_ready = chance[1] | chance[6];
nocloom_request_serializer_{wide}x{narrow} ser(.nl_clk(clk), .nl_reset_n(reset_n),
  {ports('wide', 'w', wide_names)}, .nl_wide_ready(w_ready),
  {ports('narrow', 'n', narrow_names)}, .nl_narrow_ready(n_ready));
nocloom_request_deserializer_{wide}x{narrow} des(.nl_clk(clk), .nl_reset_n(reset_n),
  {ports('narrow', 'n', narrow_names)}, .nl_narrow_ready(n_ready),
  {ports('wide', 'o', out_names)}, .nl_wide_ready(o_ready));
integer sent=0, loaded=-1, narrow_seen=0, wide_seen=0, idle=0;
reg n_held=0, o_held=0;
reg [{sum(w for w in [1, 1, 1, 32, 1, 3, 8, 3, 2, 4, 4, bits(narrow), 1, 1]) + 36 * (narrow // LANE) - 1}:0] n_was=0;
reg [{sum(w for w in [1, 1, 1, 32, 1, 3, 8, 3, 2, 4, 4, bits(wide), 1, 1]) + 36 * (wide // LANE) - 1}:0] o_was=0;
task fail(input string name);
  $display("ASSERT_FAIL:%s",name); $fatal(1);
endtask
task load(input integer index);
  case (index)
{chr(10).join(line for i, run in enumerate(stimulus) for line in load_case(i, run, wide))}
    default: fail("ADAPTER.BENCH");
  endcase
endtask
task check_narrow(input integer index);
  case (index)
{chr(10).join(line for i, run in enumerate(narrow_runs) for line in check_case(i, run, narrow, 'n'))}
    default: fail("ADAPTER.PACKET_BOUNDARY");
  endcase
endtask
task check_wide(input integer index);
  case (index)
{chr(10).join(line for i, run in enumerate(wide_runs) for line in check_case(i, run, wide, 'o'))}
    default: fail("ADAPTER.PACKET_BOUNDARY");
  endcase
endtask
always @(posedge clk) if (reset_n) begin
  // A payload that waited keeps its value until it is taken.
  if (n_held && (!n_valid || {payload('n', narrow_names)}!==n_was)) fail("ADAPTER.HOLD");
  if (o_held && (!o_valid || {payload('o', out_names)}!==o_was)) fail("ADAPTER.HOLD");
  n_held = n_valid && !n_ready;
  n_was = {payload('n', narrow_names)};
  o_held = o_valid && !o_ready;
  o_was = {payload('o', out_names)};
  if (w_valid && w_ready) sent = sent + 1;
  if (n_valid && n_ready) begin
    check_narrow(narrow_seen);
    narrow_seen = narrow_seen + 1;
  end
  if (o_valid && o_ready) begin
    check_wide(wide_seen);
    wide_seen = wide_seen + 1;
  end
end
always @(negedge clk) begin
  chance = {{chance[14:0], chance[15] ^ chance[13] ^ chance[12] ^ chance[10]}};
  // A run stays offered until it is taken. A new run starts only on some cycles.
  if (reset_n && sent < {len(stimulus)} && (loaded == sent || chance[2] || chance[9])) begin
    load(sent);
    loaded = sent;
    w_valid = 1;
  end else
    w_valid = 0;
end
initial begin
  w_valid = 0;
  load(0);
  repeat (4) @(negedge clk);
  reset_n = 1;
  while (sent < {len(stimulus)} || narrow_seen < {len(narrow_runs)} || wide_seen < {len(wide_runs)}) begin
    @(negedge clk);
    idle = idle + 1;
    if (idle > {40 * len(narrow_runs) + 400}) fail("ADAPTER.PROGRESS");
  end
  repeat (8) @(negedge clk);
  if (n_valid || o_valid || narrow_seen != {len(narrow_runs)} || wide_seen != {len(wide_runs)})
    fail("ADAPTER.PACKET_BOUNDARY");
  $display("WIDTH_ADAPTER_PASS runs=%0d narrow=%0d wide=%0d", sent, narrow_seen, wide_seen);
  $finish;
end
endmodule
"""
    (Path(work) / 'tb.sv').write_text(text)
    return len(stimulus), len(narrow_runs), len(wide_runs)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--fixture', required=True)
    p.add_argument('--work', required=True)
    p.add_argument('--wide', type=int, required=True)
    p.add_argument('--narrow', type=int, required=True)
    args = p.parse_args()
    root = Path(args.work).resolve()
    rows = []
    for fault, assertion in [('', None), ('premature_last', 'ADAPTER.PACKET_BOUNDARY'),
                             ('lane_shift', 'ADAPTER.BYTE_CONSERVATION'),
                             ('drop_err', 'ADAPTER.ERR_MERGE')]:
        work = root / (fault or 'baseline')
        work.mkdir(parents=True, exist_ok=True)
        command = [str(Path(args.fixture).resolve()), str(work), str(args.wide),
                   str(args.narrow), 'runs'] + ([fault] if fault else [])
        subprocess.run(command, check=True, timeout=60)
        (work / 'network.v').write_bytes((work / 'adapter.v').read_bytes())
        sent, narrow, wide = write_bench(work, args.wide, args.narrow)
        rc = simulate(work, root / 'compiled')
        log = (work / 'simulation.log').read_text()
        if assertion:
            if f'ASSERT_FAIL:{assertion}' not in log.splitlines() or 'WIDTH_ADAPTER_PASS' in log:
                raise RuntimeError(f'Designated checker was not triggered: {work}')
        elif (rc or f'WIDTH_ADAPTER_PASS runs={sent} narrow={narrow} wide={wide}' not in log
              or 'ASSERT_FAIL:' in log):
            raise RuntimeError(f'Baseline did not complete: {work}')
        rows.append({'case': fault or 'baseline', 'status': 'CAUGHT' if assertion else 'PASS',
                     'simulation_exit': rc, 'expected_fail': assertion})
    (root / 'results.json').write_text(json.dumps(rows, indent=2) + '\n')


if __name__ == '__main__':
    main()
