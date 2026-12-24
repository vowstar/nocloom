"""Prove that a source mixing atomics with reads never waits for itself at its request merger.

An atomic with read data takes a read slot first and passes the request merger later. The merger
can hold its grant for a read that still waits for a slot. If atomics in front of the merger held
every read slot, the read would wait for them and they would wait for the merger. The checks hold
in every reachable state of one generated network, for any traffic that the model below allows:

  no_cycle   While the merger holds its grant for a read without a packet, some read slot is free or
             belongs to a request that already passed the merger. The target answers that request,
             so its slot frees.
  slot_order The last free slot then goes to that read, not to an atomic.

The source model sends reads, writes and atomics with one beat, holds each request until its
handshake and gives every open atomic an ID of its own. The target model answers only what it took,
at any time. Covers show that the interesting states occur.

Two controls change the generated network and must fail a check. `order` hides from the engine that
the merger waits. `ask` lets a read behind an atomic ask the merger to wait. It is for one slot:
with more slots, the first of the atomics that hold them all already has the grant.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True

from formal_engine import Job, abc_path, sat_path
from sim_engine import generated_rtl

# name: requests in flight, packets pipe
NETWORKS = {'single': (1, None), 'single_full': (1, 'full'), 'two_forward': (2, 'forward'),
            'two_backward': (2, 'backward'), 'three_full': (3, 'full')}
COVERS = ('read_waits', 'atomic_beside_wait', 'atomic_taken')
CHECKS = ('no_cycle', 'slot_order')
CONTROLS = ('ask', 'order')
DEPTH, CONTROL_DEPTH = 40, 24
KEY = 'source/cpu/'
ENGINE = 'fold; strash; dc2; scorr -F 8; dc2; scorr -F 8; dc2; pdr -nct'


def config(slots, packets):
    source = {'name': 'cpu', 'clock_domain': 'main', 'protocol': 'axi5', 'data_width': 32,
              'id_width': 2, 'len_width': 1, 'max_outstanding': slots, 'axi5': {'atomic': True}}
    if packets:
        source['pipes'] = {'packets': {'slice': packets}}
    other = {'name': 'dma', 'clock_domain': 'main', 'protocol': 'axi4', 'data_width': 32,
             'id_width': 0, 'len_width': 1, 'max_outstanding': 1}
    return {
        'schema_version': 10, 'name': 'atomic_read', 'address_width': 32, 'clock_gating': False,
        'reset_ports': [{'name': 'reset_n'}],
        'clock_domains': [{'name': 'main', 'clock_port': 'clk', 'reset_port': 'reset_n'}],
        'initiators': [source, other],
        'targets': [{'name': 'mem', 'clock_domain': 'main', 'protocol': 'axi5', 'data_width': 32,
                     'len_width': 8, 'attributes': 'amba', 'max_outstanding': 2,
                     'atomic': 'target', 'mappings': [{'base': '0x1000', 'size': '0x1000'}]}],
        'connectivity': 'all', 'output': {'backend': 'verilog', 'language': 'verilog_2001'}}


def signals(manifest):
    """The wire of the generated network behind each internal name."""
    found = json.loads(manifest.read_text())
    names = {name: f'nl_internal_v{index}' for name, index in found['signals'].items()}
    # The merger names its packet fields by number, in the order of the request link. The lowest
    # bit of the atomic field marks an atomic with read data.
    link = next(c for c in found['channels'] if c['name'].startswith('link/req/cpu'))
    field = [f['name'] for f in link['fields']].index('atomic')
    names[KEY + 'returns_read'] = names[KEY + f'request.pool_in0.data.{field}'] + '[0]'
    return names


def checks(names, slots):
    """The property text, placed inside the generated network."""
    def at(name):
        return names[KEY + name]
    if slots == 1:
        # The engine state is the slot. A read that has it keeps it after its packet left.
        busy = [f"({at('rr.state')} != 0)"]
        idle = "1'b1"
    else:
        busy = [at(f'rr.s{k}.valid') for k in range(slots)]
        idle = f"({at('rr.state')} == 0)"
    # Candidate 0 of the merger is the read. It holds for a read without a slot while no read
    # packet is there and the engine starts none.
    return f"""
