"""AXI5 untranslated transactions end to end: every MMU bit across width conversion, packet
splitting and clock domain crossings; v3 mixed untranslated and physical routing with 40-bit
virtual addresses; v1/v2 address-map routing with DECERR on non-MMU targets; interface parity
checks for MMU groups and 3-bit responses; and TRANSFAULT response paths including width clamp
merge and gather, split-read consistency, non-PRI downgrading, slverr_only and error logging."""
import argparse
import json
import random
import re
import subprocess
import tempfile
from pathlib import Path

from axi5_bench import bench
from cross_hardware_sim import simulate
from sim_engine import generated_rtl


def generate_network(cli, work, name, cfg):
    work.mkdir(parents=True, exist_ok=True)
    yaml_path = work / f'{name}.yaml'
    yaml_path.write_text(json.dumps(cfg, indent=1) + '\n')
    out = work / 'generated'
    proc = subprocess.run([cli, 'generate', str(yaml_path), '--out-dir', str(out)],
                          capture_output=True, text=True, timeout=600)
    if proc.returncode:
        raise RuntimeError(f'generate failed for {name}:\n{proc.stderr}')
    mapping = json.loads((out / f'nocloom_{name}.map.json').read_text())
    rtl = generated_rtl(out / f'nocloom_{name}.v')
    (work / 'network.v').write_text(rtl)
    return mapping['ports']


