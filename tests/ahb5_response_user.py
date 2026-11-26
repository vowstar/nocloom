"""Check AHB5 response user through AHB5 and APB5 transfers."""

import argparse
import tempfile
from pathlib import Path

from ahb5_domain import generate, harness, topology
from cross_hardware_sim import simulate

HPORT = 'nl_i_cpu_hbuser'
DATA = 'cafe1ab5'


def definition(mode):
    clocked = mode == 'clocked'
    initiators = [
        {'name': 'cpu', 'protocol': 'ahb5', 'data_width': 64 if clocked else 32,
         'clock_domain': 'main', 'response_user_width': 16, 'ahb5': {'hprot_width': 7}},
        {'name': 'periph', 'protocol': 'apb5', 'data_width': 32, 'clock_domain': 'main',
         'response_user_width': 4},
    ]
    targets = [
        {'name': n, 'protocol': proto, 'data_width': 32, 'attributes': 'amba',
         'clock_domain': 'slow' if clocked else 'main',
         'mappings': [{'base': hex(base), 'size': '0x1000'}]}
        for n, proto, base in [('ram', 'ahb5', 0x1000), ('bridge', 'apb5', 0x2000),
                               ('plain', 'ahb_lite', 0x3000)]
    ]
    for target in targets[:2]:
        target['response_user_width'] = 12 if target['name'] == 'ram' else 4
    cfg = {
        'schema_version': 10, 'name': 'ahb5_response_user', 'address_width': 32,
        'clock_gating': False, 'reset_ports': [{'name': 'reset_n'}],
        'clock_domains': [{'name': d, 'clock_port': 'clk_' + d, 'reset_port': 'reset_n'}
                          for d in (['main', 'slow'] if clocked else ['main'])],
        'initiators': initiators, 'targets': targets, 'connectivity': 'all',
        'transport': {'data_width': 32, 'response_user_bits': 0 if mode == 'zero' else 8},
        'output': {'backend': 'verilog', 'language': 'verilog_2001'},
    }
    if mode == 'wrap':
        # A 32-bit initiator reads a 64-bit target through the merge of narrow beats.
        cfg['initiators'] = initiators[:1]
        cfg['targets'] = [dict(targets[0], data_width=64)]
    if mode == 'pipeline':
        cfg['initiators'] = [
            {'name': 'stream', 'protocol': 'axi4', 'clock_domain': 'main', 'data_width': 32,
             'id_width': 2, 'len_width': 4, 'max_outstanding': 4, 'response_user_width': 8}]
        cfg['targets'] = targets[:1]
    if clocked:
        cfg['topology'] = topology([i['name'] for i in initiators], [t['name'] for t in targets])
        # Four adjacent windows split the burst at a different address on each source beat.
        targets[0]['mappings'] = [
            {'base': hex(0x1000 + address), 'size': hex(size), 'local_address': hex(address)}
            for address, size in [(0, 0x80), (0x80, 8), (0x88, 8), (0x90, 8), (0x98, 8),
                                  (0x100, 0x100), (0xf00, 0x100)]]
    return cfg


def ahb_target(name, clock, with_user, waits=2, value='user_value', words=1):
    p = f'nl_t_{name}_'
    user = f"""assign {p}hbuser = {name}_data && {p}hreadyout && !{p}hresp
  ? {value}({name}_addr, {name}_write) : 12'hf7e;""" if with_user else ''
    return f"""
reg {name}_data = 0, {name}_write = 0, {name}_error_cycle = 0;
reg [31:0] {name}_addr = 0;
reg [1:0] {name}_wait = 0;
wire {name}_error = {name}_addr >= 'hf00;
integer {name}_accesses = 0;
assign {p}hrdata = {{{words}{{32'h{DATA}}}}};
assign {p}hreadyout = !{name}_data || ({name}_wait == 0 && (!{name}_error || {name}_error_cycle));
assign {p}hresp = {name}_data && {name}_wait == 0 && {name}_error;
{user}
always @(posedge {clock}) if (reset_n) begin
  if ({name}_data && {p}hreadyout) begin
    {name}_accesses = {name}_accesses + 1;
    if ({name}_write) check({p}hwdata == 32'h{DATA}, "AHB_WRITE_DATA");
  end
  if ({p}hready) begin
    {name}_data <= {p}hsel && {p}htrans[1];
    {name}_addr <= {p}haddr;
    {name}_write <= {p}hwrite;
    {name}_wait <= {waits};
    {name}_error_cycle <= 0;
  end else if ({name}_data)
    if ({name}_wait != 0) {name}_wait <= {name}_wait - 1;
    else {name}_error_cycle <= 1;
end
"""