// Atomics that hold a read slot and have not passed the merger yet.
reg [2:0] nl_check_before = 0;
wire nl_check_pass = {at('request.pool_in0.valid')} && {at('request.pool_in0.ready')}
                     && {at('request.pool_in0.last')} && {at('returns_read')};
always @(posedge clk) if (!reset_n) nl_check_before <= 0;
  else nl_check_before <= nl_check_before + {at('wr.pair_alloc')} - nl_check_pass;
wire [2:0] nl_check_taken = {' + '.join(f"{{2'b0, {b}}}" for b in busy)};
wire nl_check_wait = {at('request.held')} && {at('request.owner')} == 0
                     && !{at('request.pool_in1.valid')} && {idle};
always @* if (reset_n) begin
  no_cycle: assert (!nl_check_wait || nl_check_before != {slots});
  slot_order: assert (!(nl_check_wait && nl_check_taken == {slots - 1} && {at('wr.pair_alloc')}));
  read_waits: cover (nl_check_wait);
{'' if slots == 1 else '  atomic_beside_wait: cover (nl_check_wait && nl_check_before != 0);'}
  atomic_taken: cover (nl_check_pass);
end
"""


TOP = """`default_nettype none
module atomic_read_top(input wire clk);
reg reset_n = 0;
always @(posedge clk) reset_n <= 1;
@DECLS@
@MODULE@ dut(
@PORTS@);

// Source. A request stays until its handshake. ID 0 serves reads and writes, and an atomic takes
// an ID from 1 to 3 that no open atomic has.
(* anyseq *) wire want_ar, want_aw, want_atomic, want_r, want_b;
(* anyseq *) wire [1:0] want_id;
reg ar = 0, aw = 0, w = 0, atomic = 0;
reg [1:0] aw_id = 0;
reg [3:0] owe_b = 0, owe_r = 0;
wire [1:0] sb = nl_i_cpu_bid, sr = nl_i_cpu_rid;
wire b_done = nl_i_cpu_bvalid && nl_i_cpu_bready, r_done = nl_i_cpu_rvalid && nl_i_cpu_rready;
wire start = reset_n && !aw && !w && want_aw;
always @* if (want_atomic) assume (want_id != 0 && !owe_b[want_id] && !owe_r[want_id]);
always @(posedge clk) if (!reset_n) begin ar <= 0; aw <= 0; w <= 0; owe_b <= 0; owe_r <= 0; end
  else begin
    ar <= ar ? !nl_i_cpu_arready : want_ar;
    if (start) begin
      aw <= 1; w <= 1; atomic <= want_atomic; aw_id <= want_atomic ? want_id : 0;
    end else begin
      if (nl_i_cpu_awready) aw <= 0;
      if (nl_i_cpu_wready) w <= 0;
    end
    if (b_done) owe_b[sb] <= 0;
    if (r_done) owe_r[sr] <= 0;
    if (start && want_atomic) begin owe_b[want_id] <= 1; owe_r[want_id] <= 1; end
  end
assign nl_i_cpu_arvalid = ar;
assign nl_i_cpu_arid = 0;
assign nl_i_cpu_awvalid = aw;
assign nl_i_cpu_awid = aw_id;
assign nl_i_cpu_awatop = atomic ? 6'h20 : 6'h00;
assign nl_i_cpu_wvalid = w;
assign nl_i_cpu_rready = want_r;
assign nl_i_cpu_bready = want_b;

// Another source writes two beats at a time. It can pause between them and so stop the shared
// request path for as long as it likes.
(* anyseq *) wire want_other, want_beat;
reg other_aw = 0, other_w = 0, other_last = 0;
always @(posedge clk) if (!reset_n) begin other_aw <= 0; other_w <= 0; other_last <= 0; end
  else begin
    other_aw <= other_aw ? !nl_i_dma_awready : want_other;
    if (!other_w || nl_i_dma_wready) other_w <= want_beat;
    if (other_w && nl_i_dma_wready) other_last <= !other_last;
  end
assign nl_i_dma_awvalid = other_aw;
assign nl_i_dma_awlen = 1;
assign nl_i_dma_wvalid = other_w;
assign nl_i_dma_wlast = other_last;
assign nl_i_dma_bready = 1;

// Target. It answers what it took, in order, at any time.
(* anyseq *) wire take_ar, take_aw, take_w, give_b, give_r;
reg [@TID@:0] b_id[0:3], r_id[0:3];
reg [2:0] b_in = 0, b_out = 0, w_in = 0, r_in = 0, r_out = 0;
reg give_b_q = 0, give_r_q = 0;
wire aw_take = nl_t_mem_awvalid && nl_t_mem_awready, ar_take = nl_t_mem_arvalid && nl_t_mem_arready;
wire two = aw_take && nl_t_mem_awatop[5];
always @(posedge clk) if (!reset_n) begin
    b_in <= 0; b_out <= 0; w_in <= 0; r_in <= 0; r_out <= 0; give_b_q <= 0; give_r_q <= 0;
  end else begin
    if (aw_take) begin b_id[b_in[1:0]] <= nl_t_mem_awid; b_in <= b_in + 1; end
    if (nl_t_mem_wvalid && nl_t_mem_wready && nl_t_mem_wlast) w_in <= w_in + 1;
    if (two) r_id[r_in[1:0]] <= nl_t_mem_awid;
    else if (ar_take) r_id[r_in[1:0]] <= nl_t_mem_arid;
    r_in <= r_in + (two || ar_take);
    b_out <= b_out + (nl_t_mem_bvalid && nl_t_mem_bready);
    r_out <= r_out + (nl_t_mem_rvalid && nl_t_mem_rready);
    give_b_q <= nl_t_mem_bvalid && !nl_t_mem_bready;
    give_r_q <= nl_t_mem_rvalid && !nl_t_mem_rready;
  end
wire b_room = b_in - b_out < 4, r_room = r_in - r_out < 4;
assign nl_t_mem_awready = take_aw && b_room && r_room;
// One request with read data enters the R queue in a cycle.
assign nl_t_mem_arready = take_ar && r_room && !nl_t_mem_awvalid;
assign nl_t_mem_wready = take_w && w_in - b_out < 4;
assign nl_t_mem_bvalid = (give_b || give_b_q) && b_out != b_in && b_out != w_in;
assign nl_t_mem_bid = b_id[b_out[1:0]];
assign nl_t_mem_rvalid = (give_r || give_r_q) && r_out != r_in;
assign nl_t_mem_rid = r_id[r_out[1:0]];
endmodule
`default_nettype wire
"""
FIXED = {'awsize': 2, 'arsize': 2, 'awburst': 1, 'arburst': 1, 'awcache': 2, 'arcache': 2,
         'wstrb': 15, 'wlast': 1, 'rlast': 1, 'awaddr': 0x1100, 'araddr': 0x1200}
DRIVEN = {'dma': {'awvalid', 'awlen', 'wvalid', 'wlast', 'bready'},
          'cpu': {'arvalid', 'arid', 'awvalid', 'awid', 'awatop', 'wvalid', 'rready', 'bready'},
          'mem': {'arready', 'awready', 'wready', 'bvalid', 'bid', 'rvalid', 'rid'}}


def top(mapping):
    decls, ports, tid = [], [], 0
    for port in mapping['ports']:
        name, width = port['name'], port['width']
        ports.append(f' .{name}({name})')
        if name in ('clk', 'reset_n'):
            continue
        tid = width - 1 if name == 'nl_t_mem_awid' else tid
        _, _, face, signal = name.split('_', 3)
        fixed = port['direction'] == 'input' and signal not in DRIVEN[face]
        value = f" = {width}'d{FIXED.get(signal, 0)}" if fixed else ''
        decls.append(f'wire [{width - 1}:0] {name}{value};')
    text = TOP
    for key, item in (('DECLS', '\n'.join(decls)), ('PORTS', ',\n'.join(ports)),
                      ('MODULE', mapping['module']), ('TID', tid)):
        text = text.replace(f'@{key}@', str(item))
    return text


def broken(rtl, names, control):
    """The network with one part of the slot rule removed."""
    wire = names[KEY + {'ask': 'rr.may_wait', 'order': 'rr.chosen'}[control]]
    if control == 'ask':
        text, count = re.subn(rf'(?m)^(\s*(?:assign |wire (?:\[0:0\] )?){wire}\s*=)[^;]*;',
                              r"\1 1'b1;", rtl)
    else:
        text, count = re.subn(rf"(?m)^(\s*{wire}\s*<=)[^;]*;", r"\1 1'b0;", rtl)
    assert count, ('the control finds no place in the network', control, wire)
    return text


def solve(folder, mode, engine, limit, depth=DEPTH):
    path = folder / f'{mode}.sby'
    script = ('read_verilog -sv -formal network.sv\nread_verilog -sv -formal top.sv\n'
              'prep -top atomic_read_top\nflatten\nsetundef -anyseq\nopt_clean')
    path.write_text(f'[options]\nmode {mode}\ndepth {depth}\ntimeout {limit}\n\n'
                    f'[script]\n{script}\n')
    return Job(path, engine, limit).solve()


def check(cli, work, name, control, limit):
    slots, packets = NETWORKS[name]
    folder = Path(tempfile.mkdtemp(prefix=f'{name}.{control or "prove"}.', dir=work))
    (folder / 'config.yaml').write_text(json.dumps(config(slots, packets), indent=1) + '\n')
    gen = folder / 'gen'
    subprocess.run([cli, 'generate', str(folder / 'config.yaml'), '--verify-manifest', '--out-dir',
                    str(gen)], check=True, timeout=120, stdout=subprocess.DEVNULL)
    module = 'nocloom_atomic_read'
    mapping = json.loads((gen / f'{module}.map.json').read_text())
    names = signals(gen / f'{module}.verify_manifest.json')
    rtl = generated_rtl(gen / f'{module}.v')
    if control:
        rtl = broken(rtl, names, control)
    begin = rtl.index(f'module {mapping["module"]}')
    end = rtl.index('endmodule', begin)
    (folder / 'network.sv').write_text(rtl[:end] + checks(names, slots) + rtl[end:])
    (folder / 'top.sv').write_text(top(mapping))
    if control:
        job = solve(folder, 'bmc', 'fold; strash; bmc3', limit, CONTROL_DEPTH)
        failed = {n.rsplit('.', 1)[-1] for n in job.failed}
        print(name, control, job.status, sorted(failed), f'{job.seconds:.1f}s', flush=True)
        return bool(failed & set(CHECKS))
    proof = solve(folder, 'prove', ENGINE, limit)
    print(name, 'prove', proof.status, f'{proof.seconds:.1f}s', flush=True)
    cover = solve(folder, 'cover', 'cadical', limit)
    reached = {n.rsplit('.', 1)[-1] for n in cover.hits}
    print(name, 'cover', sorted(reached), f'{cover.seconds:.1f}s', flush=True)
    # With one slot an atomic in front of the merger holds the slot of the read.
    wanted = set(COVERS) - ({'atomic_beside_wait'} if slots == 1 else set())
    return proof.status == 'PASS' and reached == wanted


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--cli', required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--network', choices=NETWORKS, nargs='*', default=list(NETWORKS))
    parser.add_argument('--jobs', type=int, default=2)
    parser.add_argument('--limit', type=int, default=200, help='seconds per solver run')
    args = parser.parse_args()
    abc_path()
    sat_path()
    args.work.mkdir(parents=True, exist_ok=True)
    jobs = [(name, control) for name in args.network for control in (None, *CONTROLS)
            if control != 'ask' or NETWORKS[name][0] == 1]
    with ThreadPoolExecutor(args.jobs) as pool:
        results = list(pool.map(
            lambda job: check(args.cli, args.work.resolve(), *job, args.limit), jobs))
    bad = [job for job, good in zip(jobs, results) if not good]
    assert not bad, bad
    print('CHECK_PASS atomic_read_progress_formal')


if __name__ == '__main__':
    main()