def walk_bit(step, offset, width):
    """Walking ones on even steps, walking zeros on odd steps, across all bits."""
    bit = 1 << ((step // 2 + offset) % width)
    return bit if step % 2 == 0 else ((1 << width) - 1) ^ bit


def carry_configuration(clocked):
    src_domain, dst_domain = ('fast', 'slow') if clocked else ('main', 'main')
    domains = ['fast', 'slow'] if clocked else ['main']
    sources = [
        dict(name='s64', clock_domain=src_domain, protocol='axi5', data_width=64, id_width=2,
             len_width=8, translation_target='t32',
             axi5=dict(untranslated='v3', sid_width=32, ssid_width=20, mmu_flow=True)),
        dict(name='s32', clock_domain=src_domain, protocol='axi5', data_width=32, id_width=2,
             len_width=8, translation_target='t128',
             axi5=dict(untranslated='v3', sid_width=32, ssid_width=20, mmu_flow=True)),
        dict(name='sv1', clock_domain=src_domain, protocol='axi5', data_width=64, id_width=2,
             len_width=8,
             axi5=dict(untranslated='v1', sid_width=16, ssid_width=8, mmu_flow=True)),
        dict(name='sv2', clock_domain=src_domain, protocol='axi5', data_width=32, id_width=2,
             len_width=8, translation_target='t128',
             axi5=dict(untranslated='v2', sid_width=16, ssid_width=8, mmu_flow=True)),
        dict(name='sv2_nf', clock_domain=src_domain, protocol='axi5', data_width=32, id_width=2,
             len_width=8, translation_target='tv1',
             axi5=dict(untranslated='v2', sid_width=16, ssid_width=8, mmu_flow=False)),
    ]
    targets = [
        dict(name='t32', clock_domain=dst_domain, protocol='axi5', data_width=32, id_width=6,
             len_width=8, attributes='amba',
             axi5=dict(untranslated='v3', sid_width=32, ssid_width=20, mmu_flow=True),
             mappings=[dict(base='0x0', size='0x40000', local_address='0x0')]),
        dict(name='t128', clock_domain=dst_domain, protocol='axi5', data_width=128, id_width=6,
             len_width=8, attributes='amba',
             axi5=dict(untranslated='v4', sid_width=32, ssid_width=20, mmu_flow=True),
             mappings=[dict(base='0x40000', size='0x40000', local_address='0x40000')]),
        dict(name='tv1', clock_domain=dst_domain, protocol='axi5', data_width=32, id_width=6,
             len_width=8, attributes='amba',
             axi5=dict(untranslated='v1', sid_width=16, ssid_width=8, mmu_flow=True),
             mappings=[dict(base='0x80000', size='0x40000', local_address='0x80000')]),
    ]
    cfg = dict(
        schema_version=10, name='axi5_mmu_carry', address_width=32, clock_gating=False,
        reset_ports=[dict(name='reset_n')],
        clock_domains=[dict(name=d, clock_port='clk_' + d, reset_port='reset_n') for d in domains],
        initiators=sources, targets=targets,
        transport=dict(data_width=32,
                       packet_limits=[dict(source='s64', target='t32', max_bytes=16),
                                      dict(source='sv1', target='tv1', max_bytes=16)]),
        connectivity=dict(s64=['t32', 't128'], s32=['t128', 't32'], sv1=['t32', 'tv1'],
                          sv2=['t128'], sv2_nf=['tv1']),
        output=dict(backend='verilog', language='verilog_2001'))
    if clocked:
        src_names = [s['name'] for s in sources]
        dst_names = [t['name'] for t in targets]
        cfg['topology'] = dict(
            request=dict(nodes=[dict(name='root', clock_domain='fast'),
                                dict(name='leaf', clock_domain='slow')],
                         links=[{'from': 'root', 'to': 'leaf'}],
                         entries=[dict(endpoint=s, node='root') for s in src_names],
                         exits=[dict(endpoint=t, node='leaf') for t in dst_names]),
            response=dict(nodes=[dict(name='root', clock_domain='fast'),
                                 dict(name='leaf', clock_domain='slow')],
                          links=[{'from': 'leaf', 'to': 'root'}],
                          entries=[dict(endpoint=t, node='leaf') for t in dst_names],
                          exits=[dict(endpoint=s, node='root') for s in src_names]))
    return cfg


def carry_transactions(seed):
    random.seed(seed)
    bases = {'t32': 0x0, 't128': 0x40000, 'tv1': 0x80000}
    slots = {'t32': 0, 't128': 0, 'tv1': 0}
    out = []

    def add(source, target, write, size, length, drive, expect):
        span = (length + 1) << size
        start = bases[target] + slots[target] * 0x200
        slots[target] += 1
        out.append(dict(index=len(out), source=source, target=target, write=write, addr=start,
                        len=length, size=size, burst=1, id=len(out) % 4, lo=start, hi=start + span,
                        drive=drive, expect=expect))

    # s64 (64->32, packet split max_bytes=16) and s32 (32->128, v3->v4):
    # 64 writes + 64 reads cover walking-1 and walking-0 on every bit of SID (32), SSID (20),
    # SSIDV (1), SECSID (1), FLOW (2) and MMUVALID (1).
    for source, target, size, length in (('s64', 't32', 3, 3), ('s32', 't128', 2, 7)):
        for write in (True, False):
            for step in range(64):
                sid = walk_bit(step, 0, 32)
                ssid = walk_bit(step, 3, 20)
                ssidv = (step // 2) & 1
                secsid = step & 1
                flow = step & 3
                drive = dict(mmuvalid=(1, 1), mmusecsid=(1, secsid), mmusid=(32, sid),
                             mmussidv=(1, ssidv), mmussid=(20, ssid), mmuflow=(2, flow))
                expect = dict(drive)
                add(source, target, write, size, length, drive, expect)
        # Physical (MMUVALID=0) requests from v3 initiators also carry all other MMU ports as zero
        # or driven values, and must show MMUVALID=0 at the target.
        for write in (True, False):
            other = 't128' if target == 't32' else 't32'
            for dest in (target, other):
                drive = dict(mmuvalid=(1, 0), mmusecsid=(1, 1), mmusid=(32, 0xA5A55A5A),
                             mmussidv=(1, 1), mmussid=(20, 0x5A5A5), mmuflow=(2, 2))
                expect = dict(drive)
                add(source, dest, write, size, 1, drive, expect)

    # sv1 (v1 -> v3 and v1 -> v1): ATST 0 -> Stall (0), ATST 1 -> ATST (1) on v3;
    # ATST passes unchanged to v1 target across width conversion and packet splitting.
    for write in (True, False):
        for step in range(32):
            sid = walk_bit(step, 0, 16)
            ssid = walk_bit(step, 2, 8)
            ssidv = (step // 2) & 1
            secsid = step & 1
            atst = (step // 4) & 1
            drive = dict(mmusecsid=(1, secsid), mmusid=(16, sid), mmussidv=(1, ssidv),
                         mmussid=(8, ssid), mmuatst=(1, atst))
            expect_v3 = dict(mmuvalid=(1, 1), mmusecsid=(1, secsid), mmusid=(32, sid),
                             mmussidv=(1, ssidv), mmussid=(20, ssid), mmuflow=(2, atst))
            add('sv1', 't32', write, 3, 1, drive, expect_v3)
            expect_v1 = dict(mmusecsid=(1, secsid), mmusid=(16, sid), mmussidv=(1, ssidv),
                             mmussid=(8, ssid), mmuatst=(1, atst))
            add('sv1', 'tv1', write, 3, 3, drive, expect_v1)

    # sv2_nf (v2 mmu_flow=False -> v1 mmu_flow=True): AxMMUATST must be driven 0 at v1 target.
    for write in (True, False):
        for step in range(32):
            sid = walk_bit(step, 2, 16)
            ssid = walk_bit(step, 1, 8)
            ssidv = (step // 2) & 1
            secsid = step & 1
            drive = dict(mmusecsid=(1, secsid), mmusid=(16, sid), mmussidv=(1, ssidv),
                         mmussid=(8, ssid))
            expect = dict(mmusecsid=(1, secsid), mmusid=(16, sid), mmussidv=(1, ssidv),
                          mmussid=(8, ssid), mmuatst=(1, 0))
            add('sv2_nf', 'tv1', write, 2, 1, drive, expect)

    # sv2 (v2 -> v4): FLOW passes unchanged; MMUVALID=1; SID/SSID zero-extended.
    for write in (True, False):
        for step in range(32):
            sid = walk_bit(step, 1, 16)
            ssid = walk_bit(step, 3, 8)
            ssidv = step & 1
            secsid = (step // 2) & 1
            flow = step & 3
            drive = dict(mmusecsid=(1, secsid), mmusid=(16, sid), mmussidv=(1, ssidv),
                         mmussid=(8, ssid), mmuflow=(2, flow))
            expect = dict(mmuvalid=(1, 1), mmusecsid=(1, secsid), mmusid=(32, sid),
                          mmussidv=(1, ssidv), mmussid=(20, ssid), mmuflow=(2, flow))
            add('sv2', 't128', write, 2, 3, drive, expect)

    return out


def run_carry(cli, work, cache, clocked, seed):
    cfg = carry_configuration(clocked)
    ports = generate_network(cli, work, 'axi5_mmu_carry', cfg)
    txs = carry_transactions(seed)
    marker = 'AXI5_MMU_CLOCKED' if clocked else 'AXI5_MMU_CARRY'
    (work / 'tb.sv').write_text(bench(cfg, ports, txs, seed, 'nocloom_axi5_mmu_carry', marker))
    code = simulate(work, cache)
    log = (work / 'simulation.log').read_text()
    split = re.search(r'split=(\d+)', log)
    passed = (code == 0 and 'CHECK_PASS' in log and 'CHECK_FAIL' not in log and split
              and int(split.group(1)) > 0)
    print(log[-3000:] if not passed else log.splitlines()[0])
    return 0 if passed else 1


def sv_decls(ports):
    decl = []
    init = []
    for p in ports:
        name = p['name']
        if name == 'clk_main':
            continue
        kind = 'reg' if p['direction'] == 'input' else 'wire'
        decl.append(f"{kind} [{p['width'] - 1}:0] {name};")
        if p['direction'] == 'input' and name != 'reset_n':
            init.append(f"{name} = 0;")
    conn = ', '.join(f".{p['name']}({p['name']})" for p in ports)
    return '\n'.join(decl), ' '.join(init), conn


def run_routing(cli, base_work, cache):
    # Sub-network A: v3 initiator (40-bit VA) with translation_target smmu and 2 memory targets.
    cfg_v3 = dict(
        schema_version=10, name='axi5_mmu_v3_route', address_width=40, clock_gating=False,
        reset_ports=[dict(name='reset_n')],
        clock_domains=[dict(name='main', clock_port='clk_main', reset_port='reset_n')],
        initiators=[
            dict(name='cpu', clock_domain='main', protocol='axi5', data_width=64,
                 address_width=40, id_width=4, len_width=8, max_outstanding=4,
                 translation_target='smmu',
                 axi5=dict(untranslated='v3', sid_width=16, ssid_width=12, mmu_flow=True)),
        ],
        targets=[
            dict(name='smmu', clock_domain='main', protocol='axi5', data_width=64,
                 address_width=40, id_width=6, len_width=8, max_outstanding=4, attributes='amba',
                 axi5=dict(untranslated='v3', sid_width=16, ssid_width=12, mmu_flow=True),
                 mappings=[dict(base='0x0', size='0x10000', local_address='0x0')]),
            dict(name='mem0', clock_domain='main', protocol='axi5', data_width=32,
                 address_width=32, id_width=6, len_width=8, max_outstanding=4, attributes='amba',
                 mappings=[dict(base='0x10000', size='0x10000', local_address='0x0')]),
            dict(name='mem1', clock_domain='main', protocol='axi5', data_width=64,
                 address_width=32, id_width=6, len_width=8, max_outstanding=4, attributes='amba',
                 mappings=[dict(base='0x20000', size='0x10000', local_address='0x0')]),
        ],
        transport=dict(data_width=32),
        connectivity='all',
        output=dict(backend='verilog', language='verilog_2001'))
    work_a = base_work / 'v3_route'
    ports_a = generate_network(cli, work_a, 'axi5_mmu_v3_route', cfg_v3)
    decl_a, init_a, conn_a = sv_decls(ports_a)
    tb_a = f'''`timescale 1ns/1ps
module tb;
reg clk_main = 0;
always #5 clk_main = ~clk_main;
{decl_a}
nocloom_axi5_mmu_v3_route dut({conn_a});
integer errors = 0;
integer smmu_w = 0, smmu_r = 0, mem0_w = 0, mem0_r = 0, mem1_w = 0, mem1_r = 0;
reg [39:0] smmu_waddr, smmu_raddr;
reg smmu_wvalid, smmu_rvalid, smmu_wsec, smmu_rsec, smmu_wssidv, smmu_rssidv;
reg [15:0] smmu_wsid, smmu_rsid;
reg [11:0] smmu_wssid, smmu_rssid;
reg [1:0] smmu_wflow, smmu_rflow;
reg [31:0] mem0_waddr, mem0_raddr, mem1_waddr, mem1_raddr;

task automatic check(input ok, input string msg);
  if (!ok) begin
    errors = errors + 1;
    $display("CHECK_FAIL: %0s at %0t", msg, $time);
  end
endtask

// smmu responder (64-bit, 40-bit addr, 3-bit resp)
initial begin
  integer k;
  reg [5:0] id;
  reg [7:0] len;
  reg [39:0] a;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_smmu_awready = 1;
    @(posedge clk_main); while (!nl_t_smmu_awvalid) @(posedge clk_main);
    a = nl_t_smmu_awaddr; len = nl_t_smmu_awlen; id = nl_t_smmu_awid;
    smmu_waddr = a; smmu_wvalid = nl_t_smmu_awmmuvalid; smmu_wsec = nl_t_smmu_awmmusecsid;
    smmu_wsid = nl_t_smmu_awmmusid; smmu_wssidv = nl_t_smmu_awmmussidv;
    smmu_wssid = nl_t_smmu_awmmussid; smmu_wflow = nl_t_smmu_awmmuflow;
    smmu_w = smmu_w + 1;
    @(negedge clk_main); nl_t_smmu_awready = 0; nl_t_smmu_wready = 1;
    for (k = 0; k <= len; k = k + 1) begin
      @(posedge clk_main); while (!nl_t_smmu_wvalid) @(posedge clk_main);
    end
    @(negedge clk_main); nl_t_smmu_wready = 0;
    nl_t_smmu_bvalid = 1; nl_t_smmu_bid = id; nl_t_smmu_bresp = 3'b000;
    @(posedge clk_main); while (!nl_t_smmu_bready) @(posedge clk_main);
    @(negedge clk_main); nl_t_smmu_bvalid = 0;
  end
end
initial begin
  integer k;
  reg [5:0] id;
  reg [7:0] len;
  reg [39:0] a;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_smmu_arready = 1;
    @(posedge clk_main); while (!nl_t_smmu_arvalid) @(posedge clk_main);
    a = nl_t_smmu_araddr; len = nl_t_smmu_arlen; id = nl_t_smmu_arid;
    smmu_raddr = a; smmu_rvalid = nl_t_smmu_armmuvalid; smmu_rsec = nl_t_smmu_armmusecsid;
    smmu_rsid = nl_t_smmu_armmusid; smmu_rssidv = nl_t_smmu_armmussidv;
    smmu_rssid = nl_t_smmu_armmussid; smmu_rflow = nl_t_smmu_armmuflow;
    smmu_r = smmu_r + 1;
    @(negedge clk_main); nl_t_smmu_arready = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_t_smmu_rvalid = 1; nl_t_smmu_rid = id; nl_t_smmu_rresp = 3'b000;
      nl_t_smmu_rdata = {{a[31:0], 32'h5100_0000 + k}};
      nl_t_smmu_rlast = (k == len);
      @(posedge clk_main); while (!nl_t_smmu_rready) @(posedge clk_main);
      @(negedge clk_main); nl_t_smmu_rvalid = 0;
    end
  end
end

// mem0 responder (32-bit, 32-bit local addr)
initial begin
  integer k; reg [5:0] id; reg [7:0] len;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_mem0_awready = 1;
    @(posedge clk_main); while (!nl_t_mem0_awvalid) @(posedge clk_main);
    mem0_waddr = nl_t_mem0_awaddr; len = nl_t_mem0_awlen; id = nl_t_mem0_awid;
    mem0_w = mem0_w + 1;
    @(negedge clk_main); nl_t_mem0_awready = 0; nl_t_mem0_wready = 1;
    for (k = 0; k <= len; k = k + 1) begin
      @(posedge clk_main); while (!nl_t_mem0_wvalid) @(posedge clk_main);
    end
    @(negedge clk_main); nl_t_mem0_wready = 0;
    nl_t_mem0_bvalid = 1; nl_t_mem0_bid = id; nl_t_mem0_bresp = 2'b00;
    @(posedge clk_main); while (!nl_t_mem0_bready) @(posedge clk_main);
    @(negedge clk_main); nl_t_mem0_bvalid = 0;
  end
end
initial begin
  integer k; reg [5:0] id; reg [7:0] len;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_mem0_arready = 1;
    @(posedge clk_main); while (!nl_t_mem0_arvalid) @(posedge clk_main);
    mem0_raddr = nl_t_mem0_araddr; len = nl_t_mem0_arlen; id = nl_t_mem0_arid;
    mem0_r = mem0_r + 1;
    @(negedge clk_main); nl_t_mem0_arready = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_t_mem0_rvalid = 1; nl_t_mem0_rid = id; nl_t_mem0_rresp = 2'b00;
      nl_t_mem0_rdata = 32'hA000_0000 + k; nl_t_mem0_rlast = (k == len);
      @(posedge clk_main); while (!nl_t_mem0_rready) @(posedge clk_main);
      @(negedge clk_main); nl_t_mem0_rvalid = 0;
    end
  end
end

// mem1 responder (64-bit, 32-bit local addr)
initial begin
  integer k; reg [5:0] id; reg [7:0] len;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_mem1_awready = 1;
    @(posedge clk_main); while (!nl_t_mem1_awvalid) @(posedge clk_main);
    mem1_waddr = nl_t_mem1_awaddr; len = nl_t_mem1_awlen; id = nl_t_mem1_awid;
    mem1_w = mem1_w + 1;
    @(negedge clk_main); nl_t_mem1_awready = 0; nl_t_mem1_wready = 1;
    for (k = 0; k <= len; k = k + 1) begin
      @(posedge clk_main); while (!nl_t_mem1_wvalid) @(posedge clk_main);
    end
    @(negedge clk_main); nl_t_mem1_wready = 0;
    nl_t_mem1_bvalid = 1; nl_t_mem1_bid = id; nl_t_mem1_bresp = 2'b00;
    @(posedge clk_main); while (!nl_t_mem1_bready) @(posedge clk_main);
    @(negedge clk_main); nl_t_mem1_bvalid = 0;
  end
end
initial begin
  integer k; reg [5:0] id; reg [7:0] len;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_mem1_arready = 1;
    @(posedge clk_main); while (!nl_t_mem1_arvalid) @(posedge clk_main);
    mem1_raddr = nl_t_mem1_araddr; len = nl_t_mem1_arlen; id = nl_t_mem1_arid;
    mem1_r = mem1_r + 1;
    @(negedge clk_main); nl_t_mem1_arready = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_t_mem1_rvalid = 1; nl_t_mem1_rid = id; nl_t_mem1_rresp = 2'b00;
      nl_t_mem1_rdata = 64'hB100_0000_0000_0000 + k; nl_t_mem1_rlast = (k == len);
      @(posedge clk_main); while (!nl_t_mem1_rready) @(posedge clk_main);
      @(negedge clk_main); nl_t_mem1_rvalid = 0;
    end
  end
end

task automatic do_write(input [39:0] addr, input mmuv, input sec, input [15:0] sid,
                        input ssidv, input [11:0] ssid, input [1:0] flow,
                        input [2:0] exp_resp);
  begin
    @(negedge clk_main);
    nl_i_cpu_awaddr = addr; nl_i_cpu_awlen = 8'd0; nl_i_cpu_awsize = 3'd3;
    nl_i_cpu_awburst = 2'd1; nl_i_cpu_awid = 4'd1;
    nl_i_cpu_awmmuvalid = mmuv; nl_i_cpu_awmmusecsid = sec; nl_i_cpu_awmmusid = sid;
    nl_i_cpu_awmmussidv = ssidv; nl_i_cpu_awmmussid = ssid; nl_i_cpu_awmmuflow = flow;
    nl_i_cpu_awvalid = 1;
    @(posedge clk_main); while (!nl_i_cpu_awready) @(posedge clk_main);
    @(negedge clk_main); nl_i_cpu_awvalid = 0;
    nl_i_cpu_wdata = 64'h1122_3344_5566_7788; nl_i_cpu_wstrb = 8'hFF;
    nl_i_cpu_wlast = 1; nl_i_cpu_wvalid = 1;
    @(posedge clk_main); while (!nl_i_cpu_wready) @(posedge clk_main);
    @(negedge clk_main); nl_i_cpu_wvalid = 0; nl_i_cpu_bready = 1;
    @(posedge clk_main); while (!nl_i_cpu_bvalid) @(posedge clk_main);
    check(nl_i_cpu_bresp === exp_resp, $sformatf("W_RESP addr=%h got=%b exp=%b", addr, nl_i_cpu_bresp, exp_resp));
    @(negedge clk_main); nl_i_cpu_bready = 0;
  end
endtask

task automatic do_read(input [39:0] addr, input mmuv, input sec, input [15:0] sid,
                       input ssidv, input [11:0] ssid, input [1:0] flow,
                       input [2:0] exp_resp);
  begin
    @(negedge clk_main);
    nl_i_cpu_araddr = addr; nl_i_cpu_arlen = 8'd0; nl_i_cpu_arsize = 3'd3;
    nl_i_cpu_arburst = 2'd1; nl_i_cpu_arid = 4'd2;
    nl_i_cpu_armmuvalid = mmuv; nl_i_cpu_armmusecsid = sec; nl_i_cpu_armmusid = sid;
    nl_i_cpu_armmussidv = ssidv; nl_i_cpu_armmussid = ssid; nl_i_cpu_armmuflow = flow;
    nl_i_cpu_arvalid = 1;
    @(posedge clk_main); while (!nl_i_cpu_arready) @(posedge clk_main);
    @(negedge clk_main); nl_i_cpu_arvalid = 0; nl_i_cpu_rready = 1;
    @(posedge clk_main); while (!nl_i_cpu_rvalid) @(posedge clk_main);
    check(nl_i_cpu_rresp === exp_resp, $sformatf("R_RESP addr=%h got=%b exp=%b", addr, nl_i_cpu_rresp, exp_resp));
    if (exp_resp != 3'b000) check(nl_i_cpu_rdata === 64'd0, "R_ERR_ZERO");
    @(negedge clk_main); nl_i_cpu_rready = 0;
  end
endtask

initial begin
  {init_a}
  reset_n = 0;
  repeat (8) @(negedge clk_main);
  reset_n = 1;
  repeat (4) @(negedge clk_main);

  // 1. Untranslated write and read with full 40-bit high VA -> smmu verbatim, mem0/mem1 untouched.
  do_write(40'hAB_CDEF_1200, 1'b1, 1'b1, 16'hBEEF, 1'b1, 12'hCA5, 2'd3, 3'b000);
  check(smmu_w == 1 && mem0_w == 0 && mem1_w == 0, "TR_HIGH_W_TARGET");
  check(smmu_waddr === 40'hAB_CDEF_1200 && smmu_wvalid === 1'b1, "TR_HIGH_W_ADDR");
  check(smmu_wsec === 1'b1 && smmu_wsid === 16'hBEEF && smmu_wssidv === 1'b1 &&
        smmu_wssid === 12'hCA5 && smmu_wflow === 2'd3, "TR_HIGH_W_MMU");

  do_read(40'hFF_8000_0040, 1'b1, 1'b0, 16'h1234, 1'b1, 12'h321, 2'd2, 3'b000);
  check(smmu_r == 1 && mem0_r == 0 && mem1_r == 0, "TR_HIGH_R_TARGET");
  check(smmu_raddr === 40'hFF_8000_0040 && smmu_rvalid === 1'b1, "TR_HIGH_R_ADDR");
  check(smmu_rsec === 1'b0 && smmu_rsid === 16'h1234 && smmu_rssidv === 1'b1 &&
        smmu_rssid === 12'h321 && smmu_rflow === 2'd2, "TR_HIGH_R_MMU");

  // 2. Untranslated request whose VA overlaps mem0 (0x10080) and mem1 (0x20100) still goes to smmu!
  do_write(40'h00_0001_0080, 1'b1, 1'b1, 16'h0042, 1'b0, 12'h000, 2'd0, 3'b000);
  check(smmu_w == 2 && mem0_w == 0 && mem1_w == 0 && smmu_waddr === 40'h00_0001_0080 &&
        smmu_wvalid === 1'b1, "TR_COLLIDE_MEM0");
  do_read(40'h00_0002_0100, 1'b1, 1'b0, 16'h0077, 1'b1, 12'hABC, 2'd1, 3'b000);
  check(smmu_r == 2 && mem0_r == 0 && mem1_r == 0 && smmu_raddr === 40'h00_0002_0100 &&
        smmu_rvalid === 1'b1, "TR_COLLIDE_MEM1");

  // 3. Physical requests (MMUVALID=0) decode normally to mem0, mem1 and smmu physical window.
  do_write(40'h00_0001_0080, 1'b0, 1'b0, 16'h0, 1'b0, 12'h0, 2'd0, 3'b000);
  check(mem0_w == 1 && smmu_w == 2 && mem0_waddr === 32'h0000_0080, "PHYS_MEM0_W");
  do_read(40'h00_0001_0080, 1'b0, 1'b0, 16'h0, 1'b0, 12'h0, 2'd0, 3'b000);
  check(mem0_r == 1 && smmu_r == 2 && mem0_raddr === 32'h0000_0080, "PHYS_MEM0_R");

  do_write(40'h00_0002_0100, 1'b0, 1'b0, 16'h0, 1'b0, 12'h0, 2'd0, 3'b000);
  check(mem1_w == 1 && smmu_w == 2 && mem1_waddr === 32'h0000_0100, "PHYS_MEM1_W");
  do_read(40'h00_0002_0100, 1'b0, 1'b0, 16'h0, 1'b0, 12'h0, 2'd0, 3'b000);
  check(mem1_r == 1 && smmu_r == 2 && mem1_raddr === 32'h0000_0100, "PHYS_MEM1_R");

  // Physical access inside smmu window must arrive at smmu with MMUVALID=0.
  do_write(40'h00_0000_0200, 1'b0, 1'b0, 16'h0, 1'b0, 12'h0, 2'd0, 3'b000);
  check(smmu_w == 3 && smmu_waddr === 40'h00_0000_0200 && smmu_wvalid === 1'b0, "PHYS_SMMU_W");
  do_read(40'h00_0000_0240, 1'b0, 1'b0, 16'h0, 1'b0, 12'h0, 2'd0, 3'b000);
  check(smmu_r == 3 && smmu_raddr === 40'h00_0000_0240 && smmu_rvalid === 1'b0, "PHYS_SMMU_R");

  // 4. Unmapped physical address returns DECERR (3'b011) with no target access.
  do_write(40'h00_0005_0000, 1'b0, 1'b0, 16'h0, 1'b0, 12'h0, 2'd0, 3'b011);
  do_read(40'h00_0005_0000, 1'b0, 1'b0, 16'h0, 1'b0, 12'h0, 2'd0, 3'b011);
  check(smmu_w == 3 && smmu_r == 3 && mem0_w == 1 && mem0_r == 1 && mem1_w == 1 && mem1_r == 1,
        "PHYS_UNMAPPED_NO_ACCESS");

  $display("AXI5_MMU_V3_ROUTE smmu=%0d/%0d mem0=%0d/%0d mem1=%0d/%0d",
           smmu_w, smmu_r, mem0_w, mem0_r, mem1_w, mem1_r);
  if (errors == 0) $display("CHECK_PASS");
  else $display("CHECK_FAIL: %0d errors", errors);
  $finish;
end
initial begin #1000000; $display("CHECK_FAIL: TIMEOUT"); $finish; end
endmodule
'''
    (work_a / 'tb.sv').write_text(tb_a)
    code_a = simulate(work_a, cache)
    log_a = (work_a / 'simulation.log').read_text()
    if code_a != 0 or 'CHECK_PASS' not in log_a or 'CHECK_FAIL' in log_a:
        print(log_a[-3000:])
        return 1
    print(log_a.splitlines()[0])

    # Sub-network B: v1 and v2 address-map rule (no translation_target).
    # Untranslated requests to MMU target window succeed; requests to non-MMU target window return
    # DECERR on B and every R beat with ZERO target bus access on plain_t.
    cfg_map = dict(
        schema_version=10, name='axi5_mmu_addr_map', address_width=32, clock_gating=False,
        reset_ports=[dict(name='reset_n')],
        clock_domains=[dict(name='main', clock_port='clk_main', reset_port='reset_n')],
        initiators=[
            dict(name='m2', clock_domain='main', protocol='axi5', data_width=64, id_width=4,
                 len_width=8, max_outstanding=2,
                 axi5=dict(untranslated='v2', sid_width=12, ssid_width=8, mmu_flow=True)),
            dict(name='m1', clock_domain='main', protocol='axi5', data_width=64, id_width=4,
                 len_width=8, max_outstanding=2,
                 axi5=dict(untranslated='v1', sid_width=12, ssid_width=8, mmu_flow=True)),
        ],
        targets=[
            dict(name='mmu_t', clock_domain='main', protocol='axi5', data_width=64, id_width=6,
                 len_width=8, max_outstanding=4, attributes='amba',
                 axi5=dict(untranslated='v2', sid_width=12, ssid_width=8, mmu_flow=True),
                 mappings=[dict(base='0x0', size='0x10000', local_address='0x0')]),
            dict(name='plain_t', clock_domain='main', protocol='axi5', data_width=64, id_width=6,
                 len_width=8, max_outstanding=4, attributes='amba',
                 mappings=[dict(base='0x10000', size='0x10000', local_address='0x0')]),
        ],
        transport=dict(data_width=64),
        connectivity='all',
        output=dict(backend='verilog', language='verilog_2001'))
    work_b = base_work / 'addr_map'
    ports_b = generate_network(cli, work_b, 'axi5_mmu_addr_map', cfg_map)
    decl_b, init_b, conn_b = sv_decls(ports_b)
    tb_b = f'''`timescale 1ns/1ps
module tb;
reg clk_main = 0;
always #5 clk_main = ~clk_main;
{decl_b}
nocloom_axi5_mmu_addr_map dut({conn_b});
integer errors = 0;
integer mmu_w = 0, mmu_r = 0;
reg [11:0] last_wsid, last_rsid;
reg [1:0] last_wflow, last_rflow;

task automatic check(input ok, input string msg);
  if (!ok) begin
    errors = errors + 1;
    $display("CHECK_FAIL: %0s at %0t", msg, $time);
  end
endtask

// Assert plain_t NEVER receives any AW or AR transfer on any cycle!
always @(posedge clk_main) if (reset_n) begin
  check(!nl_t_plain_t_awvalid && !nl_t_plain_t_arvalid, "PLAIN_T_BUS_ACCESS");
end

initial begin
  integer k; reg [5:0] id; reg [7:0] len;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_mmu_t_awready = 1;
    @(posedge clk_main); while (!nl_t_mmu_t_awvalid) @(posedge clk_main);
    len = nl_t_mmu_t_awlen; id = nl_t_mmu_t_awid;
    last_wsid = nl_t_mmu_t_awmmusid; last_wflow = nl_t_mmu_t_awmmuflow;
    mmu_w = mmu_w + 1;
    @(negedge clk_main); nl_t_mmu_t_awready = 0; nl_t_mmu_t_wready = 1;
    for (k = 0; k <= len; k = k + 1) begin
      @(posedge clk_main); while (!nl_t_mmu_t_wvalid) @(posedge clk_main);
    end
    @(negedge clk_main); nl_t_mmu_t_wready = 0;
    nl_t_mmu_t_bvalid = 1; nl_t_mmu_t_bid = id; nl_t_mmu_t_bresp = 3'b000;
    @(posedge clk_main); while (!nl_t_mmu_t_bready) @(posedge clk_main);
    @(negedge clk_main); nl_t_mmu_t_bvalid = 0;
  end
end
initial begin
  integer k; reg [5:0] id; reg [7:0] len;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_mmu_t_arready = 1;
    @(posedge clk_main); while (!nl_t_mmu_t_arvalid) @(posedge clk_main);
    len = nl_t_mmu_t_arlen; id = nl_t_mmu_t_arid;
    last_rsid = nl_t_mmu_t_armmusid; last_rflow = nl_t_mmu_t_armmuflow;
    mmu_r = mmu_r + 1;
    @(negedge clk_main); nl_t_mmu_t_arready = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_t_mmu_t_rvalid = 1; nl_t_mmu_t_rid = id; nl_t_mmu_t_rresp = 3'b000;
      nl_t_mmu_t_rdata = 64'h5566_7788_0000_0000 + k; nl_t_mmu_t_rlast = (k == len);
      @(posedge clk_main); while (!nl_t_mmu_t_rready) @(posedge clk_main);
      @(negedge clk_main); nl_t_mmu_t_rvalid = 0;
    end
  end
end

task automatic m2_write(input [31:0] addr, input [7:0] len, input [11:0] sid, input [1:0] flow,
                        input [2:0] exp_resp);
  integer k;
  begin
    @(negedge clk_main);
    nl_i_m2_awaddr = addr; nl_i_m2_awlen = len; nl_i_m2_awsize = 3'd3; nl_i_m2_awburst = 2'd1;
    nl_i_m2_awid = 4'd1; nl_i_m2_awmmusecsid = 1'b1; nl_i_m2_awmmusid = sid;
    nl_i_m2_awmmussidv = 1'b1; nl_i_m2_awmmussid = 8'h5A; nl_i_m2_awmmuflow = flow;
    nl_i_m2_awvalid = 1;
    @(posedge clk_main); while (!nl_i_m2_awready) @(posedge clk_main);
    @(negedge clk_main); nl_i_m2_awvalid = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_i_m2_wdata = 64'h1000 + k; nl_i_m2_wstrb = 8'hFF; nl_i_m2_wlast = (k == len);
      nl_i_m2_wvalid = 1;
      @(posedge clk_main); while (!nl_i_m2_wready) @(posedge clk_main);
      @(negedge clk_main); nl_i_m2_wvalid = 0;
    end
    nl_i_m2_bready = 1;
    @(posedge clk_main); while (!nl_i_m2_bvalid) @(posedge clk_main);
    check(nl_i_m2_bresp === exp_resp, $sformatf("M2_W %h got=%b exp=%b", addr, nl_i_m2_bresp, exp_resp));
    @(negedge clk_main); nl_i_m2_bready = 0;
  end
endtask

task automatic m2_read(input [31:0] addr, input [7:0] len, input [11:0] sid, input [1:0] flow,
                       input [2:0] exp_resp);
  integer k;
  begin
    @(negedge clk_main);
    nl_i_m2_araddr = addr; nl_i_m2_arlen = len; nl_i_m2_arsize = 3'd3; nl_i_m2_arburst = 2'd1;
    nl_i_m2_arid = 4'd2; nl_i_m2_armmusecsid = 1'b0; nl_i_m2_armmusid = sid;
    nl_i_m2_armmussidv = 1'b1; nl_i_m2_armmussid = 8'hA5; nl_i_m2_armmuflow = flow;
    nl_i_m2_arvalid = 1;
    @(posedge clk_main); while (!nl_i_m2_arready) @(posedge clk_main);
    @(negedge clk_main); nl_i_m2_arvalid = 0; nl_i_m2_rready = 1;
    for (k = 0; k <= len; k = k + 1) begin
      @(posedge clk_main); while (!nl_i_m2_rvalid) @(posedge clk_main);
      check(nl_i_m2_rresp === exp_resp && nl_i_m2_rlast === (k == len),
            $sformatf("M2_R %h beat=%0d got=%b exp=%b", addr, k, nl_i_m2_rresp, exp_resp));
      if (exp_resp != 3'b000) check(nl_i_m2_rdata === 64'd0, "M2_R_ERR_ZERO");
    end
    @(negedge clk_main); nl_i_m2_rready = 0;
  end
endtask

task automatic m1_write(input [31:0] addr, input [7:0] len, input [11:0] sid, input atst,
                        input [1:0] exp_resp);
  integer k;
  begin
    @(negedge clk_main);
    nl_i_m1_awaddr = addr; nl_i_m1_awlen = len; nl_i_m1_awsize = 3'd3; nl_i_m1_awburst = 2'd1;
    nl_i_m1_awid = 4'd3; nl_i_m1_awmmusecsid = 1'b1; nl_i_m1_awmmusid = sid;
    nl_i_m1_awmmussidv = 1'b0; nl_i_m1_awmmussid = 8'h00; nl_i_m1_awmmuatst = atst;
    nl_i_m1_awvalid = 1;
    @(posedge clk_main); while (!nl_i_m1_awready) @(posedge clk_main);
    @(negedge clk_main); nl_i_m1_awvalid = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_i_m1_wdata = 64'h2000 + k; nl_i_m1_wstrb = 8'hFF; nl_i_m1_wlast = (k == len);
      nl_i_m1_wvalid = 1;
      @(posedge clk_main); while (!nl_i_m1_wready) @(posedge clk_main);
      @(negedge clk_main); nl_i_m1_wvalid = 0;
    end
    nl_i_m1_bready = 1;
    @(posedge clk_main); while (!nl_i_m1_bvalid) @(posedge clk_main);
    check(nl_i_m1_bresp === exp_resp, $sformatf("M1_W %h got=%b exp=%b", addr, nl_i_m1_bresp, exp_resp));
    @(negedge clk_main); nl_i_m1_bready = 0;
  end
endtask

task automatic m1_read(input [31:0] addr, input [7:0] len, input [11:0] sid, input atst,
                       input [1:0] exp_resp);
  integer k;
  begin
    @(negedge clk_main);
    nl_i_m1_araddr = addr; nl_i_m1_arlen = len; nl_i_m1_arsize = 3'd3; nl_i_m1_arburst = 2'd1;
    nl_i_m1_arid = 4'd4; nl_i_m1_armmusecsid = 1'b0; nl_i_m1_armmusid = sid;
    nl_i_m1_armmussidv = 1'b1; nl_i_m1_armmussid = 8'h3C; nl_i_m1_armmuatst = atst;
    nl_i_m1_arvalid = 1;
    @(posedge clk_main); while (!nl_i_m1_arready) @(posedge clk_main);
    @(negedge clk_main); nl_i_m1_arvalid = 0; nl_i_m1_rready = 1;
    for (k = 0; k <= len; k = k + 1) begin
      @(posedge clk_main); while (!nl_i_m1_rvalid) @(posedge clk_main);
      check(nl_i_m1_rresp === exp_resp && nl_i_m1_rlast === (k == len),
            $sformatf("M1_R %h beat=%0d got=%b exp=%b", addr, k, nl_i_m1_rresp, exp_resp));
      if (exp_resp != 2'b00) check(nl_i_m1_rdata === 64'd0, "M1_R_ERR_ZERO");
    end
    @(negedge clk_main); nl_i_m1_rready = 0;
  end
endtask

initial begin
  {init_b}
  reset_n = 0;
  repeat (8) @(negedge clk_main);
  reset_n = 1;
  repeat (4) @(negedge clk_main);

  // Positive: MMU target window accepts v2 and v1 traffic.
  m2_write(32'h0000_0100, 8'd1, 12'h321, 2'd3, 3'b000);
  check(mmu_w == 1 && last_wsid === 12'h321 && last_wflow === 2'd3, "M2_MMU_W");
  m2_read(32'h0000_0200, 8'd2, 12'h456, 2'd2, 3'b000);
  check(mmu_r == 1 && last_rsid === 12'h456 && last_rflow === 2'd2, "M2_MMU_R");
  m1_write(32'h0000_0300, 8'd1, 12'h789, 1'b1, 2'b00);
  check(mmu_w == 2 && last_wsid === 12'h789 && last_wflow === 2'd1, "M1_MMU_W");
  m1_read(32'h0000_0400, 8'd1, 12'hABC, 1'b0, 2'b00);
  check(mmu_r == 2 && last_rsid === 12'hABC && last_rflow === 2'd0, "M1_MMU_R");

  // Negative: non-MMU target window (0x10000..0x1ffff) returns DECERR without target access.
  m2_write(32'h0001_0100, 8'd3, 12'h111, 2'd3, 3'b011);
  m2_read(32'h0001_0200, 8'd3, 12'h222, 2'd3, 3'b011);
  m1_write(32'h0001_0300, 8'd2, 12'h333, 1'b1, 2'b11);
  m1_read(32'h0001_0400, 8'd3, 12'h444, 1'b0, 2'b11);
  check(mmu_w == 2 && mmu_r == 2, "DECERR_NO_MMU_ACCESS");

  $display("AXI5_MMU_ADDR_MAP mmu=%0d/%0d", mmu_w, mmu_r);
  if (errors == 0) $display("CHECK_PASS");
  else $display("CHECK_FAIL: %0d errors", errors);
  $finish;
end
initial begin #1000000; $display("CHECK_FAIL: TIMEOUT"); $finish; end
endmodule
'''
    (work_b / 'tb.sv').write_text(tb_b)
    code_b = simulate(work_b, cache)
    log_b = (work_b / 'simulation.log').read_text()
    if code_b != 0 or 'CHECK_PASS' not in log_b or 'CHECK_FAIL' in log_b:
        print(log_b[-3000:])
        return 1
    print(log_b.splitlines()[0])
    return 0


def run_pri_fault(cli, work, cache, *, two_targets):
    # 32-bit PRI/slverr_only initiators to a fixed translation target with class capture.
    cfg = dict(
        schema_version=10, name='axi5_mmu_fault', address_width=32, clock_gating=False,
        reset_ports=[dict(name='reset_n')],
        clock_domains=[dict(name='main', clock_port='clk_main', reset_port='reset_n')],
        initiators=[
            dict(name='m_pri', clock_domain='main', protocol='axi5', data_width=32, id_width=4,
                 len_width=8, max_outstanding=4, translation_target='smmu',
                 axi5=dict(untranslated='v3', sid_width=16, ssid_width=8, mmu_flow=True)),
            dict(name='m_slv', clock_domain='main', protocol='axi5', data_width=32, id_width=4,
                 len_width=8, max_outstanding=2, slverr_only=True, translation_target='smmu',
                 axi5=dict(untranslated='v3', sid_width=16, ssid_width=8, mmu_flow=True)),
            dict(name='cfg_apb', clock_domain='main', protocol='apb4', data_width=32),
        ],
        targets=[
            dict(name='smmu', clock_domain='main', protocol='axi5', data_width=32, id_width=6,
                 len_width=8, max_outstanding=4, attributes='amba',
                 axi5=dict(untranslated='v3', sid_width=16, ssid_width=8, mmu_flow=True),
                 mappings=[dict(base='0x0', size='0x10000', local_address='0x0')]),
        ],
        transport=dict(data_width=32,
                       packet_limits=[dict(source='m_pri', target='smmu', max_bytes=16)]),
        error_logging=dict(
            registers=dict(name='csr', base='0x20000', size='0x1000', clock_domain='main'),
            capture_class=True,
            logs=[dict(name='mmu_log', watch=['smmu'], whole_record=True,
                       loggers=[dict(accept=dict(classes=['translation_fault', 'target', 'decode']))])]),
        connectivity=dict(m_pri=['smmu'], m_slv=['smmu'], cfg_apb=['csr']),
        output=dict(backend='verilog', language='verilog_2001'))
    if two_targets:
        cfg['targets'].append(
            dict(name='ram', clock_domain='main', protocol='axi4', data_width=32, id_width=6,
                 len_width=8, attributes='amba',
                 mappings=[dict(base='0x10000', size='0x10000', local_address='0x0')]))
        cfg['connectivity']['m_pri'].append('ram')
        cfg['connectivity']['m_slv'].append('ram')
    ports = generate_network(cli, work, 'axi5_mmu_fault', cfg)
    mapping = json.loads((work / 'generated/nocloom_axi5_mmu_fault.map.json').read_text())
    log_layout = mapping['definition']['error_logs']['mmu_log']
    address_bits = next(field['width'] for field in log_layout['record_fields']
                        if field['name'] == 'address')
    va_bits = next(port['width'] for port in ports if port['name'] == 'nl_i_m_pri_awaddr')
    expected_bits = 16 if two_targets else 32
    expected_address = 0x0100 if two_targets else 0x30100
    if (va_bits, address_bits) != (32, expected_bits):
        raise RuntimeError(f'{work.name}: got {va_bits=}, {address_bits=}, expected 32, {expected_bits}')
    if log_layout['entries']['smmu'] != [dict(entry=0, base=0, size=0x10000)]:
        raise RuntimeError(f"{work.name}: unexpected translation target entries {log_layout['entries']}")
    decl, init, conn = sv_decls(ports)
    # Address bit [11:8] selects target response per 16-byte packet:
    #   4'h1: both packets -> TRANSFAULT (3'b101)
    #   4'h2: pkt0 -> TRANSFAULT, pkt1 -> OKAY (Order A)
    #   4'h3: pkt0 -> OKAY,       pkt1 -> TRANSFAULT (Order B)
    #   4'h4: pkt0 -> DECERR,     pkt1 -> TRANSFAULT
    #   4'h5: pkt0 -> TRANSFAULT, pkt1 -> DECERR
    #   4'h6: pkt0 -> SLVERR,     pkt1 -> TRANSFAULT
    #   4'h7: always OKAY (3'b000)
    tb = f'''`timescale 1ns/1ps
module tb;
reg clk_main = 0;
always #5 clk_main = ~clk_main;
{decl}
nocloom_axi5_mmu_fault dut({conn});
integer errors = 0;
integer split_w_pkts = 0, split_r_pkts = 0;

task automatic check(input ok, input string msg);
  if (!ok) begin
    errors = errors + 1;
    $display("CHECK_FAIL: %0s at %0t", msg, $time);
  end
endtask

function automatic [2:0] resp_for(input [31:0] a);
  reg [3:0] kind;
  reg second;
  begin
    kind = a[11:8];
    second = a[4];
    case (kind)
      4'h1: resp_for = 3'b101;
      4'h2: resp_for = second ? 3'b000 : 3'b101;
      4'h3: resp_for = second ? 3'b101 : 3'b000;
      4'h4: resp_for = second ? 3'b101 : 3'b011;
      4'h5: resp_for = second ? 3'b011 : 3'b101;
      4'h6: resp_for = second ? 3'b101 : 3'b010;
      default: resp_for = 3'b000;
    endcase
  end
endfunction

// smmu write responder (3-bit BRESP)
initial begin
  integer k; reg [5:0] id; reg [7:0] len; reg [31:0] a;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_smmu_awready = 1;
    @(posedge clk_main); while (!nl_t_smmu_awvalid) @(posedge clk_main);
    a = nl_t_smmu_awaddr; len = nl_t_smmu_awlen; id = nl_t_smmu_awid;
    split_w_pkts = split_w_pkts + 1;
    @(negedge clk_main); nl_t_smmu_awready = 0; nl_t_smmu_wready = 1;
    for (k = 0; k <= len; k = k + 1) begin
      @(posedge clk_main); while (!nl_t_smmu_wvalid) @(posedge clk_main);
    end
    @(negedge clk_main); nl_t_smmu_wready = 0;
    nl_t_smmu_bvalid = 1; nl_t_smmu_bid = id; nl_t_smmu_bresp = resp_for(a);
    @(posedge clk_main); while (!nl_t_smmu_bready) @(posedge clk_main);
    @(negedge clk_main); nl_t_smmu_bvalid = 0;
  end
end

// smmu read responder: accepts up to 4 ARs, obeys AXI A5.3.1 (same ARID completes in order)
// while round-robin interleaving R beats across different ARIDs.
reg [31:0] rq_addr [0:3];
reg [7:0] rq_len [0:3];
reg [7:0] rq_beat [0:3];
reg [5:0] rq_id [0:3];
integer rq_seq [0:3];
reg rq_v [0:3];
integer rq_rr = 0, rq_next_seq = 0;
initial begin : smmu_ar
  integer slot;
  rq_v[0]=0; rq_v[1]=0; rq_v[2]=0; rq_v[3]=0;
  wait (reset_n);
  forever begin
    @(negedge clk_main);
    slot = -1;
    if (!rq_v[0]) slot = 0;
    else if (!rq_v[1]) slot = 1;
    else if (!rq_v[2]) slot = 2;
    else if (!rq_v[3]) slot = 3;
    nl_t_smmu_arready = (slot >= 0);
    @(posedge clk_main);
    if (nl_t_smmu_arvalid && nl_t_smmu_arready) begin
      rq_addr[slot] = nl_t_smmu_araddr;
      rq_len[slot] = nl_t_smmu_arlen;
      rq_beat[slot] = 0;
      rq_id[slot] = nl_t_smmu_arid;
      rq_seq[slot] = rq_next_seq;
      rq_next_seq = rq_next_seq + 1;
      rq_v[slot] = 1;
      split_r_pkts = split_r_pkts + 1;
    end
  end
end
initial begin : smmu_r
  integer s, j, pick, k;
  reg oldest;
  reg [2:0] rc;
  wait (reset_n);
  forever begin
    @(negedge clk_main);
    pick = -1;
    for (k = 0; k < 4; k = k + 1) begin
      s = (rq_rr + k) % 4;
      if (pick < 0 && rq_v[s]) begin
        oldest = 1'b1;
        for (j = 0; j < 4; j = j + 1)
          if (rq_v[j] && rq_id[j] == rq_id[s] && rq_seq[j] < rq_seq[s])
            oldest = 1'b0;
        if (oldest) pick = s;
      end
    end
    if (pick >= 0) begin
      rc = resp_for(rq_addr[pick]);
      nl_t_smmu_rvalid = 1;
      nl_t_smmu_rid = rq_id[pick];
      nl_t_smmu_rresp = rc;
      // Deliberately send nonzero data even on TF so initiator zeroing is checked!
      nl_t_smmu_rdata = 32'hCAFE_0000 | {{rq_addr[pick][11:4], rq_beat[pick]}};
      nl_t_smmu_rlast = (rq_beat[pick] == rq_len[pick]);
      @(posedge clk_main);
      while (!nl_t_smmu_rready) @(posedge clk_main);
      if (rq_beat[pick] == rq_len[pick]) rq_v[pick] = 0;
      else rq_beat[pick] = rq_beat[pick] + 1;
      rq_rr = (pick + 1) % 4;
      @(negedge clk_main);
      nl_t_smmu_rvalid = 0;
    end else begin
      @(posedge clk_main);
    end
  end
end

// APB4 helpers for reading/clearing the error logger bank at 0x20000 (STATE at 0x20004).
task automatic apb_read(input [31:0] addr, output [31:0] data);
  begin
    @(negedge clk_main);
    nl_i_cfg_apb_paddr = addr; nl_i_cfg_apb_pwrite = 0; nl_i_cfg_apb_psel = 1;
    nl_i_cfg_apb_penable = 0; nl_i_cfg_apb_pstrb = 4'h0; nl_i_cfg_apb_pprot = 3'b000;
    @(posedge clk_main);
    @(negedge clk_main); nl_i_cfg_apb_penable = 1;
    @(posedge clk_main); while (!nl_i_cfg_apb_pready) @(posedge clk_main);
    check(!nl_i_cfg_apb_pslverr, "APB_READ_ERR");
    data = nl_i_cfg_apb_prdata;
    @(negedge clk_main); nl_i_cfg_apb_psel = 0; nl_i_cfg_apb_penable = 0;
  end
endtask
task automatic apb_write(input [31:0] addr, input [31:0] data);
  begin
    @(negedge clk_main);
    nl_i_cfg_apb_paddr = addr; nl_i_cfg_apb_pwrite = 1; nl_i_cfg_apb_psel = 1;
    nl_i_cfg_apb_penable = 0; nl_i_cfg_apb_pwdata = data; nl_i_cfg_apb_pstrb = 4'hF;
    nl_i_cfg_apb_pprot = 3'b000;
    @(posedge clk_main);
    @(negedge clk_main); nl_i_cfg_apb_penable = 1;
    @(posedge clk_main); while (!nl_i_cfg_apb_pready) @(posedge clk_main);
    check(!nl_i_cfg_apb_pslverr, "APB_WRITE_ERR");
    @(negedge clk_main); nl_i_cfg_apb_psel = 0; nl_i_cfg_apb_penable = 0;
  end
endtask

task automatic pri_write(input [31:0] addr, input [7:0] len, input mmuv, input [1:0] flow,
                         input [2:0] exp_resp, input string tag);
  integer k;
  begin
    @(negedge clk_main);
    nl_i_m_pri_awaddr = addr; nl_i_m_pri_awlen = len; nl_i_m_pri_awsize = 3'd2;
    nl_i_m_pri_awburst = 2'd1; nl_i_m_pri_awid = 4'd1;
    nl_i_m_pri_awmmuvalid = mmuv; nl_i_m_pri_awmmusecsid = 1'b0;
    nl_i_m_pri_awmmusid = 16'h0100; nl_i_m_pri_awmmussidv = 1'b0; nl_i_m_pri_awmmussid = 8'h0;
    nl_i_m_pri_awmmuflow = flow; nl_i_m_pri_awvalid = 1;
    @(posedge clk_main); while (!nl_i_m_pri_awready) @(posedge clk_main);
    @(negedge clk_main); nl_i_m_pri_awvalid = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_i_m_pri_wdata = 32'h1111_0000 + k; nl_i_m_pri_wstrb = 4'hF;
      nl_i_m_pri_wlast = (k == len); nl_i_m_pri_wvalid = 1;
      @(posedge clk_main); while (!nl_i_m_pri_wready) @(posedge clk_main);
      @(negedge clk_main); nl_i_m_pri_wvalid = 0;
    end
    nl_i_m_pri_bready = 1;
    @(posedge clk_main); while (!nl_i_m_pri_bvalid) @(posedge clk_main);
    check(nl_i_m_pri_bresp === exp_resp,
          $sformatf("%0s got=%b exp=%b", tag, nl_i_m_pri_bresp, exp_resp));
    @(negedge clk_main); nl_i_m_pri_bready = 0;
  end
endtask

task automatic pri_read_split(input [31:0] addr, input [7:0] len, input mmuv, input [1:0] flow,
                              input [2:0] exp_lo, input [2:0] exp_hi, input string tag);
  integer k;
  reg [2:0] exp;
  begin
    @(negedge clk_main);
    nl_i_m_pri_araddr = addr; nl_i_m_pri_arlen = len; nl_i_m_pri_arsize = 3'd2;
    nl_i_m_pri_arburst = 2'd1; nl_i_m_pri_arid = 4'd2;
    nl_i_m_pri_armmuvalid = mmuv; nl_i_m_pri_armmusecsid = 1'b0;
    nl_i_m_pri_armmusid = 16'h0200; nl_i_m_pri_armmussidv = 1'b0; nl_i_m_pri_armmussid = 8'h0;
    nl_i_m_pri_armmuflow = flow; nl_i_m_pri_arvalid = 1;
    @(posedge clk_main); while (!nl_i_m_pri_arready) @(posedge clk_main);
    @(negedge clk_main); nl_i_m_pri_arvalid = 0; nl_i_m_pri_rready = 1;
    for (k = 0; k <= len; k = k + 1) begin
      @(posedge clk_main); while (!nl_i_m_pri_rvalid) @(posedge clk_main);
      exp = (k < 4) ? exp_lo : exp_hi;
      check(nl_i_m_pri_rresp === exp && nl_i_m_pri_rlast === (k == len),
            $sformatf("%0s beat=%0d got=%b exp=%b", tag, k, nl_i_m_pri_rresp, exp));
      if (exp != 3'b000)
        check(nl_i_m_pri_rdata === 32'd0, $sformatf("%0s beat=%0d data=%h", tag, k, nl_i_m_pri_rdata));
      else
        check(nl_i_m_pri_rdata !== 32'd0, $sformatf("%0s beat=%0d zero_ok", tag, k));
    end
    @(negedge clk_main); nl_i_m_pri_rready = 0;
  end
endtask

task automatic slv_check;
  integer k;
  begin
    // slverr_only write -> SLVERR (3'b010) even for PRI TRANSFAULT.
    @(negedge clk_main);
    nl_i_m_slv_awaddr = 32'h0000_0100; nl_i_m_slv_awlen = 8'd1; nl_i_m_slv_awsize = 3'd2;
    nl_i_m_slv_awburst = 2'd1; nl_i_m_slv_awid = 4'd0;
    nl_i_m_slv_awmmuvalid = 1'b1; nl_i_m_slv_awmmuflow = 2'd3; nl_i_m_slv_awvalid = 1;
    @(posedge clk_main); while (!nl_i_m_slv_awready) @(posedge clk_main);
    @(negedge clk_main); nl_i_m_slv_awvalid = 0;
    for (k = 0; k <= 1; k = k + 1) begin
      nl_i_m_slv_wdata = 32'h9999; nl_i_m_slv_wstrb = 4'hF; nl_i_m_slv_wlast = (k == 1);
      nl_i_m_slv_wvalid = 1;
      @(posedge clk_main); while (!nl_i_m_slv_wready) @(posedge clk_main);
      @(negedge clk_main); nl_i_m_slv_wvalid = 0;
    end
    nl_i_m_slv_bready = 1;
    @(posedge clk_main); while (!nl_i_m_slv_bvalid) @(posedge clk_main);
    check(nl_i_m_slv_bresp === 3'b010, $sformatf("SLVERR_ONLY_W got=%b", nl_i_m_slv_bresp));
    @(negedge clk_main); nl_i_m_slv_bready = 0;

    // slverr_only read -> SLVERR (3'b010) with zero data.
    @(negedge clk_main);
    nl_i_m_slv_araddr = 32'h0000_0100; nl_i_m_slv_arlen = 8'd1; nl_i_m_slv_arsize = 3'd2;
    nl_i_m_slv_arburst = 2'd1; nl_i_m_slv_arid = 4'd0;
    nl_i_m_slv_armmuvalid = 1'b1; nl_i_m_slv_armmuflow = 2'd3; nl_i_m_slv_arvalid = 1;
    @(posedge clk_main); while (!nl_i_m_slv_arready) @(posedge clk_main);
    @(negedge clk_main); nl_i_m_slv_arvalid = 0; nl_i_m_slv_rready = 1;
    for (k = 0; k <= 1; k = k + 1) begin
      @(posedge clk_main); while (!nl_i_m_slv_rvalid) @(posedge clk_main);
      check(nl_i_m_slv_rresp === 3'b010 && nl_i_m_slv_rdata === 32'd0,
            $sformatf("SLVERR_ONLY_R beat=%0d resp=%b data=%h", k, nl_i_m_slv_rresp, nl_i_m_slv_rdata));
    end
    @(negedge clk_main); nl_i_m_slv_rready = 0;
  end
endtask

// Interleaved multi-outstanding reads: id=5 gets Order A (TF+OKAY -> all TF, zero data) while
// id=6 gets all OKAY (nonzero data), verifying per-slot r_tf isolation.
task automatic multi_read_isolation;
  integer done5, done6, b5, b6;
  begin
    done5 = 0; done6 = 0; b5 = 0; b6 = 0;
    @(negedge clk_main);
    nl_i_m_pri_araddr = 32'h0000_0200; nl_i_m_pri_arlen = 8'd7; nl_i_m_pri_arsize = 3'd2;
    nl_i_m_pri_arburst = 2'd1; nl_i_m_pri_arid = 4'd5;
    nl_i_m_pri_armmuvalid = 1'b1; nl_i_m_pri_armmuflow = 2'd3; nl_i_m_pri_arvalid = 1;
    @(posedge clk_main); while (!nl_i_m_pri_arready) @(posedge clk_main);
    @(negedge clk_main);
    nl_i_m_pri_araddr = 32'h0000_0700; nl_i_m_pri_arlen = 8'd7; nl_i_m_pri_arsize = 3'd2;
    nl_i_m_pri_arburst = 2'd1; nl_i_m_pri_arid = 4'd6;
    nl_i_m_pri_armmuvalid = 1'b1; nl_i_m_pri_armmuflow = 2'd3; nl_i_m_pri_arvalid = 1;
    @(posedge clk_main); while (!nl_i_m_pri_arready) @(posedge clk_main);
    @(negedge clk_main); nl_i_m_pri_arvalid = 0; nl_i_m_pri_rready = 1;
    while (!done5 || !done6) begin
      @(posedge clk_main);
      if (nl_i_m_pri_rvalid && nl_i_m_pri_rready) begin
        if (nl_i_m_pri_rid == 4'd5) begin
          check(nl_i_m_pri_rresp === 3'b101 && nl_i_m_pri_rdata === 32'd0,
                $sformatf("MULTI_ID5 beat=%0d resp=%b data=%h", b5, nl_i_m_pri_rresp, nl_i_m_pri_rdata));
          b5 = b5 + 1;
          if (nl_i_m_pri_rlast) done5 = 1;
        end else if (nl_i_m_pri_rid == 4'd6) begin
          check(nl_i_m_pri_rresp === 3'b000 && nl_i_m_pri_rdata !== 32'd0,
                $sformatf("MULTI_ID6 beat=%0d resp=%b data=%h", b6, nl_i_m_pri_rresp, nl_i_m_pri_rdata));
          b6 = b6 + 1;
          if (nl_i_m_pri_rlast) done6 = 1;
        end else begin
          check(0, "MULTI_BAD_ID");
        end
      end
    end
    check(b5 == 8 && b6 == 8, "MULTI_BEAT_COUNT");
    @(negedge clk_main); nl_i_m_pri_rready = 0;
  end
endtask

reg [31:0] state_word, address_word, region_word;
initial begin
  {init}
  reset_n = 0;
  repeat (8) @(negedge clk_main);
  reset_n = 1;
  repeat (4) @(negedge clk_main);

  // 1. Single-packet PRI write & read TRANSFAULT, plus error log class check (STATE[7:4] == 8).
  pri_write(32'h0003_0100, 8'd1, 1'b1, 2'd3, 3'b101, "SINGLE_W_TF");
  repeat (40) @(posedge clk_main);
  apb_read(32'h0002_0004, state_word);
  check(state_word === 32'h0001_1081, $sformatf("LOG_TF_STATE state=%h", state_word));
  // The virtual address lies outside the physical window even though REGION reads as entry 0.
  apb_read(32'h0002_0008, address_word);
  apb_read(32'h0002_0014, region_word);
  check(address_word === 32'h{expected_address:08x},
        $sformatf("LOG_VIRTUAL_ADDRESS address=%h", address_word));
  check(region_word === 32'd0, $sformatf("LOG_VIRTUAL_REGION region=%h", region_word));
  $display("VA_LOG VA=00030100 STATE=%h ADDRESS=%h PARTIAL=%b REGION=%h",
           state_word, address_word, state_word[15], region_word);
  apb_write(32'h0002_0004, 32'h0000_0003); // clear record_held and record_overflow

  pri_read_split(32'h0000_0100, 8'd1, 1'b1, 2'd3, 3'b101, 3'b101, "SINGLE_R_TF");

  // 2. Split read (8 beats = 32B -> two 16B packets), Order A (pkt0 TF, pkt1 OKAY):
  //    ALL 8 beats must be TRANSFAULT (3'b101) with zero data.
  pri_read_split(32'h0000_0200, 8'd7, 1'b1, 2'd3, 3'b101, 3'b101, "SPLIT_R_ORDER_A");

  // 3. Split read (8 beats = 32B -> two 16B packets), Order B (pkt0 OKAY, pkt1 TF):
  //    beats 0..3 are OKAY (valid data), beats 4..7 downgrade to SLVERR (3'b010) with zero data.
  pri_read_split(32'h0000_0300, 8'd7, 1'b1, 2'd3, 3'b000, 3'b010, "SPLIT_R_ORDER_B");

  // 4. Split write combinations (8 beats = 32B -> two 16B packets).
  pri_write(32'h0000_0100, 8'd7, 1'b1, 2'd3, 3'b101, "SPLIT_W_TF_TF");
  pri_write(32'h0000_0200, 8'd7, 1'b1, 2'd3, 3'b010, "SPLIT_W_TF_OKAY");
  pri_write(32'h0000_0300, 8'd7, 1'b1, 2'd3, 3'b010, "SPLIT_W_OKAY_TF");
  pri_write(32'h0000_0400, 8'd7, 1'b1, 2'd3, 3'b011, "SPLIT_W_DEC_TF");
  pri_write(32'h0000_0500, 8'd7, 1'b1, 2'd3, 3'b011, "SPLIT_W_TF_DEC");
  pri_write(32'h0000_0600, 8'd7, 1'b1, 2'd3, 3'b010, "SPLIT_W_SLV_TF");

  // 5. Negative: target returns TRANSFAULT to non-PRI flows (Stall/ATST/NoStall) and to a
  //    physical request (MMUVALID=0, FLOW=PRI) -> MUST become SLVERR (3'b010) and log class 2!
  apb_write(32'h0002_0004, 32'h0000_0003);
  pri_write(32'h0000_0100, 8'd1, 1'b1, 2'd0, 3'b010, "NON_PRI_STALL_W");
  repeat (40) @(posedge clk_main);
  apb_read(32'h0002_0004, state_word);
  check(state_word[0] === 1'b1 && state_word[7:4] === 4'd2,
        $sformatf("LOG_NON_PRI_CLASS state=%h", state_word));
  pri_write(32'h0000_0100, 8'd1, 1'b1, 2'd1, 3'b010, "NON_PRI_ATST_W");
  pri_write(32'h0000_0100, 8'd1, 1'b1, 2'd2, 3'b010, "NON_PRI_NOSTALL_W");
  pri_write(32'h0000_0100, 8'd1, 1'b0, 2'd3, 3'b010, "PHYS_PRI_W");
  pri_read_split(32'h0000_0100, 8'd1, 1'b1, 2'd0, 3'b010, 3'b010, "NON_PRI_STALL_R");
  pri_read_split(32'h0000_0100, 8'd1, 1'b1, 2'd1, 3'b010, 3'b010, "NON_PRI_ATST_R");
  pri_read_split(32'h0000_0100, 8'd1, 1'b1, 2'd2, 3'b010, 3'b010, "NON_PRI_NOSTALL_R");
  pri_read_split(32'h0000_0100, 8'd1, 1'b0, 2'd3, 3'b010, 3'b010, "PHYS_PRI_R");

  // 6. slverr_only: true turns TRANSFAULT into SLVERR.
  slv_check();

  // 7. Multi-outstanding interleaved reads with opposite TRANSFAULT outcomes.
  multi_read_isolation();

  check(split_w_pkts >= 15 && split_r_pkts >= 12, "SPLIT_OCCURRED");
  $display("AXI5_MMU_FAULT w_pkts=%0d r_pkts=%0d", split_w_pkts, split_r_pkts);
  if (errors == 0) $display("CHECK_PASS");
  else $display("CHECK_FAIL: %0d errors", errors);
  $finish;
end
initial begin #2000000; $display("CHECK_FAIL: TIMEOUT"); $finish; end
endmodule
'''
    (work / 'tb.sv').write_text(tb)
    code = simulate(work, cache)
    log = (work / 'simulation.log').read_text()
    if code != 0 or 'CHECK_PASS' not in log or 'CHECK_FAIL' in log:
        print(log[-3000:])
        return 1
    print(f'{work.name}: {va_bits=}, {address_bits=}')
    for line in log.splitlines():
        if line.startswith(('VA_LOG ', 'AXI5_MMU_FAULT ')):
            print(line)
    return 0


def run_fault(cli, base_work, cache):
    if run_pri_fault(cli, base_work / 'pri_fault', cache, two_targets=False):
        return 1
    if run_pri_fault(cli, base_work / 'pri_fault_two_targets', cache, two_targets=True):
        return 1

    # 64-bit PRI initiator m_wide to narrower 32-bit target smmu_narrow (len_width=4
    # so 64-bit bursts over 8 beats split across multiple 32-bit pieces in axi4_width_clamp),
    # covering write merge (acc_valid on first/only piece + multi-piece absorb) and read gather.
    work_c = base_work / 'clamp_fault'
    cfg_c = dict(
        schema_version=10, name='axi5_mmu_clamp_fault', address_width=32, clock_gating=False,
        reset_ports=[dict(name='reset_n')],
        clock_domains=[dict(name='main', clock_port='clk_main', reset_port='reset_n')],
        initiators=[
            dict(name='m_wide', clock_domain='main', protocol='axi5', data_width=64, id_width=4,
                 len_width=4, max_outstanding=1, translation_target='smmu_narrow',
                 axi5=dict(untranslated='v3', sid_width=16, ssid_width=8, mmu_flow=True)),
        ],
        targets=[
            dict(name='smmu_narrow', clock_domain='main', protocol='axi5', data_width=32,
                 id_width=6, len_width=4, max_outstanding=2, attributes='amba',
                 axi5=dict(untranslated='v3', sid_width=16, ssid_width=8, mmu_flow=True),
                 mappings=[dict(base='0x0', size='0x10000', local_address='0x0')]),
        ],
        connectivity=dict(m_wide=['smmu_narrow']),
        output=dict(backend='verilog', language='verilog_2001'))
    ports_c = generate_network(cli, work_c, 'axi5_mmu_clamp_fault', cfg_c)
    assert 'clamp_pieces' in (work_c / 'generated' / 'nocloom_axi5_mmu_clamp_fault.map.json').read_text()
    decl_c, init_c, conn_c = sv_decls(ports_c)
    # Address [11:8] selects target response. For 10-beat (80B) 64-bit writes split by the clamp
    # into 64B (addr[6]=0) + 16B (addr[6]=1) pieces, second = a[6]. For reads, sub-word hi = k[0]
    # and multi-piece second = a[6]:
    #   4'h1: all pieces/halves -> TRANSFAULT (3'b101)
    #   4'h2: piece0/lo -> TRANSFAULT, piece1/hi -> OKAY
    #   4'h3: piece0/lo -> OKAY,       piece1/hi -> TRANSFAULT
    #   4'h4: piece0/lo -> DECERR,     piece1/hi -> TRANSFAULT
    #   4'h5: piece0/lo -> TRANSFAULT, piece1/hi -> DECERR
    #   4'h6: piece0/lo -> SLVERR,     piece1/hi -> TRANSFAULT
    #   4'h7: always OKAY (3'b000)
    #   4'h8 (2-beat read): beat0 (k=0,1) -> TF, beat1 (k=2,3) -> OKAY (Order A)
    #   4'h9 (2-beat read): beat0 (k=0,1) -> OKAY, beat1 (k=2,3) -> TF (Order B)
    #   4'hA (10-beat split read): piece0 (a[6]=0) -> TF, piece1 (a[6]=1) -> OKAY (Order A)
    #   4'hB (10-beat split read): piece0 (a[6]=0) -> OKAY, piece1 (a[6]=1) -> TF (Order B)
    tb_c = f'''`timescale 1ns/1ps
module tb;
reg clk_main = 0;
always #5 clk_main = ~clk_main;
{decl_c}
nocloom_axi5_mmu_clamp_fault dut({conn_c});
integer errors = 0;
integer narrow_w_pkts = 0, narrow_r_pkts = 0;

task automatic check(input ok, input string msg);
  if (!ok) begin errors = errors + 1; $display("CHECK_FAIL: %0s at %0t", msg, $time); end
endtask

function automatic [2:0] narrow_wresp_for(input [31:0] a);
  reg [3:0] kind;
  reg second;
  begin
    kind = a[11:8];
    second = a[6];
    case (kind)
      4'h1: narrow_wresp_for = 3'b101;
      4'h2: narrow_wresp_for = second ? 3'b000 : 3'b101;
      4'h3: narrow_wresp_for = second ? 3'b101 : 3'b000;
      4'h4: narrow_wresp_for = second ? 3'b101 : 3'b011;
      4'h5: narrow_wresp_for = second ? 3'b011 : 3'b101;
      4'h6: narrow_wresp_for = second ? 3'b101 : 3'b010;
      default: narrow_wresp_for = 3'b000;
    endcase
  end
endfunction

function automatic [2:0] narrow_rresp_for(input [31:0] a, input [3:0] beat);
  reg [3:0] kind;
  reg hi, second;
  begin
    kind = a[11:8];
    hi = beat[0];
    second = a[6];
    case (kind)
      4'h1: narrow_rresp_for = 3'b101;
      4'h2: narrow_rresp_for = hi ? 3'b000 : 3'b101;
      4'h3: narrow_rresp_for = hi ? 3'b101 : 3'b000;
      4'h4: narrow_rresp_for = hi ? 3'b101 : 3'b011;
      4'h5: narrow_rresp_for = hi ? 3'b011 : 3'b101;
      4'h6: narrow_rresp_for = hi ? 3'b101 : 3'b010;
      4'h8: narrow_rresp_for = (beat < 4'd2) ? 3'b101 : 3'b000;
      4'h9: narrow_rresp_for = (beat < 4'd2) ? 3'b000 : 3'b101;
      4'hA: narrow_rresp_for = second ? 3'b000 : 3'b101;
      4'hB: narrow_rresp_for = second ? 3'b101 : 3'b000;
      default: narrow_rresp_for = 3'b000;
    endcase
  end
endfunction

initial begin : smmu_narrow_w
  integer k; reg [5:0] id; reg [3:0] len; reg [31:0] a;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_smmu_narrow_awready = 1;
    @(posedge clk_main); while (!nl_t_smmu_narrow_awvalid) @(posedge clk_main);
    a = nl_t_smmu_narrow_awaddr; len = nl_t_smmu_narrow_awlen; id = nl_t_smmu_narrow_awid;
    narrow_w_pkts = narrow_w_pkts + 1;
    @(negedge clk_main); nl_t_smmu_narrow_awready = 0; nl_t_smmu_narrow_wready = 1;
    for (k = 0; k <= len; k = k + 1) begin
      @(posedge clk_main); while (!nl_t_smmu_narrow_wvalid) @(posedge clk_main);
    end
    @(negedge clk_main); nl_t_smmu_narrow_wready = 0;
    nl_t_smmu_narrow_bvalid = 1; nl_t_smmu_narrow_bid = id;
    nl_t_smmu_narrow_bresp = narrow_wresp_for(a);
    @(posedge clk_main); while (!nl_t_smmu_narrow_bready) @(posedge clk_main);
    @(negedge clk_main); nl_t_smmu_narrow_bvalid = 0;
  end
end

initial begin : smmu_narrow_r
  integer k; reg [5:0] id; reg [3:0] len; reg [31:0] a;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_smmu_narrow_arready = 1;
    @(posedge clk_main); while (!nl_t_smmu_narrow_arvalid) @(posedge clk_main);
    a = nl_t_smmu_narrow_araddr; len = nl_t_smmu_narrow_arlen; id = nl_t_smmu_narrow_arid;
    narrow_r_pkts = narrow_r_pkts + 1;
    @(negedge clk_main); nl_t_smmu_narrow_arready = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_t_smmu_narrow_rvalid = 1; nl_t_smmu_narrow_rid = id;
      nl_t_smmu_narrow_rresp = narrow_rresp_for(a, k[3:0]);
      nl_t_smmu_narrow_rdata = 32'hBEEF_0000 | {{a[11:4], 4'd0, k[3:0]}};
      nl_t_smmu_narrow_rlast = (k == len);
      @(posedge clk_main); while (!nl_t_smmu_narrow_rready) @(posedge clk_main);
      @(negedge clk_main); nl_t_smmu_narrow_rvalid = 0;
    end
  end
end

task automatic wide_write(input [31:0] addr, input [3:0] len, input [1:0] flow,
                          input [2:0] exp_resp, input string tag);
  integer k;
  begin
    @(negedge clk_main);
    nl_i_m_wide_awaddr = addr; nl_i_m_wide_awlen = len; nl_i_m_wide_awsize = 3'd3;
    nl_i_m_wide_awburst = 2'd1; nl_i_m_wide_awid = 4'd3;
    nl_i_m_wide_awmmuvalid = 1'b1; nl_i_m_wide_awmmusecsid = 1'b0;
    nl_i_m_wide_awmmusid = 16'h0300; nl_i_m_wide_awmmussidv = 1'b0; nl_i_m_wide_awmmussid = 8'h0;
    nl_i_m_wide_awmmuflow = flow; nl_i_m_wide_awvalid = 1;
    @(posedge clk_main); while (!nl_i_m_wide_awready) @(posedge clk_main);
    @(negedge clk_main); nl_i_m_wide_awvalid = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_i_m_wide_wdata = {{32'h2222_0000 + k, 32'h1111_0000 + k}};
      nl_i_m_wide_wstrb = 8'hFF; nl_i_m_wide_wlast = (k == len); nl_i_m_wide_wvalid = 1;
      @(posedge clk_main); while (!nl_i_m_wide_wready) @(posedge clk_main);
      @(negedge clk_main); nl_i_m_wide_wvalid = 0;
    end
    nl_i_m_wide_bready = 1;
    @(posedge clk_main); while (!nl_i_m_wide_bvalid) @(posedge clk_main);
    check(nl_i_m_wide_bresp === exp_resp,
          $sformatf("%0s got=%b exp=%b", tag, nl_i_m_wide_bresp, exp_resp));
    @(negedge clk_main); nl_i_m_wide_bready = 0;
  end
endtask

task automatic wide_read(input [31:0] addr, input [3:0] len, input [1:0] flow,
                         input integer split_at, input [2:0] exp0, input [2:0] exp1,
                         input string tag);
  integer k;
  reg [2:0] exp;
  begin
    @(negedge clk_main);
    nl_i_m_wide_araddr = addr; nl_i_m_wide_arlen = len; nl_i_m_wide_arsize = 3'd3;
    nl_i_m_wide_arburst = 2'd1; nl_i_m_wide_arid = 4'd4;
    nl_i_m_wide_armmuvalid = 1'b1; nl_i_m_wide_armmusecsid = 1'b0;
    nl_i_m_wide_armmusid = 16'h0400; nl_i_m_wide_armmussidv = 1'b0; nl_i_m_wide_armmussid = 8'h0;
    nl_i_m_wide_armmuflow = flow; nl_i_m_wide_arvalid = 1;
    @(posedge clk_main); while (!nl_i_m_wide_arready) @(posedge clk_main);
    @(negedge clk_main); nl_i_m_wide_arvalid = 0; nl_i_m_wide_rready = 1;
    for (k = 0; k <= len; k = k + 1) begin
      @(posedge clk_main); while (!nl_i_m_wide_rvalid) @(posedge clk_main);
      exp = (k < split_at) ? exp0 : exp1;
      check(nl_i_m_wide_rresp === exp && nl_i_m_wide_rlast === (k == len),
            $sformatf("%0s beat=%0d got=%b exp=%b", tag, k, nl_i_m_wide_rresp, exp));
      if (exp != 3'b000)
        check(nl_i_m_wide_rdata === 64'd0, $sformatf("%0s beat=%0d data=%h", tag, k, nl_i_m_wide_rdata));
      else
        check(nl_i_m_wide_rdata[31:0] !== 32'd0 && nl_i_m_wide_rdata[63:32] !== 32'd0,
              $sformatf("%0s beat=%0d zero_ok=%h", tag, k, nl_i_m_wide_rdata));
    end
    @(negedge clk_main); nl_i_m_wide_rready = 0;
  end
endtask

initial begin
  {init_c}
  reset_n = 0;
  repeat (6) @(negedge clk_main);
  reset_n = 1;
  repeat (4) @(negedge clk_main);

  // Single-piece clamped writes (len=0, len=1) catch missing acc_valid guard on first/only piece.
  wide_write(32'h0000_0100, 4'd0, 2'd3, 3'b101, "CLAMP_W_SINGLE_TF");
  wide_write(32'h0000_0100, 4'd1, 2'd3, 3'b101, "CLAMP_W_2BEAT_TF");
  // Multi-piece clamped writes (10 beats = 80B -> 64B piece 0 + 16B piece 1) test absorb + merge.
  wide_write(32'h0000_0100, 4'd9, 2'd3, 3'b101, "CLAMP_W_SPLIT_TF_TF");
  wide_write(32'h0000_0200, 4'd9, 2'd3, 3'b010, "CLAMP_W_SPLIT_TF_OKAY");
  wide_write(32'h0000_0300, 4'd9, 2'd3, 3'b010, "CLAMP_W_SPLIT_OKAY_TF");
  wide_write(32'h0000_0400, 4'd9, 2'd3, 3'b011, "CLAMP_W_SPLIT_DEC_TF");
  wide_write(32'h0000_0500, 4'd9, 2'd3, 3'b011, "CLAMP_W_SPLIT_TF_DEC");
  wide_write(32'h0000_0600, 4'd9, 2'd3, 3'b010, "CLAMP_W_SPLIT_SLV_TF");
  wide_write(32'h0000_0100, 4'd1, 2'd0, 3'b010, "CLAMP_W_NON_PRI");

  // Single-beat (2 x 32-bit gather) and multi-beat/multi-piece clamped reads.
  wide_read(32'h0000_0100, 4'd0, 2'd3, 1, 3'b101, 3'b101, "CLAMP_R_TF_TF");
  wide_read(32'h0000_0200, 4'd0, 2'd3, 1, 3'b010, 3'b010, "CLAMP_R_TF_OKAY");
  wide_read(32'h0000_0300, 4'd0, 2'd3, 1, 3'b010, 3'b010, "CLAMP_R_OKAY_TF");
  wide_read(32'h0000_0400, 4'd0, 2'd3, 1, 3'b011, 3'b011, "CLAMP_R_DEC_TF");
  wide_read(32'h0000_0500, 4'd0, 2'd3, 1, 3'b011, 3'b011, "CLAMP_R_TF_DEC");
  wide_read(32'h0000_0600, 4'd0, 2'd3, 1, 3'b010, 3'b010, "CLAMP_R_SLV_TF");
  wide_read(32'h0000_0700, 4'd0, 2'd3, 1, 3'b000, 3'b000, "CLAMP_R_OKAY_OKAY");
  wide_read(32'h0000_0800, 4'd1, 2'd3, 1, 3'b101, 3'b101, "CLAMP_R_2BEAT_ORDER_A");
  wide_read(32'h0000_0900, 4'd1, 2'd3, 1, 3'b000, 3'b010, "CLAMP_R_2BEAT_ORDER_B");
  wide_read(32'h0000_0A00, 4'd9, 2'd3, 8, 3'b101, 3'b101, "CLAMP_R_SPLIT_ORDER_A");
  wide_read(32'h0000_0B00, 4'd9, 2'd3, 8, 3'b000, 3'b010, "CLAMP_R_SPLIT_ORDER_B");
  wide_read(32'h0000_0100, 4'd0, 2'd0, 1, 3'b010, 3'b010, "CLAMP_R_NON_PRI");

  check(narrow_w_pkts == 15 && narrow_r_pkts == 14,
        $sformatf("CLAMP_PKT_COUNT w=%0d r=%0d", narrow_w_pkts, narrow_r_pkts));
  $display("AXI5_MMU_CLAMP_FAULT w_pkts=%0d r_pkts=%0d", narrow_w_pkts, narrow_r_pkts);
  if (errors == 0) $display("CHECK_PASS");
  else $display("CHECK_FAIL: %0d errors", errors);
  $finish;
end
initial begin #2000000; $display("CHECK_FAIL: TIMEOUT"); $finish; end
endmodule
'''
    (work_c / 'tb.sv').write_text(tb_c)
    code_c = simulate(work_c, cache)
    log_c = (work_c / 'simulation.log').read_text()
    if code_c != 0 or 'CHECK_PASS' not in log_c or 'CHECK_FAIL' in log_c:
        print(log_c[-3000:])
        return 1
    print(log_c.splitlines()[0])

    # Network C: mixed-protocol network with v2 AXI5 endpoints without mmu_flow (2-bit internal
    # response with 3-bit BRESP/RRESP ports alongside AXI4, AHB-Lite, APB4, Wishbone, TL-UL).
    work_b = base_work / 'mixed_v2_nopri'
    cfg_b = dict(
        schema_version=10, name='mixed_v2_nopri', address_width=32, clock_gating=False,
        reset_ports=[dict(name='reset_n')],
        clock_domains=[dict(name='main', clock_port='clk_main', reset_port='reset_n')],
        initiators=[
            dict(name='dma', clock_domain='main', protocol='axi5', data_width=64, id_width=4,
                 len_width=8, translation_target='smmu',
                 axi5=dict(untranslated='v2', sid_width=8, mmu_flow=False)),
            dict(name='cpu', clock_domain='main', protocol='axi4', data_width=64, len_width=8),
            dict(name='dbg', clock_domain='main', protocol='ahb_lite', data_width=32),
            dict(name='mgr', clock_domain='main', protocol='apb4', data_width=32),
            dict(name='wb', clock_domain='main', protocol='wishbone', data_width=32,
                 address_unit='byte'),
            dict(name='tl', clock_domain='main', protocol='tl_ul', data_width=32),
        ],
        targets=[
            dict(name='smmu', clock_domain='main', protocol='axi5', data_width=32, id_width=6,
                 len_width=8, attributes='amba',
                 mappings=[dict(base='0x0', size='0x10000')],
                 axi5=dict(untranslated='v2', sid_width=8, mmu_flow=False)),
            dict(name='ram', clock_domain='main', protocol='axi4', data_width=32, len_width=8,
                 attributes='amba', mappings=[dict(base='0x80000000', size='0x10000000')]),
            dict(name='rom', clock_domain='main', protocol='ahb_lite', data_width=32,
                 attributes='amba', mappings=[dict(base='0x10000', size='0x10000')]),
            dict(name='uart', clock_domain='main', protocol='apb4', data_width=32,
                 attributes='amba', mappings=[dict(base='0x40000000', size='0x1000')]),
            dict(name='wbt', clock_domain='main', protocol='wishbone', data_width=32,
                 address_unit='byte', mappings=[dict(base='0x50000000', size='0x1000')]),
            dict(name='tlt', clock_domain='main', protocol='tl_ul', data_width=32,
                 mappings=[dict(base='0x60000000', size='0x1000')]),
            dict(name='lite', clock_domain='main', protocol='axi4_lite', data_width=32,
                 attributes='amba', mappings=[dict(base='0x70000000', size='0x1000')]),
        ],
        connectivity=dict(
            dma=['smmu'],
            cpu=['ram', 'rom', 'uart', 'wbt', 'tlt', 'lite'],
            dbg=['ram', 'rom', 'uart', 'wbt', 'tlt', 'lite'],
            mgr=['ram', 'uart', 'lite'],
            wb=['ram', 'rom', 'uart', 'wbt', 'tlt', 'lite'],
            tl=['ram', 'rom', 'uart', 'wbt', 'tlt', 'lite'],
        ),
        output=dict(backend='verilog', language='verilog_2001'))
    ports_b = generate_network(cli, work_b, 'mixed_v2_nopri', cfg_b)
    pins_b = {p['name']: p['width'] for p in ports_b}
    assert pins_b['nl_i_dma_bresp'] == 3 and pins_b['nl_i_dma_rresp'] == 3
    assert pins_b['nl_t_smmu_bresp'] == 3 and pins_b['nl_t_smmu_rresp'] == 3
    assert pins_b['nl_i_cpu_bresp'] == 2 and pins_b['nl_t_ram_bresp'] == 2
    decl_b, init_b, conn_b = sv_decls(ports_b)
    tb_b = f'''`timescale 1ns/1ps
module tb;
reg clk_main = 0;
always #5 clk_main = ~clk_main;
{decl_b}
nocloom_mixed_v2_nopri dut({conn_b});
integer errors = 0;
task automatic check(input ok, input string msg);
  if (!ok) begin errors = errors + 1; $display("CHECK_FAIL: %0s at %0t", msg, $time); end
endtask

function automatic [2:0] smmu_resp(input [31:0] a);
  case (a[11:8])
    4'h0: smmu_resp = 3'b000;
    4'h1: smmu_resp = 3'b010;
    4'h2: smmu_resp = 3'b011;
    4'h3: smmu_resp = 3'b101; // improper TRANSFAULT without PRI -> must downgrade to SLVERR
    default: smmu_resp = 3'b000;
  endcase
endfunction

initial begin
  integer k; reg [5:0] id; reg [7:0] len; reg [31:0] a;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_smmu_awready = 1;
    @(posedge clk_main); while (!nl_t_smmu_awvalid) @(posedge clk_main);
    a = nl_t_smmu_awaddr; len = nl_t_smmu_awlen; id = nl_t_smmu_awid;
    @(negedge clk_main); nl_t_smmu_awready = 0; nl_t_smmu_wready = 1;
    for (k = 0; k <= len; k = k + 1) begin
      @(posedge clk_main); while (!nl_t_smmu_wvalid) @(posedge clk_main);
    end
    @(negedge clk_main); nl_t_smmu_wready = 0;
    nl_t_smmu_bvalid = 1; nl_t_smmu_bid = id; nl_t_smmu_bresp = smmu_resp(a);
    @(posedge clk_main); while (!nl_t_smmu_bready) @(posedge clk_main);
    @(negedge clk_main); nl_t_smmu_bvalid = 0;
  end
end

initial begin
  integer k; reg [5:0] id; reg [7:0] len; reg [31:0] a;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_smmu_arready = 1;
    @(posedge clk_main); while (!nl_t_smmu_arvalid) @(posedge clk_main);
    a = nl_t_smmu_araddr; len = nl_t_smmu_arlen; id = nl_t_smmu_arid;
    @(negedge clk_main); nl_t_smmu_arready = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_t_smmu_rvalid = 1; nl_t_smmu_rid = id; nl_t_smmu_rresp = smmu_resp(a);
      nl_t_smmu_rdata = 32'h7700_0000 + k; nl_t_smmu_rlast = (k == len);
      @(posedge clk_main); while (!nl_t_smmu_rready) @(posedge clk_main);
      @(negedge clk_main); nl_t_smmu_rvalid = 0;
    end
  end
end

task automatic dma_wr(input [31:0] addr, input [2:0] exp, input string tag);
  begin
    @(negedge clk_main);
    nl_i_dma_awaddr = addr; nl_i_dma_awlen = 8'd0; nl_i_dma_awsize = 3'd3;
    nl_i_dma_awburst = 2'd1; nl_i_dma_awid = 4'd1; nl_i_dma_awmmusid = 8'h5A;
    nl_i_dma_awvalid = 1;
    @(posedge clk_main); while (!nl_i_dma_awready) @(posedge clk_main);
    @(negedge clk_main); nl_i_dma_awvalid = 0;
    nl_i_dma_wdata = 64'h1234_5678_9ABC_DEF0; nl_i_dma_wstrb = 8'hFF;
    nl_i_dma_wlast = 1; nl_i_dma_wvalid = 1;
    @(posedge clk_main); while (!nl_i_dma_wready) @(posedge clk_main);
    @(negedge clk_main); nl_i_dma_wvalid = 0; nl_i_dma_bready = 1;
    @(posedge clk_main); while (!nl_i_dma_bvalid) @(posedge clk_main);
    check(nl_i_dma_bresp === exp, $sformatf("%0s got=%b exp=%b", tag, nl_i_dma_bresp, exp));
    @(negedge clk_main); nl_i_dma_bready = 0;
  end
endtask

task automatic dma_rd(input [31:0] addr, input [2:0] exp, input string tag);
  begin
    @(negedge clk_main);
    nl_i_dma_araddr = addr; nl_i_dma_arlen = 8'd0; nl_i_dma_arsize = 3'd3;
    nl_i_dma_arburst = 2'd1; nl_i_dma_arid = 4'd2; nl_i_dma_armmusid = 8'hA5;
    nl_i_dma_arvalid = 1;
    @(posedge clk_main); while (!nl_i_dma_arready) @(posedge clk_main);
    @(negedge clk_main); nl_i_dma_arvalid = 0; nl_i_dma_rready = 1;
    @(posedge clk_main); while (!nl_i_dma_rvalid) @(posedge clk_main);
    check(nl_i_dma_rresp === exp && nl_i_dma_rlast === 1'b1,
          $sformatf("%0s got=%b exp=%b", tag, nl_i_dma_rresp, exp));
    if (exp != 3'b000) check(nl_i_dma_rdata === 64'd0, $sformatf("%0s data=%h", tag, nl_i_dma_rdata));
    @(negedge clk_main); nl_i_dma_rready = 0;
  end
endtask

initial begin
  {init_b}
  reset_n = 0;
  repeat (6) @(negedge clk_main);
  reset_n = 1;
  repeat (4) @(negedge clk_main);
  dma_wr(32'h0000_0000, 3'b000, "MIXED_W_OKAY");
  dma_wr(32'h0000_0100, 3'b010, "MIXED_W_SLVERR");
  dma_wr(32'h0000_0200, 3'b011, "MIXED_W_DECERR");
  dma_wr(32'h0000_0300, 3'b010, "MIXED_W_TF_TO_SLVERR");
  dma_rd(32'h0000_0000, 3'b000, "MIXED_R_OKAY");
  dma_rd(32'h0000_0100, 3'b010, "MIXED_R_SLVERR");
  dma_rd(32'h0000_0200, 3'b011, "MIXED_R_DECERR");
  dma_rd(32'h0000_0300, 3'b010, "MIXED_R_TF_TO_SLVERR");
  $display("AXI5_MMU_MIXED_NOPRI ok");
  if (errors == 0) $display("CHECK_PASS");
  else $display("CHECK_FAIL: %0d errors", errors);
  $finish;
end
initial begin #1000000; $display("CHECK_FAIL: TIMEOUT"); $finish; end
endmodule
'''
    (work_b / 'tb.sv').write_text(tb_b)
    code_b = simulate(work_b, cache)
    log_b = (work_b / 'simulation.log').read_text()
    passed_b = code_b == 0 and 'CHECK_PASS' in log_b and 'CHECK_FAIL' not in log_b
    print(log_b[-3000:] if not passed_b else log_b.splitlines()[0])
    return 0 if passed_b else 1


def _parity_expr(chunks, odd, prefix=''):
    def part(bits):
        vec = ', '.join(f'{prefix}{name}[{i}]' for name, i in reversed(bits))
        return ('~^' if odd else '^') + '{' + vec + '}'
    return '{' + ', '.join(part(bits) for bits in reversed(chunks)) + '}'


def _mmu_check_plan(ports, stems):
    address_groups = (
        ('idchk', 'id idunq', 8), ('addrchk', 'addr', 8), ('lenchk', 'len', 0),
        ('ctlchk0', 'size burst lock prot', 0), ('ctlchk1', 'region cache qos', 0),
        ('ctlchk2', 'domain snoop', 0),
        ('mmuchk', 'mmuatst mmuflow mmusecsid mmussidv mmuvalid', 0),
        ('mmusidchk', 'mmusid', 8), ('mmussidchk', 'mmussid', 8),
    )
    channel_groups = {
        'aw': address_groups, 'ar': address_groups,
        'w': (('datachk', 'data', 8), ('strbchk', 'strb', 8), ('lastchk', 'last', 0)),
        'b': (('idchk', 'id idunq', 8), ('respchk', 'resp', 0)),
        'r': (('idchk', 'id idunq', 8), ('datachk', 'data', 8),
              ('respchk', 'resp', 0), ('lastchk', 'last', 0)),
    }
    pins = {p['name']: (p['width'], p['direction']) for p in ports}
    groups = {}
    for stem in stems:
        assert pins.get(stem + 'check_error') == (5, 'output'), stem
        for ch, defs in channel_groups.items():
            for suffix, signals, size in (*defs, ('validchk', 'valid', 0),
                                          ('readychk', 'ready', 0)):
                fields = [stem + ch + name for name in signals.split()
                          if stem + ch + name in pins]
                if not fields:
                    continue
                bits = [(f, i) for f in fields for i in range(pins[f][0])]
                chunks = [bits[i:i + size] for i in range(0, len(bits), size)] if size else [bits]
                name = stem + ch + suffix
                # IHI 0022 Issue L A16.2.3: absent BCOMP (Table A3.26) and absent AxMMUVALID on
                # v1/v2 ports (Table A13.2) contribute default value 1 to odd parity.
                absent_one = ((ch + suffix == 'brespchk') or
                              (suffix == 'mmuchk' and (stem + ch + 'mmuvalid') not in pins))
                odd = not absent_one
                assert pins.get(name) == (len(chunks), pins[fields[0]][1]), (name, pins.get(name))
                groups[name] = (chunks, fields, stem, ch, suffix in ('validchk', 'readychk'), odd)
    actual = {n for n in pins if re.search(r'chk[0-9]?$', n)}
    assert actual == set(groups), (actual - set(groups), set(groups) - actual)
    return pins, groups


def run_check(cli, base_work, cache):
    # All-MMU interface_check: all network covering v1, v2 (absent AxMMUVALID default 1) and v3
    # (present AxMMUVALID 0 and 1), multi-byte AxMMUSIDCHK/AxMMUSSIDCHK and 3-bit BRESPCHK/RRESPCHK.
    cfg = dict(
        schema_version=10, name='axi5_mmu_check', address_width=32, clock_gating=False,
        reset_ports=[dict(name='reset_n')],
        clock_domains=[dict(name='main', clock_port='clk_main', reset_port='reset_n')],
        initiators=[
            dict(name='sv1', clock_domain='main', protocol='axi5', data_width=32, id_width=4,
                 len_width=8, translation_target='tv2',
                 axi5=dict(untranslated='v1', sid_width=12, ssid_width=8, mmu_flow=True,
                           interface_check='all')),
            dict(name='sv2', clock_domain='main', protocol='axi5', data_width=32, id_width=4,
                 len_width=8, translation_target='tv2',
                 axi5=dict(untranslated='v2', sid_width=12, ssid_width=8, mmu_flow=True,
                           interface_check='all')),
            dict(name='sv3', clock_domain='main', protocol='axi5', data_width=32, id_width=4,
                 len_width=8, translation_target='tv3',
                 axi5=dict(untranslated='v3', sid_width=20, ssid_width=12, mmu_flow=True,
                           interface_check='all')),
        ],
        targets=[
            dict(name='tv2', clock_domain='main', protocol='axi5', data_width=32, id_width=6,
                 len_width=8, attributes='amba',
                 axi5=dict(untranslated='v2', sid_width=12, ssid_width=8, mmu_flow=True,
                           interface_check='all'),
                 mappings=[dict(base='0x0', size='0x10000', local_address='0x0')]),
            dict(name='tv3', clock_domain='main', protocol='axi5', data_width=32, id_width=6,
                 len_width=8, attributes='amba',
                 axi5=dict(untranslated='v3', sid_width=20, ssid_width=12, mmu_flow=True,
                           interface_check='all'),
                 mappings=[dict(base='0x10000', size='0x10000', local_address='0x0')]),
        ],
        transport=dict(data_width=32),
        connectivity=dict(sv1=['tv2'], sv2=['tv2'], sv3=['tv3']),
        output=dict(backend='verilog', language='verilog_2001'))
    work_live = base_work / 'check_live'
    ports = generate_network(cli, work_live, 'axi5_mmu_check', cfg)
    stems = ('nl_i_sv1_', 'nl_i_sv2_', 'nl_i_sv3_', 'nl_t_tv2_', 'nl_t_tv3_')
    pins, groups = _mmu_check_plan(ports, stems)

    # Explicit port assertions for MMU check groups and 3-bit BRESP/RRESP.
    for s in ('nl_i_sv1_', 'nl_i_sv2_', 'nl_t_tv2_'):
        for ch in ('aw', 'ar'):
            assert pins.get(s + ch + 'mmuchk')[0] == 1
            assert pins.get(s + ch + 'mmusidchk')[0] == 2
            assert pins.get(s + ch + 'mmussidchk')[0] == 1
            assert (s + ch + 'mmuvalid') not in pins
    for s in ('nl_i_sv3_', 'nl_t_tv3_'):
        for ch in ('aw', 'ar'):
            assert pins.get(s + ch + 'mmuchk')[0] == 1
            assert pins.get(s + ch + 'mmusidchk')[0] == 3
            assert pins.get(s + ch + 'mmussidchk')[0] == 2
            assert pins.get(s + ch + 'mmuvalid')[0] == 1
    for s in ('nl_i_sv2_', 'nl_i_sv3_', 'nl_t_tv2_', 'nl_t_tv3_'):
        assert pins[s + 'bresp'][0] == 3 and pins[s + 'brespchk'][0] == 1
        assert pins[s + 'rresp'][0] == 3 and pins[s + 'rrespchk'][0] == 1

    # Sub-test A: live traffic checking every outgoing check bit on every valid cycle, including
    # v1/v2 implicit AxMMUVALID=1, v3 AxMMUVALID=0/1, multi-byte SID/SSID and 3-bit TRANSFAULT.
    decls_a, inits_a, monitors_a = [], [], []
    for p in ports:
        name = p['name']
        if name == 'clk_main':
            continue
        if name in groups and p['direction'] == 'input':
            chunks, _, _, _, _, odd = groups[name]
            decls_a.append(f"wire [{p['width'] - 1}:0] {name} = {_parity_expr(chunks, odd)};")
        elif p['direction'] == 'input':
            decls_a.append(f"reg [{p['width'] - 1}:0] {name};")
            if name != 'reset_n':
                inits_a.append(f"{name} = 0;")
        else:
            decls_a.append(f"wire [{p['width'] - 1}:0] {name};")
            if name in groups:
                chunks, _, stem, ch, control, odd = groups[name]
                en = '1' if control else (stem + ch + 'valid')
                want = _parity_expr(chunks, odd)
                monitors_a.append(
                    f'if ({en}) check({name} === {want}, "OUT_PARITY {name}");')
    for s in stems:
        monitors_a.append(f'check({s}check_error === 5\'b0, "CLEAN_ERR {s}");')
    conn_a = ', '.join(f".{p['name']}({p['name']})" for p in ports)
    tb_live = f'''`timescale 1ns/1ps
module tb;
reg clk_main = 0;
always #5 clk_main = ~clk_main;
{chr(10).join(decls_a)}
nocloom_axi5_mmu_check dut({conn_a});
integer errors = 0;
integer v2_mmu_chk = 0, v3_mmu_v1_chk = 0, v3_mmu_v0_chk = 0;
integer bresp_tf_chk = 0, rresp_tf_chk = 0;

task automatic check(input ok, input string msg);
  if (!ok) begin errors = errors + 1; $display("CHECK_FAIL: %0s at %0t", msg, $time); end
endtask

always @(posedge clk_main) if (reset_n) begin
  {chr(10).join('  ' + m for m in monitors_a)}
  if (nl_t_tv2_awvalid || nl_t_tv2_arvalid) v2_mmu_chk = v2_mmu_chk + 1;
  if ((nl_t_tv3_awvalid && nl_t_tv3_awmmuvalid) || (nl_t_tv3_arvalid && nl_t_tv3_armmuvalid))
    v3_mmu_v1_chk = v3_mmu_v1_chk + 1;
  if ((nl_t_tv3_awvalid && !nl_t_tv3_awmmuvalid) || (nl_t_tv3_arvalid && !nl_t_tv3_armmuvalid))
    v3_mmu_v0_chk = v3_mmu_v0_chk + 1;
  if ((nl_i_sv2_bvalid && nl_i_sv2_bresp == 3'b101) || (nl_i_sv3_bvalid && nl_i_sv3_bresp == 3'b101))
    bresp_tf_chk = bresp_tf_chk + 1;
  if ((nl_i_sv2_rvalid && nl_i_sv2_rresp == 3'b101) || (nl_i_sv3_rvalid && nl_i_sv3_rresp == 3'b101))
    rresp_tf_chk = rresp_tf_chk + 1;
end

function automatic [2:0] code_for(input [31:0] a);
  case (a[11:8])
    4'h1: code_for = 3'b010;
    4'h2: code_for = 3'b011;
    4'h3: code_for = 3'b101;
    default: code_for = 3'b000;
  endcase
endfunction

// tv2 responders (v2, 3-bit resp)
initial begin
  integer k; reg [5:0] id; reg [7:0] len; reg [31:0] a;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_tv2_awready = 1;
    @(posedge clk_main); while (!nl_t_tv2_awvalid) @(posedge clk_main);
    a = nl_t_tv2_awaddr; len = nl_t_tv2_awlen; id = nl_t_tv2_awid;
    @(negedge clk_main); nl_t_tv2_awready = 0; nl_t_tv2_wready = 1;
    for (k = 0; k <= len; k = k + 1) begin
      @(posedge clk_main); while (!nl_t_tv2_wvalid) @(posedge clk_main);
    end
    @(negedge clk_main); nl_t_tv2_wready = 0;
    nl_t_tv2_bvalid = 1; nl_t_tv2_bid = id; nl_t_tv2_bresp = code_for(a);
    @(posedge clk_main); while (!nl_t_tv2_bready) @(posedge clk_main);
    @(negedge clk_main); nl_t_tv2_bvalid = 0;
  end
end
initial begin
  integer k; reg [5:0] id; reg [7:0] len; reg [31:0] a;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_tv2_arready = 1;
    @(posedge clk_main); while (!nl_t_tv2_arvalid) @(posedge clk_main);
    a = nl_t_tv2_araddr; len = nl_t_tv2_arlen; id = nl_t_tv2_arid;
    @(negedge clk_main); nl_t_tv2_arready = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_t_tv2_rvalid = 1; nl_t_tv2_rid = id; nl_t_tv2_rresp = code_for(a);
      nl_t_tv2_rdata = 32'h5200_0000 + k; nl_t_tv2_rlast = (k == len);
      @(posedge clk_main); while (!nl_t_tv2_rready) @(posedge clk_main);
      @(negedge clk_main); nl_t_tv2_rvalid = 0;
    end
  end
end

// tv3 responders (v3, 3-bit resp)
initial begin
  integer k; reg [5:0] id; reg [7:0] len; reg [31:0] a;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_tv3_awready = 1;
    @(posedge clk_main); while (!nl_t_tv3_awvalid) @(posedge clk_main);
    a = nl_t_tv3_awaddr; len = nl_t_tv3_awlen; id = nl_t_tv3_awid;
    @(negedge clk_main); nl_t_tv3_awready = 0; nl_t_tv3_wready = 1;
    for (k = 0; k <= len; k = k + 1) begin
      @(posedge clk_main); while (!nl_t_tv3_wvalid) @(posedge clk_main);
    end
    @(negedge clk_main); nl_t_tv3_wready = 0;
    nl_t_tv3_bvalid = 1; nl_t_tv3_bid = id; nl_t_tv3_bresp = code_for(a);
    @(posedge clk_main); while (!nl_t_tv3_bready) @(posedge clk_main);
    @(negedge clk_main); nl_t_tv3_bvalid = 0;
  end
end
initial begin
  integer k; reg [5:0] id; reg [7:0] len; reg [31:0] a;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_tv3_arready = 1;
    @(posedge clk_main); while (!nl_t_tv3_arvalid) @(posedge clk_main);
    a = nl_t_tv3_araddr; len = nl_t_tv3_arlen; id = nl_t_tv3_arid;
    @(negedge clk_main); nl_t_tv3_arready = 0;
    for (k = 0; k <= len; k = k + 1) begin
      nl_t_tv3_rvalid = 1; nl_t_tv3_rid = id; nl_t_tv3_rresp = code_for(a);
      nl_t_tv3_rdata = 32'h5300_0000 + k; nl_t_tv3_rlast = (k == len);
      @(posedge clk_main); while (!nl_t_tv3_rready) @(posedge clk_main);
      @(negedge clk_main); nl_t_tv3_rvalid = 0;
    end
  end
end

task automatic sv1_tx(input [31:0] a, input sec, input [11:0] sid, input ssidv, input [7:0] ssid, input atst);
  begin
    @(negedge clk_main);
    nl_i_sv1_awaddr = a; nl_i_sv1_awlen = 0; nl_i_sv1_awsize = 3'd2; nl_i_sv1_awburst = 2'd1;
    nl_i_sv1_awmmusecsid = sec; nl_i_sv1_awmmusid = sid; nl_i_sv1_awmmussidv = ssidv;
    nl_i_sv1_awmmussid = ssid; nl_i_sv1_awmmuatst = atst; nl_i_sv1_awvalid = 1;
    @(posedge clk_main); while (!nl_i_sv1_awready) @(posedge clk_main);
    @(negedge clk_main); nl_i_sv1_awvalid = 0;
    nl_i_sv1_wdata = 32'h1111_2222; nl_i_sv1_wstrb = 4'hF; nl_i_sv1_wlast = 1; nl_i_sv1_wvalid = 1;
    @(posedge clk_main); while (!nl_i_sv1_wready) @(posedge clk_main);
    @(negedge clk_main); nl_i_sv1_wvalid = 0; nl_i_sv1_bready = 1;
    @(posedge clk_main); while (!nl_i_sv1_bvalid) @(posedge clk_main);
    @(negedge clk_main); nl_i_sv1_bready = 0;

    nl_i_sv1_araddr = a; nl_i_sv1_arlen = 0; nl_i_sv1_arsize = 3'd2; nl_i_sv1_arburst = 2'd1;
    nl_i_sv1_armmusecsid = sec; nl_i_sv1_armmusid = sid; nl_i_sv1_armmussidv = ssidv;
    nl_i_sv1_armmussid = ssid; nl_i_sv1_armmuatst = atst; nl_i_sv1_arvalid = 1;
    @(posedge clk_main); while (!nl_i_sv1_arready) @(posedge clk_main);
    @(negedge clk_main); nl_i_sv1_arvalid = 0; nl_i_sv1_rready = 1;
    @(posedge clk_main); while (!nl_i_sv1_rvalid) @(posedge clk_main);
    @(negedge clk_main); nl_i_sv1_rready = 0;
  end
endtask

task automatic sv2_tx(input [31:0] a, input sec, input [11:0] sid, input ssidv, input [7:0] ssid,
                      input [1:0] flow, input [2:0] exp_resp);
  begin
    @(negedge clk_main);
    nl_i_sv2_awaddr = a; nl_i_sv2_awlen = 0; nl_i_sv2_awsize = 3'd2; nl_i_sv2_awburst = 2'd1;
    nl_i_sv2_awmmusecsid = sec; nl_i_sv2_awmmusid = sid; nl_i_sv2_awmmussidv = ssidv;
    nl_i_sv2_awmmussid = ssid; nl_i_sv2_awmmuflow = flow; nl_i_sv2_awvalid = 1;
    @(posedge clk_main); while (!nl_i_sv2_awready) @(posedge clk_main);
    @(negedge clk_main); nl_i_sv2_awvalid = 0;
    nl_i_sv2_wdata = 32'h2222_3333; nl_i_sv2_wstrb = 4'hF; nl_i_sv2_wlast = 1; nl_i_sv2_wvalid = 1;
    @(posedge clk_main); while (!nl_i_sv2_wready) @(posedge clk_main);
    @(negedge clk_main); nl_i_sv2_wvalid = 0; nl_i_sv2_bready = 1;
    @(posedge clk_main); while (!nl_i_sv2_bvalid) @(posedge clk_main);
    check(nl_i_sv2_bresp === exp_resp, $sformatf("SV2_W got=%b exp=%b", nl_i_sv2_bresp, exp_resp));
    @(negedge clk_main); nl_i_sv2_bready = 0;

    nl_i_sv2_araddr = a; nl_i_sv2_arlen = 0; nl_i_sv2_arsize = 3'd2; nl_i_sv2_arburst = 2'd1;
    nl_i_sv2_armmusecsid = sec; nl_i_sv2_armmusid = sid; nl_i_sv2_armmussidv = ssidv;
    nl_i_sv2_armmussid = ssid; nl_i_sv2_armmuflow = flow; nl_i_sv2_arvalid = 1;
    @(posedge clk_main); while (!nl_i_sv2_arready) @(posedge clk_main);
    @(negedge clk_main); nl_i_sv2_arvalid = 0; nl_i_sv2_rready = 1;
    @(posedge clk_main); while (!nl_i_sv2_rvalid) @(posedge clk_main);
    check(nl_i_sv2_rresp === exp_resp, $sformatf("SV2_R got=%b exp=%b", nl_i_sv2_rresp, exp_resp));
    @(negedge clk_main); nl_i_sv2_rready = 0;
  end
endtask

task automatic sv3_tx(input [31:0] a, input mmuv, input sec, input [19:0] sid, input ssidv,
                      input [11:0] ssid, input [1:0] flow, input [2:0] exp_resp);
  begin
    @(negedge clk_main);
    nl_i_sv3_awaddr = a; nl_i_sv3_awlen = 0; nl_i_sv3_awsize = 3'd2; nl_i_sv3_awburst = 2'd1;
    nl_i_sv3_awmmuvalid = mmuv; nl_i_sv3_awmmusecsid = sec; nl_i_sv3_awmmusid = sid;
    nl_i_sv3_awmmussidv = ssidv; nl_i_sv3_awmmussid = ssid; nl_i_sv3_awmmuflow = flow;
    nl_i_sv3_awvalid = 1;
    @(posedge clk_main); while (!nl_i_sv3_awready) @(posedge clk_main);
    @(negedge clk_main); nl_i_sv3_awvalid = 0;
    nl_i_sv3_wdata = 32'h3333_4444; nl_i_sv3_wstrb = 4'hF; nl_i_sv3_wlast = 1; nl_i_sv3_wvalid = 1;
    @(posedge clk_main); while (!nl_i_sv3_wready) @(posedge clk_main);
    @(negedge clk_main); nl_i_sv3_wvalid = 0; nl_i_sv3_bready = 1;
    @(posedge clk_main); while (!nl_i_sv3_bvalid) @(posedge clk_main);
    check(nl_i_sv3_bresp === exp_resp, $sformatf("SV3_W got=%b exp=%b", nl_i_sv3_bresp, exp_resp));
    @(negedge clk_main); nl_i_sv3_bready = 0;

    nl_i_sv3_araddr = a; nl_i_sv3_arlen = 0; nl_i_sv3_arsize = 3'd2; nl_i_sv3_arburst = 2'd1;
    nl_i_sv3_armmuvalid = mmuv; nl_i_sv3_armmusecsid = sec; nl_i_sv3_armmusid = sid;
    nl_i_sv3_armmussidv = ssidv; nl_i_sv3_armmussid = ssid; nl_i_sv3_armmuflow = flow;
    nl_i_sv3_arvalid = 1;
    @(posedge clk_main); while (!nl_i_sv3_arready) @(posedge clk_main);
    @(negedge clk_main); nl_i_sv3_arvalid = 0; nl_i_sv3_rready = 1;
    @(posedge clk_main); while (!nl_i_sv3_rvalid) @(posedge clk_main);
    check(nl_i_sv3_rresp === exp_resp, $sformatf("SV3_R got=%b exp=%b", nl_i_sv3_rresp, exp_resp));
    @(negedge clk_main); nl_i_sv3_rready = 0;
  end
endtask

initial begin
  {chr(10).join('  ' + x for x in inits_a)}
  reset_n = 0;
  repeat (6) @(negedge clk_main);
  reset_n = 1;
  repeat (4) @(negedge clk_main);

  sv1_tx(32'h0000_0000, 1'b0, 12'h001, 1'b0, 8'h00, 1'b0);
  sv1_tx(32'h0000_0100, 1'b1, 12'hA5A, 1'b1, 8'h5A, 1'b1);
  sv1_tx(32'h0000_0200, 1'b0, 12'hFFF, 1'b1, 8'hFF, 1'b1);

  sv2_tx(32'h0000_0000, 1'b0, 12'h123, 1'b0, 8'h01, 2'd0, 3'b000);
  sv2_tx(32'h0000_0100, 1'b1, 12'h456, 1'b1, 8'h80, 2'd1, 3'b010);
  sv2_tx(32'h0000_0200, 1'b0, 12'h789, 1'b1, 8'hA5, 2'd2, 3'b011);
  sv2_tx(32'h0000_0300, 1'b1, 12'hF0F, 1'b1, 8'hFF, 2'd3, 3'b101);

  sv3_tx(32'h0001_0000, 1'b1, 1'b0, 20'h00001, 1'b0, 12'h001, 2'd0, 3'b000);
  sv3_tx(32'h0001_0100, 1'b1, 1'b1, 20'h00100, 1'b1, 12'h100, 2'd1, 3'b010);
  sv3_tx(32'h0001_0200, 1'b1, 1'b0, 20'h80000, 1'b1, 12'h800, 2'd2, 3'b011);
  sv3_tx(32'h0001_0300, 1'b1, 1'b1, 20'hA5A5A, 1'b1, 12'hA5A, 2'd3, 3'b101);
  sv3_tx(32'h0001_0000, 1'b0, 1'b0, 20'h5A5A5, 1'b0, 12'h5A5, 2'd0, 3'b000);
  sv3_tx(32'h0001_0300, 1'b0, 1'b1, 20'hFFFFF, 1'b1, 12'hFFF, 2'd3, 3'b010);

  check(v2_mmu_chk >= 4, "V2_MMUCHK_RAN");
  check(v3_mmu_v1_chk >= 4 && v3_mmu_v0_chk >= 2, "V3_MMUCHK_RAN");
  check(bresp_tf_chk >= 2 && rresp_tf_chk >= 2, "RESP3_TF_CHK_RAN");
  $display("AXI5_MMU_CHECK_LIVE v2=%0d v3_v1=%0d v3_v0=%0d tf_b=%0d tf_r=%0d",
           v2_mmu_chk, v3_mmu_v1_chk, v3_mmu_v0_chk, bresp_tf_chk, rresp_tf_chk);
  if (errors == 0) $display("CHECK_PASS");
  else $display("CHECK_FAIL: %0d errors", errors);
  $finish;
end
initial begin #1000000; $display("CHECK_FAIL: TIMEOUT"); $finish; end
endmodule
'''
    (work_live / 'tb.sv').write_text(tb_live)
    code_a = simulate(work_live, cache)
    log_a = (work_live / 'simulation.log').read_text()
    if code_a != 0 or 'CHECK_PASS' not in log_a or 'CHECK_FAIL' in log_a:
        print(log_a[-3000:])
        return 1
    print(log_a.splitlines()[0])

    # Sub-test B: single-bit fault injection on every inbound MMU and 3-bit RESP bit and check bit.
    work_fault = base_work / 'check_faults'
    work_fault.mkdir(parents=True, exist_ok=True)
    (work_fault / 'network.v').write_text((work_live / 'network.v').read_text())
    channels = ('aw', 'w', 'b', 'ar', 'r')
    inputs = {n: w for n, (w, d) in pins.items() if d == 'input' and n.startswith('nl_')}
    codes = {n: i for i, n in enumerate(inputs)}
    decls_b, inits_b = [], []
    for pin, (size, direction) in pins.items():
        if pin in inputs:
            code = codes[pin]
            if pin in groups:
                chunks, _, _, _, _, odd = groups[pin]
                decls_b.append(
                    f"wire [{size - 1}:0] good_{pin} = {_parity_expr(chunks, odd, 'good_')};")
            else:
                decls_b.append(f"reg [{size - 1}:0] good_{pin};")
                inits_b.append(f"good_{pin} = 0;")
            decls_b.append(
                f"wire [{size - 1}:0] {pin} = good_{pin} ^ "
                f"((fault_pin == {code}) ? ({size}'d1 << fault_bit) : 0);")
        elif direction == 'output':
            decls_b.append(f"wire [{size - 1}:0] {pin};")
    target_suffixes = ('mmuchk', 'mmusidchk', 'mmussidchk', 'respchk')
    cases = []
    for gname, (_, fields, stem, ch, control, _) in groups.items():
        if pins[gname][1] != 'input':
            continue
        if not any(gname.endswith(sfx) for sfx in target_suffixes):
            continue
        ch_idx = channels.index(ch)
        others = ' && '.join(f'{o}check_error === 0' for o in stems if o != stem)
        for pin in (*fields, gname):
            for bit in range(inputs[pin]):
                label = f'{pin}[{bit}]'
                cases.append(' '.join([
                    'new_case();',
                    '@(negedge clk_main);',
                    f'fault_pin = {codes[pin]}; fault_bit = {bit};',
                    f'@(posedge clk_main); #1; check({stem}check_error === 0 && {others}, "QUIET {label}");',
                    f'@(negedge clk_main); good_{stem}{ch}valid = 1;',
                    f'@(posedge clk_main); #1; check({stem}check_error === 5\'d{1 << ch_idx} && {others}, "MISSED {label}");',
                ]))
    quiet_all = ' && '.join(f'{s}check_error === 0' for s in stems)
    tb_fault = f'''`timescale 1ns/1ps
module tb;
reg clk_main = 0, reset_n = 0;
always #5 clk_main = ~clk_main;
integer fault_pin = -1, fault_bit = 0, errors = 0;
{chr(10).join(decls_b)}
nocloom_axi5_mmu_check dut({conn_a});
task automatic check(input ok, input string msg);
  if (!ok) begin errors = errors + 1; $display("CHECK_FAIL: %0s at %0t", msg, $time); end
endtask
task automatic new_case;
  begin
    reset_n = 0; fault_pin = -1; fault_bit = 0;
    {' '.join(inits_b)}
    @(negedge clk_main); @(negedge clk_main);
    check({quiet_all}, "RESET");
    reset_n = 1;
    @(negedge clk_main); @(negedge clk_main);
    check({quiet_all}, "IDLE");
  end
endtask
initial begin
  {chr(10).join('  ' + c for c in cases)}
  $display("AXI5_MMU_CHECK_FAULTS bits={len(cases)}");
  if (errors == 0) $display("CHECK_PASS");
  else $display("CHECK_FAIL: %0d errors", errors);
  $finish;
end
initial begin #5000000; $display("CHECK_FAIL: TIMEOUT"); $finish; end
endmodule
'''
    (work_fault / 'tb.sv').write_text(tb_fault)
    code_b = simulate(work_fault, cache)
    log_b = (work_fault / 'simulation.log').read_text()
    passed_b = code_b == 0 and 'CHECK_PASS' in log_b and 'CHECK_FAIL' not in log_b
    print(log_b[-3000:] if not passed_b else log_b.splitlines()[0])
    return 0 if passed_b else 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--cli', required=True)
    ap.add_argument('--work', required=True)
    ap.add_argument('--mode', choices=('carry', 'clocked', 'routing', 'fault', 'check'),
                    required=True)
    ap.add_argument('--seed', type=int, default=11)
    args = ap.parse_args()
    base = Path(args.work).resolve()
    base.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix='run-', dir=base))
    cache = base / 'compiled'
    if args.mode in ('carry', 'clocked'):
        return run_carry(args.cli, work, cache, args.mode == 'clocked', args.seed)
    if args.mode == 'routing':
        return run_routing(args.cli, work, cache)
    if args.mode == 'check':
        return run_check(args.cli, work, cache)
    return run_fault(args.cli, work, cache)


if __name__ == '__main__':
    raise SystemExit(main())