def apb_target(clock):
    return f"""
reg access_wait = 0;
integer bridge_accesses = 0;
assign nl_t_bridge_pready = access_wait;
assign nl_t_bridge_pbuser = access_wait ? 4'hd : 4'h6;
assign nl_t_bridge_pslverr = nl_t_bridge_paddr >= 'hf00;
assign nl_t_bridge_prdata = 32'h{DATA};
always @(posedge {clock}) if (reset_n) begin
  access_wait <= nl_t_bridge_psel && nl_t_bridge_penable && !access_wait;
  if (nl_t_bridge_psel && nl_t_bridge_penable && access_wait) begin
    if (nl_t_bridge_pwrite)
      check(nl_t_bridge_pwdata == 32'h{DATA} && nl_t_bridge_pstrb == 4'hf, "APB_WRITE_DATA");
    bridge_accesses = bridge_accesses + 1;
  end
end
"""


def source_tasks():
    return f"""
assign nl_i_cpu_hready = nl_i_cpu_hreadyout;
reg undefined_incr = 0;
task automatic ahb(input bit wr, input [31:0] addr, input [6:0] prot, input [2:0] size,
    input integer beats, input bit err, input [15:0] want0, want1, want2, want3);
  integer cycle_count, dp, next_addr, launched;
  reg [15:0] expected_user [0:3];
  reg error_wait;
  expected_user[0] = want0; expected_user[1] = want1;
  expected_user[2] = want2; expected_user[3] = want3;
  @(negedge clk_main);
  nl_i_cpu_haddr = addr; nl_i_cpu_hsel = 1; nl_i_cpu_htrans = 2;
  nl_i_cpu_hsize = size; nl_i_cpu_hwrite = wr; nl_i_cpu_hprot = prot;
  nl_i_cpu_hburst = undefined_incr ? 1 : beats == 4 ? 3 : 0;
  dp = -1; next_addr = 1; launched = 0; cycle_count = 0; error_wait = 0;
  while (dp < beats) begin
    @(posedge clk_main);
    if (dp >= 0) cycle_count = cycle_count + 1;
    if (nl_i_cpu_hreadyout) begin
      if (dp >= 0) begin
        check(nl_i_cpu_hresp == err && error_wait == err, "AHB_ERROR_TIMING");
        check(nl_i_cpu_hbuser == expected_user[dp],
              $sformatf("HBUSER addr=%h wr=%0d beat=%0d got=%h want=%h",
                  addr, wr, dp, nl_i_cpu_hbuser, expected_user[dp]));
        if (!wr && !err)
          check(nl_i_cpu_hrdata[31:0] == 32'h{DATA} &&
                (size != 3 || nl_i_cpu_hrdata == 64'h{DATA}{DATA}), "AHB_READ_DATA");
        $display("HBUSER_CYCLES %h %0d %0d %0d", addr, wr, dp, cycle_count);
        cycle_count = 0;
        if (dp == beats - 1) dp = beats;
      end
      if (dp < beats) dp = launched;
      @(negedge clk_main);
      nl_i_cpu_hwdata = {{2{{32'h{DATA}}}}};
      if (next_addr < beats) begin
        nl_i_cpu_htrans = 3; nl_i_cpu_haddr = addr + (next_addr << size);
        launched = next_addr; next_addr = next_addr + 1;
      end else begin
        nl_i_cpu_htrans = 0; nl_i_cpu_hsel = 0;
      end
    end else begin
      check(nl_i_cpu_hbuser == 0, "HBUSER_WAIT");
      if (nl_i_cpu_hresp) begin
        check(!error_wait, "AHB_ERROR_LENGTH");
        error_wait = 1;
      end
    end
  end
  @(posedge clk_main);
  check(nl_i_cpu_hbuser == 0, "HBUSER_IDLE");
  repeat (30) @(negedge clk_main);
endtask

task automatic apb(input bit wr, input [31:0] addr, input bit err, input [3:0] user_value_);
  @(negedge clk_main);
  nl_i_periph_psel = 1; nl_i_periph_penable = 0; nl_i_periph_pwrite = wr;
  nl_i_periph_paddr = addr; nl_i_periph_pstrb = wr ? 4'hf : 0;
  nl_i_periph_pwdata = 32'h{DATA};
  @(negedge clk_main); nl_i_periph_penable = 1;
  @(posedge clk_main);
  while (!nl_i_periph_pready) @(posedge clk_main);
  check(nl_i_periph_pslverr == err && nl_i_periph_pbuser == user_value_, "PBUSER_FROM_HBUSER");
  if (!wr && !err) check(nl_i_periph_prdata == 32'h{DATA}, "APB_READ_DATA");
  @(negedge clk_main); nl_i_periph_psel = 0; nl_i_periph_penable = 0;
endtask
"""


def scenario(mode):
    # A 12-bit AHB target response: upper four bits are discarded by transport.
    # Per word the low byte differs, so either the wrong subtransfer or a stale
    # packet value gives a mismatch.
    user_on = mode != 'zero'
    wide = mode == 'clocked'
    calls = []
    for wr in (0, 1):
        delta = 2 if wide else 1
        add = 0x20 if wr else 0
        def user(addr):
            return ((0x51 + (addr - 0x1000) // 4 + add) & 255) if user_on else 0

        single_addr = 0x1020
        # An eight-byte packet holds both physical transfers of a 64-bit beat.
        single = user(single_addr)
        calls.append(f"""
    ahb({wr}, 'h{single_addr:x}, {7 if wr and not wide else 11}, {3 if wide else 2},
        1, 0, 'h{single:x}, 0, 0, 0);
    check(ram_accesses == before_ram + {delta}, "RAM_SINGLE_COUNT");
    before_ram = ram_accesses;""")
        beat_addr = 0x1080
        values = [user(beat_addr + (8 * beat if wide else 0)) for beat in range(4)]
        if wr:
            values = [0, 0, 0, values[-1]]
            # An undefined INCR write is one piece per beat: each beat returns its own value.
            incr_addr = 0x1100
            each = [user(incr_addr + (8 if wide else 4) * beat) for beat in range(4)]
            calls.append(f"""
    undefined_incr = 1;
    ahb(1, 'h{incr_addr:x}, 11, {3 if wide else 2}, 4, 0, {', '.join(map(str, each))});
    undefined_incr = 0;
    check(ram_accesses == before_ram + {4 * delta}, "RAM_INCR_COUNT");
    before_ram = ram_accesses;""")
        calls.append(f"""
    ahb({wr}, 'h{beat_addr:x}, 11, {3 if wide else 2}, 4, 0, {', '.join(map(str, values))});
    check(ram_accesses == before_ram + {4 * delta}, "RAM_BURST_COUNT");
    before_ram = ram_accesses;
    ahb({wr}, 'h1f00, 3, 2, 1, 1, 0, 0, 0, 0);
    check(ram_accesses == before_ram + 1, "RAM_ERROR_COUNT");
    before_ram = ram_accesses;
    ahb({wr}, 'h2010, 3, 2, 1, 0, {13 if user_on else 0}, 0, 0, 0);
    ahb({wr}, 'h2f00, 3, 2, 1, 1, 0, 0, 0, 0);
    ahb({wr}, 'h3010, 3, 2, 1, 0, 0, 0, 0, 0);
    ahb({wr}, 'h4010, 3, 2, 1, 1, 0, 0, 0, 0);
    apb({wr}, 'h1108, 0, {(0x51 + 0x108 // 4 + add) & 15 if user_on else 0});
    apb({wr}, 'h1f04, 1, 0);
    check(ram_accesses == before_ram + 2, "APB_TO_AHB_COUNT");
    before_ram = ram_accesses;""")
    return '\n'.join(calls)


def bench(mode, ports):
    clock = 'clk_slow' if mode == 'clocked' else 'clk_main'
    driven = ['nl_i_cpu_hready', 'nl_t_ram_hbuser']
    driven += [f'nl_t_{name}_{signal}' for name in ('ram', 'plain')
               for signal in ('hrdata', 'hreadyout', 'hresp')]
    driven += ['nl_t_bridge_' + p for p in ('pready', 'pbuser', 'pslverr', 'prdata')]
    body = user_function() + f"""
{ahb_target('ram', clock, True)}
{ahb_target('plain', clock, False)}
{apb_target(clock)}
{source_tasks()}
initial begin
  integer before_ram;
  wait (reset_n);
  repeat (10) @(negedge clk_main);
  before_ram = 0;
  {scenario(mode)}
  check(bridge_accesses == 4 && plain_accesses == 2, "OTHER_TARGET_COUNTS");
  $display("NOCLOOM_PASS AHB5 response user {mode}"); $finish;
end
"""
    return harness('nocloom_ahb5_response_user', ports, body, driven)


def user_function():
    return """
function automatic [11:0] user_value(input [31:0] addr, input bit wr);
  user_value = 12'hb51 + (addr >> 2) + (wr ? 12'h20 : 12'h0);
endfunction
"""


def pipeline_bench(ports):
    driven = ['nl_t_ram_' + p for p in ('hrdata', 'hreadyout', 'hresp', 'hbuser')]
    body = user_function() + ahb_target('ram', 'clk_main', True, waits=0) + f"""
integer accepted = 0, completed = 0;
initial begin
  integer k;
  wait (reset_n);
  repeat (10) @(negedge clk_main);
  for (k = 0; k < 12; k = k + 1) begin
    nl_i_stream_arvalid = 1; nl_i_stream_araddr = 'h1000 + 16 * k;
    nl_i_stream_arlen = k % 2; nl_i_stream_arsize = 2;
    nl_i_stream_arburst = 1; nl_i_stream_arcache = 2;
    @(posedge clk_main);
    while (!nl_i_stream_arready) @(posedge clk_main);
    accepted = accepted + 1;
    @(negedge clk_main);
  end
  nl_i_stream_arvalid = 0;
end
initial begin
  integer beat, k;
  reg [7:0] expected;
  wait (reset_n);
  wait (accepted >= 3);
  @(negedge clk_main); nl_i_stream_rready = 1;
  for (k = 0; k < 12; k = k + 1)
    for (beat = 0; beat <= k % 2; beat = beat + 1) begin
      @(posedge clk_main);
      while (!nl_i_stream_rvalid) @(posedge clk_main);
      expected = 8'h51 + 4 * k;
      check(nl_i_stream_ruser == expected, $sformatf("PIPELINE_HBUSER %0d %0d got=%h want=%h",
          k, beat, nl_i_stream_ruser, expected));
      check(nl_i_stream_rdata == 32'h{DATA} && nl_i_stream_rresp == 0 &&
            nl_i_stream_rlast == (beat == k % 2), "PIPELINE_RESPONSE");
      completed = completed + 1;
    end
  check(completed == 18 && ram_accesses == 18, "PIPELINE_COUNTS");
  $display("NOCLOOM_PASS AHB5 response user pipeline"); $finish;
end
"""
    return harness('nocloom_ahb5_response_user', ports, body, driven)


def wrap_bench(ports):
    # Every target transfer of a 64-byte block answers the same HBUSER, so each beat of a WRAP
    # read, whatever its packets, expects that value; the blocks differ from read to read.
    driven = ['nl_i_cpu_hready'] + ['nl_t_ram_' + p for p in ('hrdata', 'hreadyout', 'hresp', 'hbuser')]
    reads = [(0x1000 + 0x40 * k, start, beats)
             for k, (start, beats) in enumerate((s, b) for b in (4, 8, 16) for s in (4, 12, 0, 8))]
    calls = '\n'.join(f"  wrap('h{base + start:x}, {beats});" for base, start, beats in reads)
    body = """
function automatic [11:0] block_value(input [31:0] addr, input bit wr);
  block_value = 12'h9a3 + (addr >> 6) * 12'h35;
endfunction
""" + ahb_target('ram', 'clk_main', True, value='block_value', words=2) + f"""
assign nl_i_cpu_hready = nl_i_cpu_hreadyout;
task automatic wrap(input [31:0] addr, input integer beats);
  integer dp, launched;
  reg [31:0] span, want;
  span = beats * 4;
  want = block_value(addr - 'h1000, 0) & 8'hff;
  @(negedge clk_main);
  nl_i_cpu_haddr = addr; nl_i_cpu_hsel = 1; nl_i_cpu_htrans = 2; nl_i_cpu_hsize = 2;
  nl_i_cpu_hwrite = 0; nl_i_cpu_hburst = beats == 4 ? 2 : beats == 8 ? 4 : 6;
  dp = -1; launched = 0;
  while (dp < beats) begin
    @(posedge clk_main);
    if (nl_i_cpu_hreadyout) begin
      if (dp >= 0) begin
        check(!nl_i_cpu_hresp && nl_i_cpu_hrdata == 32'h{DATA}, "WRAP_READ_DATA");
        check(nl_i_cpu_hbuser == want, $sformatf("WRAP_HBUSER addr=%h beats=%0d beat=%0d got=%h want=%h",
            addr, beats, dp, nl_i_cpu_hbuser, want));
        if (dp == beats - 1) dp = beats;
      end
      if (dp < beats) dp = launched;
      @(negedge clk_main);
      if (launched + 1 < beats) begin
        launched = launched + 1;
        nl_i_cpu_htrans = 3;
        nl_i_cpu_haddr = (addr & ~(span - 1)) | ((addr + 4 * launched) & (span - 1));
      end else begin
        nl_i_cpu_htrans = 0; nl_i_cpu_hsel = 0;
      end
    end else
      check(nl_i_cpu_hbuser == 0, "WRAP_HBUSER_WAIT");
  end
endtask
initial begin
  wait (reset_n);
  repeat (10) @(negedge clk_main);
{calls}
  check(ram_accesses >= {sum(b for _, _, b in reads) // 2}, "WRAP_TARGET_COUNT");
  $display("NOCLOOM_PASS AHB5 response user wrap"); $finish;
end
"""
    return harness('nocloom_ahb5_response_user', ports, body, driven)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cli', required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--mode', choices=('single', 'clocked', 'zero', 'pipeline', 'wrap'), required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    case = Path(tempfile.mkdtemp(prefix='run-', dir=args.work))
    rtl, ports = generate(args.cli, case / 'generated', definition(args.mode))
    signals = {p['name']: (p['direction'], p['width']) for p in ports}
    if args.mode == 'pipeline':
        assert signals['nl_i_stream_ruser'] == ('output', 8)
    else:
        assert signals[HPORT] == ('output', 16)
    assert signals['nl_t_ram_hbuser'] == ('input', 12)
    assert 'nl_t_plain_hbuser' not in signals
    (case / 'network.v').write_text(rtl)
    benches = {'pipeline': pipeline_bench, 'wrap': wrap_bench}
    (case / 'tb.sv').write_text(benches[args.mode](ports) if args.mode in benches
                                else bench(args.mode, ports))
    rc = simulate(case, case / 'compiled')
    log = (case / 'simulation.log').read_text()
    assert rc == 0 and 'NOCLOOM_PASS' in log and 'ASSERT_FAIL' not in log, (case, log[-3000:])


if __name__ == '__main__':
    main()
