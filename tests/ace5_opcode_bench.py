"""End-to-end RTL verification of the extended ACE5-Lite opcodes and conversions.

Modes:
  opcodes  : Every extended opcode at supporting, non-supporting, packet-cut, AXI4, APB4,
             translation and timeout targets; byte-accurate WriteZero memory checks;
             dataless WVALID/WREADY non-consumption; exclusive preservation; AWIDUNQ;
             malformed request and partial WriteDeferrable WSTRB SLVERR checks.
  bits_cdc : Walking-bit checks of AWCMO, AWSTASHNID/NIDEN and AWSTASHLPID/LPIDEN across
             128->32 and 32->128 width conversion and an async clock crossing, plus
             RRESP PREFETCHED merging and clamping, and cross-width WriteZero expansion.
  persist  : Two-part Persist B merging (combined, Comp-first, Persist-first, error on
             either part, interleaved multi-outstanding) on fields and pooled target IDs,
             plus AR CleanSharedPersist and persist-disabled rejections.
  check    : interface_check: all clean traffic and fault injection on AWCTLCHK3,
             AWSTASHNIDCHK, AWSTASHLPIDCHK, BRESPCHK (with BPERSIST) and RRESPCHK.
  shareable_cache : ReadShared, ReadClean, WriteBackFull, WriteEvictFull, WriteNoSnoopFull
             under shareable_cache, OKAYDIRTY data preservation across 128->32 downsize
             and clamping at plain initiators, and cutting-pair conversions.
"""

import argparse
import json
import subprocess
import tempfile
from pathlib import Path

from cross_hardware_sim import simulate
from sim_engine import generated_rtl

MODES = ("opcodes", "bits_cdc", "persist", "check", "shareable_cache")


def generate_network(cli, work, name, cfg):
    work.mkdir(parents=True, exist_ok=True)
    yaml_path = work / f"{name}.yaml"
    yaml_path.write_text(json.dumps(cfg, indent=1) + "\n")
    out = work / "generated"
    proc = subprocess.run(
        [str(cli), "generate", str(yaml_path), "--out-dir", str(out)],
        capture_output=True,
        text=True,
        timeout=600,
    )
    if proc.returncode:
        raise RuntimeError(f"generate failed for {name}:\n{proc.stderr}")
    mapping = json.loads((out / f"nocloom_{name}.map.json").read_text())
    rtl = generated_rtl(out / f"nocloom_{name}.v")
    (work / "network.v").write_text(rtl)
    return mapping["ports"]


def sv_decls(ports, clocks=("clk_main",), derived=None):
    derived = derived or {}
    decls, inits = [], []
    for p in ports:
        name = p["name"]
        if name in clocks:
            continue
        if name in derived:
            decls.append(f"wire [{p['width'] - 1}:0] {name} = {derived[name]};")
        elif p["direction"] == "input":
            decls.append(f"reg [{p['width'] - 1}:0] {name};")
            if name != "reset_n":
                inits.append(f"{name} = 0;")
        else:
            decls.append(f"wire [{p['width'] - 1}:0] {name};")
    conn = ", ".join(f".{p['name']}({p['name']})" for p in ports)
    return "\n".join(decls), " ".join(inits), conn


def run_sim(work, cache, tb_text, pass_tag):
    (work / "tb.sv").write_text(tb_text)
    rc = simulate(work, cache)
    log = (work / "simulation.log").read_text()
    if rc != 0 or pass_tag not in log or "CHECK_FAIL" in log:
        print(log[-4000:])
        return 1
    for line in log.splitlines():
        if pass_tag in line:
            print(line)
            break
    return 0


def full_axi5(with_untrans=True, unique_id=False):
    d = dict(
        shareable=True,
        read_snoop_width=4,
        write_snoop_width=5,
        cmo_on_read=True,
        cmo_on_write=True,
        write_plus_cmo=True,
        persist_cmo=True,
        cache_stash="full",
        stash_nid=True,
        stash_lpid=True,
        prefetch=True,
        write_zero=True,
        write_no_snoop_full=True,
        invalidate_hint=True,
        deallocation=True,
        write_deferrable=True,
    )
    if with_untrans:
        d.update(
            untranslated="v3",
            sid_width=8,
            unstash_translation=True,
        )
    if unique_id:
        d["unique_id"] = True
    return d


# ---------------------------------------------------------------------------
# Mode opcodes: complete opcode matrix, conversions, WriteZero memory, errors
# ---------------------------------------------------------------------------


def run_opcodes(cli, work, cache):
    cfg = dict(
        schema_version=10,
        name="ace5_op_matrix",
        address_width=32,
        clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n")],
        initiators=[
            dict(
                name="cpu",
                clock_domain="main",
                protocol="ace5_lite",
                data_width=64,
                id_width=2,
                len_width=8,
                translation_target="full",
                axi5=full_axi5(with_untrans=True),
            ),
            dict(
                name="cpu_tr",
                clock_domain="main",
                protocol="ace5_lite",
                data_width=64,
                id_width=2,
                len_width=8,
                translation_target="plain_tr",
                axi5=dict(
                    shareable=True,
                    write_snoop_width=5,
                    cache_stash="full",
                    untranslated="v3",
                    sid_width=8,
                    unstash_translation=True,
                ),
            ),
        ],
        targets=[
            dict(
                name="full",
                clock_domain="main",
                protocol="ace5_lite",
                data_width=64,
                id_width=5,
                len_width=8,
                attributes="amba",
                axi5=full_axi5(with_untrans=True, unique_id=True),
                mappings=[dict(base="0x00010000", size="0x10000", local_address="0x0")],
            ),
            dict(
                name="plain_ace",
                clock_domain="main",
                protocol="ace5_lite",
                data_width=64,
                id_width=5,
                len_width=8,
                exclusive="network",
                attributes="amba",
                mappings=[dict(base="0x00020000", size="0x10000", local_address="0x0")],
            ),
            dict(
                name="cut_full",
                clock_domain="main",
                protocol="ace5_lite",
                data_width=64,
                id_width=5,
                len_width=8,
                exclusive="network",
                attributes="amba",
                axi5=full_axi5(with_untrans=False),
                mappings=[dict(base="0x00030000", size="0x10000", local_address="0x0")],
            ),
            dict(
                name="axi4_mem",
                clock_domain="main",
                protocol="axi4",
                data_width=32,
                id_width=5,
                len_width=8,
                attributes="amba",
                mappings=[dict(base="0x00040000", size="0x10000", local_address="0x0")],
            ),
            dict(
                name="apb_mem",
                clock_domain="main",
                protocol="apb4",
                data_width=32,
                attributes="amba",
                mappings=[dict(base="0x00050000", size="0x10000", local_address="0x0")],
            ),
            dict(
                name="plain_tr",
                clock_domain="main",
                protocol="axi5",
                data_width=64,
                id_width=5,
                len_width=8,
                attributes="amba",
                axi5=dict(untranslated="v3", sid_width=8),
                mappings=[dict(base="0x00060000", size="0x10000", local_address="0x0")],
            ),
            dict(
                name="hang_def",
                clock_domain="main",
                protocol="ace5_lite",
                data_width=64,
                id_width=5,
                len_width=8,
                attributes="amba",
                timeout=dict(cycles=16, on_expiry="error"),
                axi5=dict(
                    shareable=True,
                    write_snoop_width=5,
                    write_deferrable=True,
                ),
                mappings=[dict(base="0x00070000", size="0x10000", local_address="0x0")],
            ),
        ],
        transport=dict(
            data_width=64,
            packet_limits=[dict(source="cpu", target="cut_full", max_bytes=32)],
        ),
        connectivity="all",
        output=dict(backend="verilog", language="verilog_2001"),
    )
    ports = generate_network(cli, work, "ace5_op_matrix", cfg)
    decls, inits, conn = sv_decls(ports)
    tb = f'''`timescale 1ns/1ps
module tb;
reg clk_main = 0;
always #5 clk_main = ~clk_main;
{decls}
nocloom_ace5_op_matrix dut({conn});

integer errors = 0;
task automatic check(input ok, input string msg);
  if (!ok) begin
    errors = errors + 1;
    $display("CHECK_FAIL: %0s at %0t", msg, $time);
  end
endtask

// ---- Target counters & last-captured attributes ----
integer full_aw_cnt = 0, full_w_cnt = 0, full_ar_cnt = 0;
reg [31:0] full_last_awaddr; reg [7:0] full_last_awlen; reg [2:0] full_last_awsize;
reg [1:0] full_last_awburst, full_last_awdomain, full_last_awcmo;
reg [4:0] full_last_awsnoop; reg full_last_awidunq, full_last_awmmuvalid;
reg [10:0] full_last_nid; reg full_last_niden;
reg [4:0] full_last_lpid; reg full_last_lpiden;
reg [3:0] full_last_arsnoop; reg [7:0] full_last_arlen; reg [2:0] full_last_arsize;
reg [1:0] full_last_ardomain;
reg [2:0] full_next_bresp = 3'd0;
reg [2:0] full_next_rresp = 3'd0;
integer full_last_wbeats = 0;

integer pace_aw_cnt = 0, pace_ar_cnt = 0;
reg [3:0] pace_last_awsnoop, pace_last_arsnoop;
reg [1:0] pace_last_awdomain;
reg [7:0] pace_mem [0:255];

integer cut_aw_cnt = 0;
reg [4:0] cut_snoop_log [0:7];
reg [1:0] cut_cmo_log [0:7];
reg [10:0] cut_nid_log [0:7];
reg cut_niden_log [0:7];
reg [4:0] cut_lpid_log [0:7];
reg cut_lpiden_log [0:7];

integer axi4_aw_cnt = 0, axi4_ar_cnt = 0;
reg [7:0] axi4_mem [0:255];

integer apb_wr_cnt = 0, apb_rd_cnt = 0;
reg [7:0] apb_mem [0:255];

integer plain_tr_aw_cnt = 0;
integer hang_aw_cnt = 0;

// ---- Helper: is a full-target AWSNOOP dataless? ----
function automatic bit is_full_dataless(input [4:0] snp);
  is_full_dataless = (snp == 5'd6) || (snp == 5'd7) || (snp == 5'd12) || (snp == 5'd13) ||
                     (snp == 5'd14) || (snp == 5'd15) || (snp == 5'd17) || (snp == 5'd18);
endfunction

// ---- Target 0: full (supports every extended opcode + unique_id + translation) ----
initial begin : tgt_full_w
  reg [4:0] id, snp; reg [1:0] cmo; integer rem, bcnt;
  nl_t_full_awready = 0; nl_t_full_wready = 0; nl_t_full_bvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_full_awready = 1;
    @(posedge clk_main); while (!nl_t_full_awvalid) @(posedge clk_main);
    id = nl_t_full_awid; snp = nl_t_full_awsnoop; cmo = nl_t_full_awcmo;
    full_last_awaddr = nl_t_full_awaddr; full_last_awlen = nl_t_full_awlen;
    full_last_awsize = nl_t_full_awsize; full_last_awburst = nl_t_full_awburst;
    full_last_awdomain = nl_t_full_awdomain; full_last_awsnoop = snp;
    full_last_awcmo = cmo; full_last_awidunq = nl_t_full_awidunq;
    full_last_awmmuvalid = nl_t_full_awmmuvalid;
    full_last_nid = nl_t_full_awstashnid; full_last_niden = nl_t_full_awstashniden;
    full_last_lpid = nl_t_full_awstashlpid; full_last_lpiden = nl_t_full_awstashlpiden;
    full_aw_cnt = full_aw_cnt + 1;
    rem = nl_t_full_awlen + 1;
    @(negedge clk_main); nl_t_full_awready = 0;
    bcnt = 0;
    if (!is_full_dataless(snp)) begin
      nl_t_full_wready = 1;
      while (bcnt < rem) begin
        @(posedge clk_main);
        if (nl_t_full_wvalid) begin
          bcnt = bcnt + 1;
          full_w_cnt = full_w_cnt + 1;
          check(nl_t_full_wlast == (bcnt == rem), "FULL_WLAST");
        end
      end
      @(negedge clk_main); nl_t_full_wready = 0;
    end else begin
      @(posedge clk_main);
      check(!nl_t_full_wvalid, "FULL_DATALESS_NO_W");
    end
    full_last_wbeats = bcnt;
    @(negedge clk_main);
    nl_t_full_bid = id; nl_t_full_bresp = full_next_bresp;
    nl_t_full_bcomp = 1'b1;
    nl_t_full_bpersist = ((snp == 5'd6 || snp == 5'd10 || snp == 5'd11) && cmo[1]);
    nl_t_full_bvalid = 1;
    @(posedge clk_main); while (!nl_t_full_bready) @(posedge clk_main);
    @(negedge clk_main); nl_t_full_bvalid = 0;
  end
end

initial begin : tgt_full_r
  reg [4:0] id; reg [3:0] snp; integer beats, i;
  nl_t_full_arready = 0; nl_t_full_rvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_full_arready = 1;
    @(posedge clk_main); while (!nl_t_full_arvalid) @(posedge clk_main);
    id = nl_t_full_arid; snp = nl_t_full_arsnoop;
    full_last_arsnoop = snp; full_last_arlen = nl_t_full_arlen;
    full_last_arsize = nl_t_full_arsize; full_last_ardomain = nl_t_full_ardomain;
    full_ar_cnt = full_ar_cnt + 1;
    beats = (snp == 4'd8 || snp == 4'd9 || snp == 4'd10 || snp == 4'd13) ? 1 : (nl_t_full_arlen + 1);
    @(negedge clk_main); nl_t_full_arready = 0;
    for (i = 0; i < beats; i = i + 1) begin
      @(negedge clk_main);
      nl_t_full_rid = id; nl_t_full_rdata = 64'h55aa_0000_0000_0000 | i;
      nl_t_full_rresp = full_next_rresp; nl_t_full_rlast = (i == beats - 1);
      nl_t_full_rvalid = 1;
      @(posedge clk_main); while (!nl_t_full_rready) @(posedge clk_main);
      @(negedge clk_main); nl_t_full_rvalid = 0;
    end
  end
end

// ---- Target 1: plain_ace (64b byte-accurate memory, NO extended opcodes) ----
initial begin : tgt_pace_w
  reg [4:0] id; reg [31:0] addr; integer rem, i, lane;
  nl_t_plain_ace_awready = 0; nl_t_plain_ace_wready = 0; nl_t_plain_ace_bvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_plain_ace_awready = 1;
    @(posedge clk_main); while (!nl_t_plain_ace_awvalid) @(posedge clk_main);
    id = nl_t_plain_ace_awid; addr = nl_t_plain_ace_awaddr; rem = nl_t_plain_ace_awlen + 1;
    pace_last_awsnoop = nl_t_plain_ace_awsnoop;
    pace_last_awdomain = nl_t_plain_ace_awdomain;
    pace_aw_cnt = pace_aw_cnt + 1;
    @(negedge clk_main); nl_t_plain_ace_awready = 0; nl_t_plain_ace_wready = 1;
    for (i = 0; i < rem; i = i + 1) begin
      @(posedge clk_main); while (!nl_t_plain_ace_wvalid) @(posedge clk_main);
      for (lane = 0; lane < 8; lane = lane + 1)
        if (nl_t_plain_ace_wstrb[lane] && (addr + i * 8 + lane) < 256)
          pace_mem[addr + i * 8 + lane] = nl_t_plain_ace_wdata[lane*8 +: 8];
    end
    @(negedge clk_main); nl_t_plain_ace_wready = 0;
    nl_t_plain_ace_bid = id; nl_t_plain_ace_bresp = 2'd0; nl_t_plain_ace_bvalid = 1;
    @(posedge clk_main); while (!nl_t_plain_ace_bready) @(posedge clk_main);
    @(negedge clk_main); nl_t_plain_ace_bvalid = 0;
  end
end

initial begin : tgt_pace_r
  reg [4:0] id; reg [31:0] addr; integer rem, i, lane; reg [63:0] wd;
  nl_t_plain_ace_arready = 0; nl_t_plain_ace_rvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_plain_ace_arready = 1;
    @(posedge clk_main); while (!nl_t_plain_ace_arvalid) @(posedge clk_main);
    id = nl_t_plain_ace_arid; addr = nl_t_plain_ace_araddr; rem = nl_t_plain_ace_arlen + 1;
    pace_last_arsnoop = nl_t_plain_ace_arsnoop;
    pace_ar_cnt = pace_ar_cnt + 1;
    @(negedge clk_main); nl_t_plain_ace_arready = 0;
    for (i = 0; i < rem; i = i + 1) begin
      wd = 64'd0;
      for (lane = 0; lane < 8; lane = lane + 1)
        if ((addr + i * 8 + lane) < 256)
          wd[lane*8 +: 8] = pace_mem[addr + i * 8 + lane];
      @(negedge clk_main);
      nl_t_plain_ace_rid = id; nl_t_plain_ace_rdata = wd;
      nl_t_plain_ace_rresp = 2'd0; nl_t_plain_ace_rlast = (i == rem - 1);
      nl_t_plain_ace_rvalid = 1;
      @(posedge clk_main); while (!nl_t_plain_ace_rready) @(posedge clk_main);
      @(negedge clk_main); nl_t_plain_ace_rvalid = 0;
    end
  end
end

// ---- Target 2: cut_full (logs each split packet's opcode and attributes) ----
initial begin : tgt_cut_w
  reg [4:0] id, snp; reg [1:0] cmo; integer rem, i;
  nl_t_cut_full_awready = 0; nl_t_cut_full_wready = 0; nl_t_cut_full_bvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_cut_full_awready = 1;
    @(posedge clk_main); while (!nl_t_cut_full_awvalid) @(posedge clk_main);
    id = nl_t_cut_full_awid; snp = nl_t_cut_full_awsnoop; cmo = nl_t_cut_full_awcmo;
    rem = nl_t_cut_full_awlen + 1;
    if (cut_aw_cnt < 8) begin
      cut_snoop_log[cut_aw_cnt] = snp;
      cut_cmo_log[cut_aw_cnt] = cmo;
      cut_nid_log[cut_aw_cnt] = nl_t_cut_full_awstashnid;
      cut_niden_log[cut_aw_cnt] = nl_t_cut_full_awstashniden;
      cut_lpid_log[cut_aw_cnt] = nl_t_cut_full_awstashlpid;
      cut_lpiden_log[cut_aw_cnt] = nl_t_cut_full_awstashlpiden;
    end
    cut_aw_cnt = cut_aw_cnt + 1;
    @(negedge clk_main); nl_t_cut_full_awready = 0;
    if (!is_full_dataless(snp)) begin
      nl_t_cut_full_wready = 1;
      for (i = 0; i < rem; i = i + 1) begin
        @(posedge clk_main); while (!nl_t_cut_full_wvalid) @(posedge clk_main);
      end
      @(negedge clk_main); nl_t_cut_full_wready = 0;
    end else begin
      @(posedge clk_main);
      check(!nl_t_cut_full_wvalid, "CUT_DATALESS_NO_W");
      @(negedge clk_main);  // drive B away from the sampling edge
    end
    nl_t_cut_full_bid = id; nl_t_cut_full_bresp = 3'd0;
    nl_t_cut_full_bcomp = 1'b1;
    nl_t_cut_full_bpersist = ((snp == 5'd6 || snp == 5'd10 || snp == 5'd11) && cmo[1]);
    nl_t_cut_full_bvalid = 1;
    @(posedge clk_main); while (!nl_t_cut_full_bready) @(posedge clk_main);
    @(negedge clk_main); nl_t_cut_full_bvalid = 0;
  end
end

initial begin : tgt_cut_r
  reg [4:0] id; integer rem, i;
  nl_t_cut_full_arready = 0; nl_t_cut_full_rvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_cut_full_arready = 1;
    @(posedge clk_main); while (!nl_t_cut_full_arvalid) @(posedge clk_main);
    id = nl_t_cut_full_arid; rem = nl_t_cut_full_arlen + 1;
    @(negedge clk_main); nl_t_cut_full_arready = 0;
    for (i = 0; i < rem; i = i + 1) begin
      @(negedge clk_main);
      nl_t_cut_full_rid = id; nl_t_cut_full_rdata = 64'hc0de_0000_0000_0000 | i;
      nl_t_cut_full_rresp = 3'd0; nl_t_cut_full_rlast = (i == rem - 1);
      nl_t_cut_full_rvalid = 1;
      @(posedge clk_main); while (!nl_t_cut_full_rready) @(posedge clk_main);
      @(negedge clk_main); nl_t_cut_full_rvalid = 0;
    end
  end
end

// ---- Target 3: axi4_mem (32-bit byte memory) ----
initial begin : tgt_axi4_w
  reg [4:0] id; reg [31:0] addr; integer rem, i, lane;
  nl_t_axi4_mem_awready = 0; nl_t_axi4_mem_wready = 0; nl_t_axi4_mem_bvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_axi4_mem_awready = 1;
    @(posedge clk_main); while (!nl_t_axi4_mem_awvalid) @(posedge clk_main);
    id = nl_t_axi4_mem_awid; addr = nl_t_axi4_mem_awaddr; rem = nl_t_axi4_mem_awlen + 1;
    axi4_aw_cnt = axi4_aw_cnt + 1;
    @(negedge clk_main); nl_t_axi4_mem_awready = 0; nl_t_axi4_mem_wready = 1;
    for (i = 0; i < rem; i = i + 1) begin
      @(posedge clk_main); while (!nl_t_axi4_mem_wvalid) @(posedge clk_main);
      for (lane = 0; lane < 4; lane = lane + 1)
        if (nl_t_axi4_mem_wstrb[lane] && (addr + i * 4 + lane) < 256)
          axi4_mem[addr + i * 4 + lane] = nl_t_axi4_mem_wdata[lane*8 +: 8];
    end
    @(negedge clk_main); nl_t_axi4_mem_wready = 0;
    nl_t_axi4_mem_bid = id; nl_t_axi4_mem_bresp = 2'd0; nl_t_axi4_mem_bvalid = 1;
    @(posedge clk_main); while (!nl_t_axi4_mem_bready) @(posedge clk_main);
    @(negedge clk_main); nl_t_axi4_mem_bvalid = 0;
  end
end

initial begin : tgt_axi4_r
  reg [4:0] id; reg [31:0] addr; integer rem, i, lane; reg [31:0] wd;
  nl_t_axi4_mem_arready = 0; nl_t_axi4_mem_rvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_axi4_mem_arready = 1;
    @(posedge clk_main); while (!nl_t_axi4_mem_arvalid) @(posedge clk_main);
    id = nl_t_axi4_mem_arid; addr = nl_t_axi4_mem_araddr; rem = nl_t_axi4_mem_arlen + 1;
    axi4_ar_cnt = axi4_ar_cnt + 1;
    @(negedge clk_main); nl_t_axi4_mem_arready = 0;
    for (i = 0; i < rem; i = i + 1) begin
      wd = 32'd0;
      for (lane = 0; lane < 4; lane = lane + 1)
        if ((addr + i * 4 + lane) < 256)
          wd[lane*8 +: 8] = axi4_mem[addr + i * 4 + lane];
      @(negedge clk_main);
      nl_t_axi4_mem_rid = id; nl_t_axi4_mem_rdata = wd;
      nl_t_axi4_mem_rresp = 2'd0; nl_t_axi4_mem_rlast = (i == rem - 1);
      nl_t_axi4_mem_rvalid = 1;
      @(posedge clk_main); while (!nl_t_axi4_mem_rready) @(posedge clk_main);
      @(negedge clk_main); nl_t_axi4_mem_rvalid = 0;
    end
  end
end

// ---- Target 4: apb_mem (32-bit APB4 byte memory) ----
always @(posedge clk_main) begin
  if (!reset_n) begin
    nl_t_apb_mem_pready <= 1'b1;
    nl_t_apb_mem_pslverr <= 1'b0;
    nl_t_apb_mem_prdata <= 32'd0;
  end else begin
    nl_t_apb_mem_pready <= 1'b1;
    nl_t_apb_mem_pslverr <= 1'b0;
    if (nl_t_apb_mem_psel && nl_t_apb_mem_penable) begin
      if (nl_t_apb_mem_pwrite) begin
        apb_wr_cnt <= apb_wr_cnt + 1;
        if (nl_t_apb_mem_pstrb[0] && nl_t_apb_mem_paddr < 256) apb_mem[nl_t_apb_mem_paddr + 0] <= nl_t_apb_mem_pwdata[7:0];
        if (nl_t_apb_mem_pstrb[1] && nl_t_apb_mem_paddr < 256) apb_mem[nl_t_apb_mem_paddr + 1] <= nl_t_apb_mem_pwdata[15:8];
        if (nl_t_apb_mem_pstrb[2] && nl_t_apb_mem_paddr < 256) apb_mem[nl_t_apb_mem_paddr + 2] <= nl_t_apb_mem_pwdata[23:16];
        if (nl_t_apb_mem_pstrb[3] && nl_t_apb_mem_paddr < 256) apb_mem[nl_t_apb_mem_paddr + 3] <= nl_t_apb_mem_pwdata[31:24];
      end else begin
        apb_rd_cnt <= apb_rd_cnt + 1;
        nl_t_apb_mem_prdata <= {{apb_mem[nl_t_apb_mem_paddr + 3], apb_mem[nl_t_apb_mem_paddr + 2],
                                 apb_mem[nl_t_apb_mem_paddr + 1], apb_mem[nl_t_apb_mem_paddr + 0]}};
      end
    end
  end
end

// ---- Target 5: plain_tr (translation target WITHOUT stash/unstash support) ----
always @(posedge clk_main) if (reset_n && nl_t_plain_tr_awvalid) plain_tr_aw_cnt <= plain_tr_aw_cnt + 1;

// ---- Target 6: hang_def (accepts AW and W, never sends B so watchdog expires) ----
initial begin : tgt_hang
  integer i, rem;
  nl_t_hang_def_awready = 0; nl_t_hang_def_wready = 0; nl_t_hang_def_bvalid = 0;
  wait (reset_n);
  @(negedge clk_main); nl_t_hang_def_awready = 1;
  @(posedge clk_main); while (!nl_t_hang_def_awvalid) @(posedge clk_main);
  hang_aw_cnt = hang_aw_cnt + 1;
  rem = nl_t_hang_def_awlen + 1;
  @(negedge clk_main); nl_t_hang_def_awready = 0; nl_t_hang_def_wready = 1;
  for (i = 0; i < rem; i = i + 1) begin
    @(posedge clk_main); while (!nl_t_hang_def_wvalid) @(posedge clk_main);
  end
  @(negedge clk_main); nl_t_hang_def_wready = 0;
end

// ---- Initiator driver tasks ----
task automatic cpu_write(
  input [31:0] addr, input [7:0] len, input [2:0] size, input [1:0] burst,
  input [3:0] cache, input lock, input [1:0] dom, input [4:0] snoop,
  input [1:0] cmo, input [10:0] nid, input niden, input [4:0] lpid, input lpiden,
  input mmuv, input bit dataless,
  input [2:0] exp_bresp, input bit exp_bpersist, input string tag
);
  integer i;
  @(negedge clk_main);
  nl_i_cpu_awid = 2'd1; nl_i_cpu_awaddr = addr; nl_i_cpu_awlen = len;
  nl_i_cpu_awsize = size; nl_i_cpu_awburst = burst; nl_i_cpu_awcache = cache;
  nl_i_cpu_awlock = lock; nl_i_cpu_awprot = 3'b010;
  nl_i_cpu_awdomain = dom; nl_i_cpu_awsnoop = snoop; nl_i_cpu_awcmo = cmo;
  nl_i_cpu_awstashnid = nid; nl_i_cpu_awstashniden = niden;
  nl_i_cpu_awstashlpid = lpid; nl_i_cpu_awstashlpiden = lpiden;
  nl_i_cpu_awmmuvalid = mmuv; nl_i_cpu_awmmusid = 8'h3a;
  nl_i_cpu_awvalid = 1;
  @(posedge clk_main); while (!nl_i_cpu_awready) @(posedge clk_main);
  @(negedge clk_main); nl_i_cpu_awvalid = 0;
  if (!dataless) begin
    for (i = 0; i <= len; i = i + 1) begin
      nl_i_cpu_wdata = 64'hdead_beef_cafe_0000 | i;
      nl_i_cpu_wstrb = 8'hff;
      nl_i_cpu_wlast = (i == len);
      nl_i_cpu_wvalid = 1;
      @(posedge clk_main); while (!nl_i_cpu_wready) @(posedge clk_main);
      @(negedge clk_main); nl_i_cpu_wvalid = 0;
    end
  end
  nl_i_cpu_bready = 1;
  @(posedge clk_main); while (!nl_i_cpu_bvalid) @(posedge clk_main);
  check(nl_i_cpu_bresp === exp_bresp, $sformatf("%0s bresp got=%0d exp=%0d", tag, nl_i_cpu_bresp, exp_bresp));
  check(nl_i_cpu_bcomp === 1'b1, $sformatf("%0s bcomp", tag));
  check(nl_i_cpu_bpersist === exp_bpersist, $sformatf("%0s bpersist got=%0b exp=%0b", tag, nl_i_cpu_bpersist, exp_bpersist));
  @(negedge clk_main); nl_i_cpu_bready = 0;
endtask

task automatic cpu_write_strb(
  input [31:0] addr, input [7:0] len, input [2:0] size, input [1:0] burst,
  input [3:0] cache, input [1:0] dom, input [4:0] snoop,
  input integer bad_beat, input [7:0] bad_strb,
  input [2:0] exp_bresp, input string tag
);
  integer i;
  @(negedge clk_main);
  nl_i_cpu_awid = 2'd1; nl_i_cpu_awaddr = addr; nl_i_cpu_awlen = len;
  nl_i_cpu_awsize = size; nl_i_cpu_awburst = burst; nl_i_cpu_awcache = cache;
  nl_i_cpu_awlock = 0; nl_i_cpu_awprot = 3'b010;
  nl_i_cpu_awdomain = dom; nl_i_cpu_awsnoop = snoop; nl_i_cpu_awcmo = 2'd0;
  nl_i_cpu_awstashnid = 11'd0; nl_i_cpu_awstashniden = 0;
  nl_i_cpu_awstashlpid = 5'd0; nl_i_cpu_awstashlpiden = 0;
  nl_i_cpu_awmmuvalid = 0; nl_i_cpu_awmmusid = 8'h3a;
  nl_i_cpu_awvalid = 1;
  @(posedge clk_main); while (!nl_i_cpu_awready) @(posedge clk_main);
  @(negedge clk_main); nl_i_cpu_awvalid = 0;
  for (i = 0; i <= len; i = i + 1) begin
    nl_i_cpu_wdata = 64'hdead_beef_cafe_0000 | i;
    nl_i_cpu_wstrb = (i == bad_beat) ? bad_strb : 8'hff;
    nl_i_cpu_wlast = (i == len);
    nl_i_cpu_wvalid = 1;
    @(posedge clk_main); while (!nl_i_cpu_wready) @(posedge clk_main);
    @(negedge clk_main); nl_i_cpu_wvalid = 0;
  end
  nl_i_cpu_bready = 1;
  @(posedge clk_main); while (!nl_i_cpu_bvalid) @(posedge clk_main);
  check(nl_i_cpu_bresp === exp_bresp, $sformatf("%0s bresp got=%0d exp=%0d", tag, nl_i_cpu_bresp, exp_bresp));
  check(nl_i_cpu_bcomp === 1'b1, $sformatf("%0s bcomp", tag));
  @(negedge clk_main); nl_i_cpu_bready = 0;
endtask

task automatic cpu_read(
  input [31:0] addr, input [7:0] len, input [2:0] size, input [1:0] burst,
  input [3:0] cache, input lock, input [1:0] dom, input [3:0] snoop,
  input integer exp_beats, input [2:0] exp_rresp, input bit check_full_data, input string tag
);
  integer i;
  @(negedge clk_main);
  nl_i_cpu_arid = 2'd1; nl_i_cpu_araddr = addr; nl_i_cpu_arlen = len;
  nl_i_cpu_arsize = size; nl_i_cpu_arburst = burst; nl_i_cpu_arcache = cache;
  nl_i_cpu_arlock = lock; nl_i_cpu_arprot = 3'b010;
  nl_i_cpu_ardomain = dom; nl_i_cpu_arsnoop = snoop; nl_i_cpu_armmuvalid = 0;
  nl_i_cpu_arvalid = 1;
  @(posedge clk_main); while (!nl_i_cpu_arready) @(posedge clk_main);
  @(negedge clk_main); nl_i_cpu_arvalid = 0;
  for (i = 0; i < exp_beats; i = i + 1) begin
    nl_i_cpu_rready = 1;
    @(posedge clk_main); while (!nl_i_cpu_rvalid) @(posedge clk_main);
    check(nl_i_cpu_rresp === exp_rresp, $sformatf("%0s rresp[%0d] got=%0d exp=%0d", tag, i, nl_i_cpu_rresp, exp_rresp));
    if (check_full_data)
      check(nl_i_cpu_rdata === (64'h55aa_0000_0000_0000 | i),
            $sformatf("%0s rdata[%0d] got=%0h", tag, i, nl_i_cpu_rdata));
    check(nl_i_cpu_rlast === (i == exp_beats - 1), $sformatf("%0s rlast[%0d]", tag, i));
    @(negedge clk_main); nl_i_cpu_rready = 0;
  end
endtask

task automatic cpu_tr_dl(input [31:0] va, input [4:0] snoop, input [2:0] exp_bresp, input string tag);
  @(negedge clk_main);
  nl_i_cpu_tr_awid = 2'd0; nl_i_cpu_tr_awaddr = va; nl_i_cpu_tr_awlen = 8'd0;
  nl_i_cpu_tr_awsize = 3'd3; nl_i_cpu_tr_awburst = 2'd1; nl_i_cpu_tr_awcache = 4'b1111;
  nl_i_cpu_tr_awlock = 0; nl_i_cpu_tr_awprot = 3'b010;
  nl_i_cpu_tr_awdomain = 2'd0; nl_i_cpu_tr_awsnoop = snoop;
  nl_i_cpu_tr_awmmuvalid = 1'b1; nl_i_cpu_tr_awmmusid = 8'h55;
  nl_i_cpu_tr_awvalid = 1;
  @(posedge clk_main); while (!nl_i_cpu_tr_awready) @(posedge clk_main);
  @(negedge clk_main); nl_i_cpu_tr_awvalid = 0;
  nl_i_cpu_tr_bready = 1;
  @(posedge clk_main); while (!nl_i_cpu_tr_bvalid) @(posedge clk_main);
  check(nl_i_cpu_tr_bresp === exp_bresp[1:0], $sformatf("%0s bresp", tag));
  @(negedge clk_main); nl_i_cpu_tr_bready = 0;
endtask

integer idx, base_aw, base_ar;
initial begin
  {inits}
  reset_n = 0;
  for (idx = 0; idx < 256; idx = idx + 1) begin
    pace_mem[idx] = 8'haa;
    axi4_mem[idx] = 8'haa;
    apb_mem[idx] = 8'haa;
  end
  repeat (8) @(negedge clk_main);
  reset_n = 1;
  repeat (2) @(posedge clk_main);

  // =========================================================================
  // 1) Supporting target (full): every opcode, shape, attributes, AWIDUNQ
  // =========================================================================
  // Write CMO: CleanInvalid (0), CleanShared (1), CSP (2), CSDP (3)
  cpu_write(32'h00010040, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd6, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 0, "FULL_CMO_CI");
  check(full_last_awsnoop == 5'd6 && full_last_awcmo == 2'd0 && full_last_awidunq == 0 && full_last_awlen == 8'd7 && full_last_awaddr == 32'h40, "FULL_CMO_CI_ATTR");
  cpu_write(32'h00010080, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 5'd6, 2'd1, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 0, "FULL_CMO_CS");
  check(full_last_awsnoop == 5'd6 && full_last_awcmo == 2'd1 && full_last_awidunq == 0, "FULL_CMO_CS_ATTR");
  cpu_write(32'h000100c0, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd2, 5'd6, 2'd2, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 1, "FULL_CMO_CSP");
  check(full_last_awsnoop == 5'd6 && full_last_awcmo == 2'd2, "FULL_CMO_CSP_ATTR");
  cpu_write(32'h00010100, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd6, 2'd3, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 1, "FULL_CMO_CSDP");
  check(full_last_awsnoop == 5'd6 && full_last_awcmo == 2'd3, "FULL_CMO_CSDP_ATTR");

  // WritePtlCMO (10) & WriteFullCMO (11)
  cpu_write(32'h00010140, 8'd1, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd10, 2'd1, 11'd0, 0, 5'd0, 0, 0, 0, 3'd0, 0, "FULL_WPCMO");
  check(full_last_awsnoop == 5'd10 && full_last_awcmo == 2'd1 && full_last_wbeats == 2 && full_last_awidunq == 0, "FULL_WPCMO_ATTR");
  cpu_write(32'h00010180, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd2, 5'd11, 2'd2, 11'd0, 0, 5'd0, 0, 0, 0, 3'd0, 1, "FULL_WFCMO");
  check(full_last_awsnoop == 5'd11 && full_last_awcmo == 2'd2 && full_last_wbeats == 8 && full_last_awidunq == 0, "FULL_WFCMO_ATTR");

  // Stash writes & StashOnce
  cpu_write(32'h000101c0, 8'd1, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd8, 2'd0, 11'h5a3, 1, 5'h15, 1, 0, 0, 3'd0, 0, "FULL_WUPS");
  check(full_last_awsnoop == 5'd8 && full_last_nid == 11'h5a3 && full_last_niden && full_last_lpid == 5'h15 && full_last_lpiden && full_last_awidunq == 0, "FULL_WUPS_ATTR");
  cpu_write(32'h00010200, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd2, 5'd9, 2'd0, 11'h2c7, 1, 5'h0a, 0, 0, 0, 3'd0, 0, "FULL_WUFS");
  check(full_last_awsnoop == 5'd9 && full_last_nid == 11'h2c7 && full_last_niden && !full_last_lpiden && full_last_awidunq == 0, "FULL_WUFS_ATTR");
  cpu_write(32'h00010240, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 5'd12, 2'd0, 11'h111, 1, 5'h03, 1, 0, 1, 3'd0, 0, "FULL_SOS");
  check(full_last_awsnoop == 5'd12 && full_last_nid == 11'h111 && full_last_lpid == 5'h03 && full_last_awidunq == 0, "FULL_SOS_ATTR");
  cpu_write(32'h00010288, 8'd7, 3'd3, 2'd2, 4'b1111, 0, 2'd1, 5'd13, 2'd0, 11'h7fe, 1, 5'h1f, 1, 0, 1, 3'd0, 0, "FULL_SOU_WRAP");
  check(full_last_awsnoop == 5'd13 && full_last_awaddr == 32'h280 && full_last_awburst == 2'd1 && full_last_awidunq == 0, "FULL_SOU_ATTR");
  // A8.7.4: (NIDEN=0, LPIDEN=1) and (NIDEN=0, LPIDEN=0) are legal on stash opcodes; LPID is kept.
  cpu_write(32'h000101c0, 8'd0, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd8, 2'd0, 11'h333, 0, 5'h13, 1, 0, 0, 3'd0, 0, "FULL_WUPS_LPID_ONLY");
  check(full_last_awsnoop == 5'd8 && !full_last_niden && full_last_nid == 11'd0 && full_last_lpiden && full_last_lpid == 5'h13, "FULL_WUPS_LPID_ONLY_ATTR");
  cpu_write(32'h00010240, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd12, 2'd0, 11'h777, 0, 5'h15, 0, 0, 1, 3'd0, 0, "FULL_SOS_NONE");
  check(full_last_awsnoop == 5'd12 && !full_last_niden && !full_last_lpiden, "FULL_SOS_NONE_ATTR");

  // Prefetch (15), WriteZero (7, including Device+SYS per A11.1), InvalidateHint (18): dataless + AWIDUNQ == 1!
  cpu_write(32'h000102c0, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd15, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 0, "FULL_PREFETCH");
  check(full_last_awsnoop == 5'd15 && full_last_awidunq == 1 && full_last_awlen == 8'd7, "FULL_PREFETCH_ATTR");
  cpu_write(32'h00010300, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd7, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 0, "FULL_WRITEZERO");
  check(full_last_awsnoop == 5'd7 && full_last_awidunq == 1 && full_last_awlen == 8'd7, "FULL_WRITEZERO_ATTR");
  cpu_write(32'h00010300, 8'd7, 3'd3, 2'd1, 4'b0000, 0, 2'd3, 5'd7, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 0, "FULL_WRITEZERO_DEV_SYS");
  check(full_last_awsnoop == 5'd7 && full_last_awdomain == 2'd3 && full_last_awidunq == 1, "FULL_WRITEZERO_DEV_SYS_ATTR");
  cpu_write(32'h00010340, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd2, 5'd18, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 0, "FULL_INVHINT");
  check(full_last_awsnoop == 5'd18 && full_last_awidunq == 1 && full_last_awlen == 8'd7, "FULL_INVHINT_ATTR");

  // WriteNoSnoopFull (1 in NSH/SYS): data write, AWIDUNQ == 0
  cpu_write(32'h00010380, 8'd7, 3'd3, 2'd1, 4'b0010, 0, 2'd0, 5'd1, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd0, 0, "FULL_WNSF_NSH");
  check(full_last_awsnoop == 5'd1 && full_last_awdomain == 2'd0 && full_last_awidunq == 0 && full_last_wbeats == 8, "FULL_WNSF_ATTR");

  // WriteDeferrable (16): SYS, non-cacheable, 64B INCR, AWIDUNQ == 1, BRESP OKAY / DEFER / UNSUPPORTED
  full_next_bresp = 3'd0;
  cpu_write(32'h000103c0, 8'd7, 3'd3, 2'd1, 4'b0011, 0, 2'd3, 5'd16, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd0, 0, "FULL_WDEF_OKAY");
  check(full_last_awsnoop == 5'd16 && full_last_awdomain == 2'd3 && full_last_awidunq == 1, "FULL_WDEF_OKAY_ATTR");
  full_next_bresp = 3'd4;
  cpu_write(32'h00010400, 8'd7, 3'd3, 2'd1, 4'b0000, 0, 2'd3, 5'd16, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd4, 0, "FULL_WDEF_DEFER");
  full_next_bresp = 3'd7;
  cpu_write(32'h00010440, 8'd15, 3'd2, 2'd1, 4'b0010, 0, 2'd3, 5'd16, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd7, 0, "FULL_WDEF_UNSUP");
  full_next_bresp = 3'd0;

  // StashTranslation (14, AWIDUNQ=0) and UnstashTranslation (17, AWIDUNQ=1): un-rounded VA!
  cpu_write(32'hdead_1234, 8'd0, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 5'd14, 2'd0, 11'd0, 0, 5'd0, 0, 1, 1, 3'd0, 0, "FULL_STASH_TR");
  check(full_last_awsnoop == 5'd14 && full_last_awaddr == 32'hdead_1234 && full_last_awmmuvalid == 1 && full_last_awidunq == 0, "FULL_STASH_TR_ATTR");
  cpu_write(32'hbeef_5678, 8'd0, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 5'd17, 2'd0, 11'd0, 0, 5'd0, 0, 1, 1, 3'd0, 0, "FULL_UNSTASH_TR");
  check(full_last_awsnoop == 5'd17 && full_last_awaddr == 32'hbeef_5678 && full_last_awmmuvalid == 1 && full_last_awidunq == 1, "FULL_UNSTASH_TR_ATTR");
  base_aw = full_aw_cnt;
  cpu_write(32'hdead_1234, 8'd0, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 5'd14, 2'd0, 11'd1, 0, 5'd0, 0, 1, 1, 3'd2, 0, "STASH_TR_NID_ILLEGAL");
  cpu_write(32'hbeef_5678, 8'd0, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 5'd17, 2'd0, 11'd0, 0, 5'd1, 0, 1, 1, 3'd2, 0, "UNSTASH_TR_LPID_ILLEGAL");
  check(full_aw_cnt == base_aw, "TR_STASH_ID_REJECT_LOCAL");

  // Deallocating reads (ROCI=4, ROMI=5) + Read CSP (10) + RRESP PREFETCHED (4) with exact RDATA
  cpu_read(32'h00010480, 8'd1, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 4'd4, 2, 3'd0, 1, "FULL_ROCI");
  check(full_last_arsnoop == 4'd4 && full_last_ardomain == 2'd1, "FULL_ROCI_ATTR");
  cpu_read(32'h000104c0, 8'd3, 3'd3, 2'd1, 4'b1111, 0, 2'd2, 4'd5, 4, 3'd0, 1, "FULL_ROMI");
  check(full_last_arsnoop == 4'd5 && full_last_ardomain == 2'd2, "FULL_ROMI_ATTR");
  cpu_read(32'h00010500, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 4'd10, 1, 3'd0, 0, "FULL_RCSP");
  check(full_last_arsnoop == 4'd10 && full_last_arlen == 8'd7, "FULL_RCSP_ATTR");
  full_next_rresp = 3'd4;
  cpu_read(32'h00010540, 8'd1, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 4'd0, 2, 3'd4, 1, "FULL_RPREFETCHED");
  full_next_rresp = 3'd0;

  // =========================================================================
  // 2) Non-supporting ACE5-Lite target (plain_ace): conversions & local answers
  // =========================================================================
  base_aw = pace_aw_cnt; base_ar = pace_ar_cnt;
  // WriteUniquePtlStash -> WriteUniquePtl (0); WriteUniqueFullStash -> WriteUniqueFull (1)
  cpu_write(32'h00020200, 8'd0, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd8, 2'd0, 11'h123, 1, 5'h04, 1, 0, 0, 3'd0, 0, "PACE_WUPS_CONV");
  check(pace_aw_cnt == base_aw + 1 && pace_last_awsnoop == 4'd0, "PACE_WUPS_SNP");
  cpu_write(32'h00020240, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd9, 2'd0, 11'h123, 1, 5'h04, 1, 0, 0, 3'd0, 0, "PACE_WUFS_CONV");
  check(pace_aw_cnt == base_aw + 2 && pace_last_awsnoop == 4'd1, "PACE_WUFS_SNP");
  // WriteNoSnoopFull -> WriteNoSnoop (0)
  cpu_write(32'h00020280, 8'd7, 3'd3, 2'd1, 4'b0010, 0, 2'd0, 5'd1, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd0, 0, "PACE_WNSF_CONV");
  check(pace_aw_cnt == base_aw + 3 && pace_last_awsnoop == 4'd0, "PACE_WNSF_SNP");
  // ReadOnceCleanInvalid & ReadOnceMakeInvalid -> ReadOnce (0)
  cpu_read(32'h00020000, 8'd0, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 4'd4, 1, 3'd0, 0, "PACE_ROCI_CONV");
  check(pace_ar_cnt == base_ar + 1 && pace_last_arsnoop == 4'd0, "PACE_ROCI_SNP");
  cpu_read(32'h00020000, 8'd0, 3'd3, 2'd1, 4'b1111, 0, 2'd2, 4'd5, 1, 3'd0, 0, "PACE_ROMI_CONV");
  check(pace_ar_cnt == base_ar + 2 && pace_last_arsnoop == 4'd0, "PACE_ROMI_SNP");

  // Local OKAY (zero target AW): StashOnceShared, StashOnceUnique, Prefetch, InvalidateHint
  base_aw = pace_aw_cnt;
  cpu_write(32'h00020040, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd12, 2'd0, 11'h001, 1, 5'd0, 0, 0, 1, 3'd0, 0, "PACE_SOS_OKAY");
  cpu_write(32'h00020040, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd13, 2'd0, 11'h001, 1, 5'd0, 0, 0, 1, 3'd0, 0, "PACE_SOU_OKAY");
  cpu_write(32'h00020040, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd15, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 0, "PACE_PF_OKAY");
  cpu_write(32'h00020040, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd18, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 0, "PACE_IH_OKAY");
  // Local SLVERR (zero target AW/AR): CMO, WritePtlCMO, WriteFullCMO, Read CSP
  cpu_write(32'h00020040, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd6, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd2, 0, "PACE_CMO_ERR");
  cpu_write(32'h00020040, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd6, 2'd2, 11'd0, 0, 5'd0, 0, 0, 1, 3'd2, 1, "PACE_CSP_ERR");
  cpu_write(32'h00020040, 8'd0, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd10, 2'd1, 11'd0, 0, 5'd0, 0, 0, 0, 3'd2, 0, "PACE_WPCMO_ERR");
  cpu_write(32'h00020040, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd11, 2'd3, 11'd0, 0, 5'd0, 0, 0, 0, 3'd2, 1, "PACE_WFCMO_ERR");
  cpu_read(32'h00020040, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 4'd10, 1, 3'd2, 0, "PACE_RCSP_ERR");
  // Local UNSUPPORTED (zero target AW): WriteDeferrable
  cpu_write(32'h00020040, 8'd7, 3'd3, 2'd1, 4'b0010, 0, 2'd3, 5'd16, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd7, 0, "PACE_WDEF_UNSUP");
  check(pace_aw_cnt == base_aw && pace_ar_cnt == base_ar + 2, "PACE_NO_LEAK");

  // StashTranslation & UnstashTranslation to non-supporting translation_target (plain_tr): local OKAY, 0 AW!
  cpu_tr_dl(32'h1234_5678, 5'd14, 3'd0, "PLAIN_TR_STASH_OKAY");
  cpu_tr_dl(32'h1234_567c, 5'd17, 3'd0, "PLAIN_TR_UNSTASH_OKAY");
  check(plain_tr_aw_cnt == 0, "PLAIN_TR_NO_LEAK");

  // =========================================================================
  // 3) WriteZero byte-accurate memory checks at plain_ace, axi4_mem, apb_mem
  // =========================================================================
  // SH WriteZero (WRAP from offset 16) to plain_ace -> WriteUniqueFull (1), zeroes [64..127]!
  cpu_write(32'h00020050, 8'd7, 3'd3, 2'd2, 4'b1111, 0, 2'd1, 5'd7, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 0, "PACE_WZ_SH");
  check(pace_last_awsnoop == 4'd1 && pace_last_awdomain == 2'd1, "PACE_WZ_SH_WUF");
  for (idx = 0; idx < 128; idx = idx + 1)
    check(pace_mem[idx] === ((idx >= 64) ? 8'h00 : 8'haa), $sformatf("PACE_WZ_BYTE_%0d", idx));
  // NSH WriteZero to plain_ace [128..191] -> WriteNoSnoop (0), zeroes [128..191]!
  cpu_write(32'h00020080, 8'd7, 3'd3, 2'd1, 4'b0010, 0, 2'd0, 5'd7, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 0, "PACE_WZ_NSH");
  check(pace_last_awsnoop == 4'd0 && pace_last_awdomain == 2'd0, "PACE_WZ_NSH_WNS");
  for (idx = 128; idx < 256; idx = idx + 1)
    check(pace_mem[idx] === ((idx < 192) ? 8'h00 : 8'haa), $sformatf("PACE_WZ_NSH_BYTE_%0d", idx));
  // Device+SYS WriteZero to plain_ace [192..255] -> WriteNoSnoop (0), zeroes [192..255]!
  cpu_write(32'h000200c0, 8'd7, 3'd3, 2'd1, 4'b0000, 0, 2'd3, 5'd7, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 0, "PACE_WZ_DEV_SYS");
  check(pace_last_awsnoop == 4'd0 && pace_last_awdomain == 2'd3, "PACE_WZ_DEV_SYS_WNS");
  for (idx = 192; idx < 256; idx = idx + 1)
    check(pace_mem[idx] === 8'h00, $sformatf("PACE_WZ_DEV_SYS_BYTE_%0d", idx));

  // WriteZero to plain 32-bit AXI4 memory [64..127]
  cpu_write(32'h00040040, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd7, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 0, "AXI4_WZ");
  for (idx = 0; idx < 128; idx = idx + 1)
    check(axi4_mem[idx] === ((idx >= 64) ? 8'h00 : 8'haa), $sformatf("AXI4_WZ_BYTE_%0d", idx));

  // WriteZero to 32-bit APB4 memory [64..127]
  cpu_write(32'h00050040, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 5'd7, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 0, "APB4_WZ");
  check(apb_wr_cnt == 16, $sformatf("APB4_WZ_BEATS got=%0d", apb_wr_cnt));
  for (idx = 0; idx < 128; idx = idx + 1)
    check(apb_mem[idx] === ((idx >= 64) ? 8'h00 : 8'haa), $sformatf("APB4_WZ_BYTE_%0d", idx));

  // =========================================================================
  // 4) Packet-cut conversions at cut_full (pair max_bytes = 32)
  // =========================================================================
  cut_aw_cnt = 0;
  cpu_write(32'h00030000, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd11, 2'd1, 11'd0, 0, 5'd0, 0, 0, 0, 3'd0, 0, "CUT_WFCMO");
  check(cut_aw_cnt == 2 && cut_snoop_log[0] == 5'd10 && cut_snoop_log[1] == 5'd10 &&
        cut_cmo_log[0] == 2'd1 && cut_cmo_log[1] == 2'd1, "CUT_WFCMO_TO_WPCMO");

  cut_aw_cnt = 0;
  cpu_write(32'h00030040, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd9, 2'd0, 11'h333, 1, 5'h0c, 1, 0, 0, 3'd0, 0, "CUT_WUFS");
  check(cut_aw_cnt == 2 && cut_snoop_log[0] == 5'd8 && cut_snoop_log[1] == 5'd8 &&
        cut_nid_log[0] == 11'h333 && cut_niden_log[0] && cut_lpid_log[1] == 5'h0c && cut_lpiden_log[1], "CUT_WUFS_TO_WUPS");

  cut_aw_cnt = 0;
  cpu_write(32'h00030080, 8'd7, 3'd3, 2'd1, 4'b0010, 0, 2'd0, 5'd1, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd0, 0, "CUT_WNSF");
  check(cut_aw_cnt == 2 && cut_snoop_log[0] == 5'd0 && cut_snoop_log[1] == 5'd0, "CUT_WNSF_TO_WNS");

  // WriteDeferrable at cutting pair -> local UNSUPPORTED, ZERO AW at cut_full!
  cut_aw_cnt = 0;
  cpu_write(32'h000300c0, 8'd7, 3'd3, 2'd1, 4'b0010, 0, 2'd3, 5'd16, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd7, 0, "CUT_WDEF_UNSUP");
  check(cut_aw_cnt == 0, "CUT_WDEF_NO_LEAK");

  // =========================================================================
  // 5) WriteDeferrable timeout -> SLVERR (2), NOT DEFER (4)
  // =========================================================================
  cpu_write(32'h00070000, 8'd7, 3'd3, 2'd1, 4'b0010, 0, 2'd3, 5'd16, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd2, 0, "HANG_WDEF_TIMEOUT");
  check(hang_aw_cnt == 1, "HANG_WDEF_REACHED");

  // =========================================================================
  // 5b) Next write's W beats already offered before and during dataless writes:
  //     pre-load beat 0 into the port W pipe, hold beat 1 on WVALID throughout
  //     a dataless Prefetch and CMO (WREADY must stay 0 every cycle), then run
  //     a 2-beat normal write and verify both canary beats arrive intact!
  // =========================================================================
  begin : dl_wvalid_held
    integer dl_round;
    // Offer beat 0 with AWVALID=0 so any 1-entry port W pipe fills up cleanly.
    @(negedge clk_main);
    nl_i_cpu_wdata = 64'h0123_4567_89ab_cdef;
    nl_i_cpu_wstrb = 8'hff;
    nl_i_cpu_wlast = 1'b0;
    nl_i_cpu_wvalid = 1'b1;
    @(posedge clk_main);
    while (!nl_i_cpu_wready) @(posedge clk_main);
    // Now present beat 1 on WVALID; the W pipe is full so WREADY must stay 0 during dataless ops.
    @(negedge clk_main);
    nl_i_cpu_wdata = 64'hfedc_ba98_7654_3210;
    nl_i_cpu_wstrb = 8'hff;
    nl_i_cpu_wlast = 1'b1;
    nl_i_cpu_wvalid = 1'b1;
    for (dl_round = 0; dl_round < 2; dl_round = dl_round + 1) begin
      @(negedge clk_main);
      nl_i_cpu_awid = 2'd1; nl_i_cpu_awaddr = 32'h000102c0; nl_i_cpu_awlen = 8'd7;
      nl_i_cpu_awsize = 3'd3; nl_i_cpu_awburst = 2'd1; nl_i_cpu_awcache = 4'b1111;
      nl_i_cpu_awlock = 0; nl_i_cpu_awprot = 3'b010; nl_i_cpu_awdomain = 2'd1;
      nl_i_cpu_awsnoop = (dl_round == 0) ? 5'd15 : 5'd6; nl_i_cpu_awcmo = 2'd0;
      nl_i_cpu_awstashnid = 11'd0; nl_i_cpu_awstashniden = 0;
      nl_i_cpu_awstashlpid = 5'd0; nl_i_cpu_awstashlpiden = 0;
      nl_i_cpu_awmmuvalid = 0; nl_i_cpu_awvalid = 1'b1;
      nl_i_cpu_bready = 1'b1;
      @(posedge clk_main);
      while (!nl_i_cpu_awready) begin
        check(!nl_i_cpu_wready, "DL_WREADY_WAIT_AW");
        @(posedge clk_main);
      end
      check(!nl_i_cpu_wready, "DL_WREADY_AT_AW");
      @(negedge clk_main); nl_i_cpu_awvalid = 1'b0;
      @(posedge clk_main);
      while (!nl_i_cpu_bvalid) begin
        check(!nl_i_cpu_wready, "DL_WREADY_WAIT_B");
        @(posedge clk_main);
      end
      check(!nl_i_cpu_wready, "DL_WREADY_AT_B");
      check(nl_i_cpu_bresp === 3'd0, "DL_DATALESS_BRESP");
    end
    // Now issue a normal 2-beat write to plain_ace [0..15] consuming beat 0 (buffered) + beat 1!
    @(negedge clk_main);
    nl_i_cpu_awid = 2'd1; nl_i_cpu_awaddr = 32'h00020000; nl_i_cpu_awlen = 8'd1;
    nl_i_cpu_awsize = 3'd3; nl_i_cpu_awburst = 2'd1; nl_i_cpu_awcache = 4'b0010;
    nl_i_cpu_awdomain = 2'd0; nl_i_cpu_awsnoop = 5'd0; nl_i_cpu_awvalid = 1'b1;
    @(posedge clk_main);
    while (nl_i_cpu_awvalid || nl_i_cpu_wvalid) begin
      if (nl_i_cpu_awvalid && nl_i_cpu_awready) begin @(negedge clk_main); nl_i_cpu_awvalid = 1'b0; end
      if (nl_i_cpu_wvalid && nl_i_cpu_wready) begin @(negedge clk_main); nl_i_cpu_wvalid = 1'b0; end
      if (nl_i_cpu_awvalid || nl_i_cpu_wvalid) @(posedge clk_main);
    end
    @(posedge clk_main); while (!nl_i_cpu_bvalid) @(posedge clk_main);
    check(nl_i_cpu_bresp === 3'd0, "DL_FOLLOW_BRESP");
    @(negedge clk_main); nl_i_cpu_bready = 1'b0;
    check(pace_mem[0] === 8'hef && pace_mem[1] === 8'hcd && pace_mem[2] === 8'hab &&
          pace_mem[3] === 8'h89 && pace_mem[4] === 8'h67 && pace_mem[5] === 8'h45 &&
          pace_mem[6] === 8'h23 && pace_mem[7] === 8'h01, "DL_CANARY0_INTACT");
    check(pace_mem[8] === 8'h10 && pace_mem[9] === 8'h32 && pace_mem[10] === 8'h54 &&
          pace_mem[11] === 8'h76 && pace_mem[12] === 8'h98 && pace_mem[13] === 8'hba &&
          pace_mem[14] === 8'hdc && pace_mem[15] === 8'hfe, "DL_CANARY1_INTACT");
  end

  // =========================================================================
  // 5c) Exclusive reservations survive dataless CMO/Prefetch/InvalidateHint/StashOnce
  //     at both native (cut_full) and non-supporting (plain_ace) targets, while
  //     WriteZero clears them!
  // =========================================================================
  // Native dataless ops on cut_full (exclusive: network):
  cpu_read(32'h00030200, 8'd0, 3'd3, 2'd1, 4'b1111, 1, 2'd0, 4'd0, 1, 3'd1, 0, "EXCL_CUT_RD_CMO");
  cpu_write(32'h00030200, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 5'd6, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 0, "EXCL_CUT_CMO");
  cpu_write(32'h00030200, 8'd0, 3'd3, 2'd1, 4'b1111, 1, 2'd0, 5'd0, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd1, 0, "EXCL_CUT_WR_AFTER_CMO");

  cpu_read(32'h00030240, 8'd0, 3'd3, 2'd1, 4'b1111, 1, 2'd0, 4'd0, 1, 3'd1, 0, "EXCL_CUT_RD_PF");
  cpu_write(32'h00030240, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 5'd15, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 0, "EXCL_CUT_PF");
  cpu_write(32'h00030240, 8'd0, 3'd3, 2'd1, 4'b1111, 1, 2'd0, 5'd0, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd1, 0, "EXCL_CUT_WR_AFTER_PF");

  cpu_read(32'h00030280, 8'd0, 3'd3, 2'd1, 4'b1111, 1, 2'd0, 4'd0, 1, 3'd1, 0, "EXCL_CUT_RD_IH");
  cpu_write(32'h00030280, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 5'd18, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 0, "EXCL_CUT_IH");
  cpu_write(32'h00030280, 8'd0, 3'd3, 2'd1, 4'b1111, 1, 2'd0, 5'd0, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd1, 0, "EXCL_CUT_WR_AFTER_IH");

  cpu_read(32'h000302c0, 8'd0, 3'd3, 2'd1, 4'b1111, 1, 2'd0, 4'd0, 1, 3'd1, 0, "EXCL_CUT_RD_SOS");
  cpu_write(32'h000302c0, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 5'd12, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 0, "EXCL_CUT_SOS");
  cpu_write(32'h000302c0, 8'd0, 3'd3, 2'd1, 4'b1111, 1, 2'd0, 5'd0, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd1, 0, "EXCL_CUT_WR_AFTER_SOS");

  cpu_read(32'h00030300, 8'd0, 3'd3, 2'd1, 4'b1111, 1, 2'd0, 4'd0, 1, 3'd1, 0, "EXCL_CUT_RD_WZ");
  cpu_write(32'h00030300, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 5'd7, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 0, "EXCL_CUT_WZ");
  cpu_write(32'h00030300, 8'd0, 3'd3, 2'd1, 4'b1111, 1, 2'd0, 5'd0, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd0, 0, "EXCL_CUT_WR_CLEARED_BY_WZ");

  // Non-supporting target plain_ace (exclusive: network): local Prefetch keeps, expanded WriteZero clears!
  cpu_read(32'h00020100, 8'd0, 3'd3, 2'd1, 4'b1111, 1, 2'd0, 4'd0, 1, 3'd1, 0, "EXCL_PACE_RD_PF");
  cpu_write(32'h00020100, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 5'd15, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 0, "EXCL_PACE_PF");
  cpu_write(32'h00020100, 8'd0, 3'd3, 2'd1, 4'b1111, 1, 2'd0, 5'd0, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd1, 0, "EXCL_PACE_WR_AFTER_PF");

  cpu_read(32'h00020140, 8'd0, 3'd3, 2'd1, 4'b1111, 1, 2'd0, 4'd0, 1, 3'd1, 0, "EXCL_PACE_RD_WZ");
  cpu_write(32'h00020140, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 5'd7, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd0, 0, "EXCL_PACE_WZ");
  cpu_write(32'h00020140, 8'd0, 3'd3, 2'd1, 4'b1111, 1, 2'd0, 5'd0, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd0, 0, "EXCL_PACE_WR_CLEARED_BY_WZ");

  // =========================================================================
  // 5d) WriteDeferrable partial active WSTRB -> SLVERR (2) both at full (overrides DEFER)
  //     and at plain_ace (overrides UNSUPPORTED)!
  // =========================================================================
  full_next_bresp = 3'd4;
  cpu_write_strb(32'h00010400, 8'd7, 3'd3, 2'd1, 4'b0010, 2'd3, 5'd16, 3, 8'hfe, 3'd2, "ERR_WDEF_PARTIAL_STRB_FULL");
  full_next_bresp = 3'd0;
  base_aw = pace_aw_cnt;
  cpu_write_strb(32'h00020040, 8'd7, 3'd3, 2'd1, 4'b0010, 2'd3, 5'd16, 7, 8'h7f, 3'd2, "ERR_WDEF_PARTIAL_STRB_PACE");
  check(pace_aw_cnt == base_aw, "ERR_WDEF_PARTIAL_PACE_NO_LEAK");

  // =========================================================================
  // 6) Malformed request matrix -> local SLVERR with ZERO target leak!
  // =========================================================================
  base_aw = full_aw_cnt; base_ar = full_ar_cnt;
  // Stash target ID enable rules (A8.7.4):
  cpu_write(32'h00010600, 8'd0, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 5'd0, 2'd0, 11'h1, 1, 5'd0, 0, 0, 0, 3'd2, 0, "ERR_NIDEN_PLAIN");
  cpu_write(32'h00010600, 8'd0, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 5'd0, 2'd0, 11'h0, 0, 5'h1, 1, 0, 0, 3'd2, 0, "ERR_LPIDEN_PLAIN");
  cpu_write(32'h00010600, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd15, 2'd0, 11'h1, 1, 5'd0, 0, 0, 1, 3'd2, 0, "ERR_NIDEN_PREFETCH");
  cpu_write(32'h00010600, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd7, 2'd0, 11'h1, 1, 5'd0, 0, 0, 1, 3'd2, 0, "ERR_NIDEN_WZ");
  cpu_write(32'h00010600, 8'd7, 3'd3, 2'd1, 4'b0010, 0, 2'd3, 5'd16, 2'd0, 11'h1, 1, 5'd0, 0, 0, 0, 3'd2, 0, "ERR_NIDEN_WDEF");
  cpu_write(32'hdead_1234, 8'd0, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 5'd14, 2'd0, 11'h1, 1, 5'd0, 0, 1, 1, 3'd2, 0, "ERR_NIDEN_STASH_TR");
  // Non-CMO writes with nonzero AWCMO -> local SLVERR:
  cpu_write(32'h00010600, 8'd0, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 5'd0, 2'd1, 11'd0, 0, 5'd0, 0, 0, 0, 3'd2, 0, "ERR_AWCMO_PLAIN");
  cpu_write(32'h00010600, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd15, 2'd2, 11'd0, 0, 5'd0, 0, 0, 1, 3'd2, 0, "ERR_AWCMO_PREFETCH");
  cpu_write(32'h00010600, 8'd7, 3'd3, 2'd1, 4'b0010, 0, 2'd3, 5'd16, 2'd1, 11'd0, 0, 5'd0, 0, 0, 0, 3'd2, 0, "ERR_AWCMO_WDEF");
  // Domain / cache / burst / lock / shape violations:
  cpu_write(32'h00010600, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd3, 5'd6, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd2, 0, "ERR_CMO_SYS");
  cpu_write(32'h00010600, 8'd7, 3'd3, 2'd1, 4'b0000, 0, 2'd1, 5'd6, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd2, 0, "ERR_CMO_DEV");
  cpu_write(32'h00010600, 8'd0, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 5'd8, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd2, 0, "ERR_WUPS_NSH");
  cpu_write(32'h00010600, 8'd0, 3'd3, 2'd0, 4'b1111, 0, 2'd1, 5'd8, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd2, 0, "ERR_WUPS_FIXED");
  cpu_write(32'h00010638, 8'd1, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 5'd8, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd2, 0, "ERR_WUPS_CROSS_LINE");
  cpu_write(32'h00010600, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd3, 5'd12, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd2, 0, "ERR_SOS_SYS");
  cpu_write(32'h00010600, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd3, 5'd15, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd2, 0, "ERR_PF_SYS");
  cpu_write(32'h00010600, 8'd7, 3'd3, 2'd1, 4'b1111, 1, 2'd0, 5'd7, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd2, 0, "ERR_WZ_LOCK");
  cpu_write(32'h00010600, 8'd7, 3'd3, 2'd2, 4'b1111, 0, 2'd1, 5'd18, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd2, 0, "ERR_IH_WRAP");
  cpu_write(32'h00010600, 8'd7, 3'd3, 2'd1, 4'b0010, 0, 2'd1, 5'd18, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd2, 0, "ERR_IH_NONCACHE");
  cpu_write(32'h00010600, 8'd7, 3'd3, 2'd1, 4'b0010, 0, 2'd1, 5'd16, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd2, 0, "ERR_WDEF_SH");
  cpu_write(32'h00010600, 8'd7, 3'd3, 2'd1, 4'b1111, 0, 2'd3, 5'd16, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd2, 0, "ERR_WDEF_CACHE");
  cpu_write(32'h00010608, 8'd7, 3'd3, 2'd1, 4'b0010, 0, 2'd3, 5'd16, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd2, 0, "ERR_WDEF_MISALIGN");
  cpu_write(32'h00010600, 8'd3, 3'd3, 2'd1, 4'b0010, 0, 2'd3, 5'd16, 2'd0, 11'd0, 0, 5'd0, 0, 0, 0, 3'd2, 0, "ERR_WDEF_LEN");
  cpu_write(32'h00010600, 8'd0, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 5'd14, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd2, 0, "ERR_STASH_TR_MMU0");
  cpu_write(32'h00010600, 8'd0, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 5'd17, 2'd0, 11'd0, 0, 5'd0, 0, 0, 1, 3'd2, 0, "ERR_UNSTASH_TR_MMU0");
  cpu_read(32'h00010600, 8'd0, 3'd3, 2'd1, 4'b1111, 0, 2'd0, 4'd4, 1, 3'd2, 0, "ERR_ROCI_NSH");
  cpu_read(32'h00010638, 8'd1, 3'd3, 2'd1, 4'b1111, 0, 2'd1, 4'd5, 2, 3'd2, 0, "ERR_ROMI_CROSS_LINE");
  check(full_aw_cnt == base_aw && full_ar_cnt == base_ar, "FULL_MALFORMED_NO_LEAK");

  if (errors == 0) $display("CHECK_PASS ACE5_OPCODES");
  else $display("CHECK_FAIL ACE5_OPCODES errors=%0d", errors);
  $finish;
end
initial begin #2000000; $display("CHECK_FAIL TIMEOUT_OPCODES"); $finish; end
endmodule
'''
    return run_sim(work, cache, tb, "CHECK_PASS ACE5_OPCODES")


# ---------------------------------------------------------------------------
# Mode bits_cdc: walking bits of AWCMO/NID/LPID across 128->32 & 32->128 + CDC
#                plus RRESP PREFETCHED merge & clamping and WriteZero cross-width
# ---------------------------------------------------------------------------


def run_bits_cdc(cli, work, cache):
    axi5_full = dict(
        shareable=True,
        write_snoop_width=4,
        read_snoop_width=4,
        cmo_on_write=True,
        write_plus_cmo=True,
        persist_cmo=True,
        cache_stash="full",
        stash_nid=True,
        stash_lpid=True,
        prefetch=True,
        write_zero=True,
    )
    cfg = dict(
        schema_version=10,
        name="ace5_bits_cdc",
        address_width=32,
        clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[
            dict(name="fast", clock_port="clk_fast", reset_port="reset_n"),
            dict(name="slow", clock_port="clk_slow", reset_port="reset_n"),
        ],
        initiators=[
            dict(
                name="s128",
                clock_domain="fast",
                protocol="ace5_lite",
                data_width=128,
                id_width=2,
                len_width=8,
                axi5=axi5_full,
            ),
            dict(
                name="s32",
                clock_domain="fast",
                protocol="ace5_lite",
                data_width=32,
                id_width=2,
                len_width=8,
                axi5=axi5_full,
            ),
            dict(
                name="s128_nopf",
                clock_domain="fast",
                protocol="ace5_lite",
                data_width=128,
                id_width=2,
                len_width=8,
            ),
        ],
        targets=[
            dict(
                name="t32",
                clock_domain="slow",
                protocol="ace5_lite",
                data_width=32,
                id_width=5,
                len_width=8,
                attributes="amba",
                axi5=axi5_full,
                mappings=[dict(base="0x00010000", size="0x10000", local_address="0x0")],
            ),
            dict(
                name="t128",
                clock_domain="slow",
                protocol="ace5_lite",
                data_width=128,
                id_width=5,
                len_width=8,
                attributes="amba",
                axi5=axi5_full,
                mappings=[dict(base="0x00020000", size="0x10000", local_address="0x0")],
            ),
            dict(
                name="t32_nowz",
                clock_domain="slow",
                protocol="ace5_lite",
                data_width=32,
                id_width=5,
                len_width=8,
                attributes="amba",
                mappings=[dict(base="0x00030000", size="0x10000", local_address="0x0")],
            ),
            dict(
                name="t128_nowz",
                clock_domain="slow",
                protocol="ace5_lite",
                data_width=128,
                id_width=5,
                len_width=8,
                attributes="amba",
                mappings=[dict(base="0x00040000", size="0x10000", local_address="0x0")],
            ),
        ],
        topology=dict(
            request=dict(
                nodes=[
                    dict(name="root", clock_domain="fast"),
                    dict(name="leaf", clock_domain="slow"),
                ],
                links=[{"from": "root", "to": "leaf"}],
                entries=[
                    dict(endpoint="s128", node="root"),
                    dict(endpoint="s32", node="root"),
                    dict(endpoint="s128_nopf", node="root"),
                ],
                exits=[
                    dict(endpoint="t32", node="leaf"),
                    dict(endpoint="t128", node="leaf"),
                    dict(endpoint="t32_nowz", node="leaf"),
                    dict(endpoint="t128_nowz", node="leaf"),
                ],
            ),
            response=dict(
                nodes=[
                    dict(name="root", clock_domain="fast"),
                    dict(name="leaf", clock_domain="slow"),
                ],
                links=[{"from": "leaf", "to": "root"}],
                entries=[
                    dict(endpoint="t32", node="leaf"),
                    dict(endpoint="t128", node="leaf"),
                    dict(endpoint="t32_nowz", node="leaf"),
                    dict(endpoint="t128_nowz", node="leaf"),
                ],
                exits=[
                    dict(endpoint="s128", node="root"),
                    dict(endpoint="s32", node="root"),
                    dict(endpoint="s128_nopf", node="root"),
                ],
            ),
        ),
        transport=dict(data_width=64),
        connectivity="all",
        output=dict(backend="verilog", language="verilog_2001"),
    )
    ports = generate_network(cli, work, "ace5_bits_cdc", cfg)
    decls, inits, conn = sv_decls(ports, clocks=("clk_fast", "clk_slow"))
    tb = f'''`timescale 1ns/1ps
module tb;
reg clk_fast = 0, clk_slow = 0;
always #5 clk_fast = ~clk_fast;
always #7 clk_slow = ~clk_slow;
{decls}
nocloom_ace5_bits_cdc dut({conn});

integer errors = 0;
task automatic check(input ok, input string msg);
  if (!ok) begin
    errors = errors + 1;
    $display("CHECK_FAIL: %0s at %0t", msg, $time);
  end
endtask

reg [3:0] t32_snoop, t128_snoop;
reg [1:0] t32_cmo, t128_cmo;
reg [10:0] t32_nid, t128_nid;
reg t32_niden, t128_niden;
reg [4:0] t32_lpid, t128_lpid;
reg t32_lpiden, t128_lpiden;
reg [2:0] t32_rresp_pat [0:3];
reg [2:0] t128_rresp_val = 3'd4;
reg [7:0] mem32 [0:127];
reg [7:0] mem128 [0:127];

// ---- Target t32 (32-bit, slow clock) ----
initial begin : tgt_t32_w
  reg [4:0] id; reg [3:0] snp; reg [1:0] cmo; integer rem, i;
  nl_t_t32_awready = 0; nl_t_t32_wready = 0; nl_t_t32_bvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_slow); nl_t_t32_awready = 1;
    @(posedge clk_slow); while (!nl_t_t32_awvalid) @(posedge clk_slow);
    id = nl_t_t32_awid; snp = nl_t_t32_awsnoop; cmo = nl_t_t32_awcmo;
    t32_snoop = snp; t32_cmo = cmo;
    t32_nid = nl_t_t32_awstashnid; t32_niden = nl_t_t32_awstashniden;
    t32_lpid = nl_t_t32_awstashlpid; t32_lpiden = nl_t_t32_awstashlpiden;
    rem = nl_t_t32_awlen + 1;
    @(negedge clk_slow); nl_t_t32_awready = 0;
    if (snp != 4'd6 && snp != 4'd7 && snp != 4'd12 && snp != 4'd13 && snp != 4'd15) begin
      nl_t_t32_wready = 1;
      for (i = 0; i < rem; i = i + 1) begin
        @(posedge clk_slow); while (!nl_t_t32_wvalid) @(posedge clk_slow);
      end
      @(negedge clk_slow); nl_t_t32_wready = 0;
    end
    nl_t_t32_bid = id; nl_t_t32_bresp = 2'd0; nl_t_t32_bcomp = 1'b1;
    nl_t_t32_bpersist = ((snp == 4'd6 || snp == 4'd10 || snp == 4'd11) && cmo[1]);
    nl_t_t32_bvalid = 1;
    @(posedge clk_slow); while (!nl_t_t32_bready) @(posedge clk_slow);
    @(negedge clk_slow); nl_t_t32_bvalid = 0;
  end
end

initial begin : tgt_t32_r
  reg [4:0] id; integer rem, i;
  nl_t_t32_arready = 0; nl_t_t32_rvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_slow); nl_t_t32_arready = 1;
    @(posedge clk_slow); while (!nl_t_t32_arvalid) @(posedge clk_slow);
    id = nl_t_t32_arid; rem = nl_t_t32_arlen + 1;
    @(negedge clk_slow); nl_t_t32_arready = 0;
    for (i = 0; i < rem; i = i + 1) begin
      @(negedge clk_slow);
      nl_t_t32_rid = id; nl_t_t32_rdata = 32'h1122_3300 | i;
      nl_t_t32_rresp = t32_rresp_pat[i & 3];
      nl_t_t32_rlast = (i == rem - 1);
      nl_t_t32_rvalid = 1;
      @(posedge clk_slow); while (!nl_t_t32_rready) @(posedge clk_slow);
      @(negedge clk_slow); nl_t_t32_rvalid = 0;
    end
  end
end

// ---- Target t128 (128-bit, slow clock) ----
initial begin : tgt_t128_w
  reg [4:0] id; reg [3:0] snp; reg [1:0] cmo; integer rem, i;
  nl_t_t128_awready = 0; nl_t_t128_wready = 0; nl_t_t128_bvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_slow); nl_t_t128_awready = 1;
    @(posedge clk_slow); while (!nl_t_t128_awvalid) @(posedge clk_slow);
    id = nl_t_t128_awid; snp = nl_t_t128_awsnoop; cmo = nl_t_t128_awcmo;
    t128_snoop = snp; t128_cmo = cmo;
    t128_nid = nl_t_t128_awstashnid; t128_niden = nl_t_t128_awstashniden;
    t128_lpid = nl_t_t128_awstashlpid; t128_lpiden = nl_t_t128_awstashlpiden;
    rem = nl_t_t128_awlen + 1;
    @(negedge clk_slow); nl_t_t128_awready = 0;
    if (snp != 4'd6 && snp != 4'd7 && snp != 4'd12 && snp != 4'd13 && snp != 4'd15) begin
      nl_t_t128_wready = 1;
      for (i = 0; i < rem; i = i + 1) begin
        @(posedge clk_slow); while (!nl_t_t128_wvalid) @(posedge clk_slow);
      end
      @(negedge clk_slow); nl_t_t128_wready = 0;
    end
    nl_t_t128_bid = id; nl_t_t128_bresp = 2'd0; nl_t_t128_bcomp = 1'b1;
    nl_t_t128_bpersist = ((snp == 4'd6 || snp == 4'd10 || snp == 4'd11) && cmo[1]);
    nl_t_t128_bvalid = 1;
    @(posedge clk_slow); while (!nl_t_t128_bready) @(posedge clk_slow);
    @(negedge clk_slow); nl_t_t128_bvalid = 0;
  end
end

initial begin : tgt_t128_r
  reg [4:0] id; integer rem, i;
  nl_t_t128_arready = 0; nl_t_t128_rvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_slow); nl_t_t128_arready = 1;
    @(posedge clk_slow); while (!nl_t_t128_arvalid) @(posedge clk_slow);
    id = nl_t_t128_arid; rem = nl_t_t128_arlen + 1;
    @(negedge clk_slow); nl_t_t128_arready = 0;
    for (i = 0; i < rem; i = i + 1) begin
      @(negedge clk_slow);
      nl_t_t128_rid = id; nl_t_t128_rdata = 128'h01234567_89abcdef_fedcba98_76543210;
      nl_t_t128_rresp = t128_rresp_val; nl_t_t128_rlast = (i == rem - 1);
      nl_t_t128_rvalid = 1;
      @(posedge clk_slow); while (!nl_t_t128_rready) @(posedge clk_slow);
      @(negedge clk_slow); nl_t_t128_rvalid = 0;
    end
  end
end

// ---- Targets t32_nowz & t128_nowz (WriteZero expansion across 128->32 and 32->128 + CDC) ----
initial begin : tgt_t32_nowz_w
  reg [4:0] id; reg [31:0] addr; integer rem, i, lane;
  nl_t_t32_nowz_awready = 0; nl_t_t32_nowz_wready = 0; nl_t_t32_nowz_bvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_slow); nl_t_t32_nowz_awready = 1;
    @(posedge clk_slow); while (!nl_t_t32_nowz_awvalid) @(posedge clk_slow);
    id = nl_t_t32_nowz_awid; addr = nl_t_t32_nowz_awaddr; rem = nl_t_t32_nowz_awlen + 1;
    @(negedge clk_slow); nl_t_t32_nowz_awready = 0; nl_t_t32_nowz_wready = 1;
    for (i = 0; i < rem; i = i + 1) begin
      @(posedge clk_slow); while (!nl_t_t32_nowz_wvalid) @(posedge clk_slow);
      for (lane = 0; lane < 4; lane = lane + 1)
        if (nl_t_t32_nowz_wstrb[lane] && (addr + i * 4 + lane) < 128)
          mem32[addr + i * 4 + lane] = nl_t_t32_nowz_wdata[lane*8 +: 8];
    end
    @(negedge clk_slow); nl_t_t32_nowz_wready = 0;
    nl_t_t32_nowz_bid = id; nl_t_t32_nowz_bresp = 2'd0; nl_t_t32_nowz_bvalid = 1;
    @(posedge clk_slow); while (!nl_t_t32_nowz_bready) @(posedge clk_slow);
    @(negedge clk_slow); nl_t_t32_nowz_bvalid = 0;
  end
end

initial begin : tgt_t128_nowz_w
  reg [4:0] id; reg [31:0] addr; integer rem, i, lane;
  nl_t_t128_nowz_awready = 0; nl_t_t128_nowz_wready = 0; nl_t_t128_nowz_bvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_slow); nl_t_t128_nowz_awready = 1;
    @(posedge clk_slow); while (!nl_t_t128_nowz_awvalid) @(posedge clk_slow);
    id = nl_t_t128_nowz_awid; addr = nl_t_t128_nowz_awaddr; rem = nl_t_t128_nowz_awlen + 1;
    @(negedge clk_slow); nl_t_t128_nowz_awready = 0; nl_t_t128_nowz_wready = 1;
    for (i = 0; i < rem; i = i + 1) begin
      @(posedge clk_slow); while (!nl_t_t128_nowz_wvalid) @(posedge clk_slow);
      for (lane = 0; lane < 16; lane = lane + 1)
        if (nl_t_t128_nowz_wstrb[lane] && (addr + i * 16 + lane) < 128)
          mem128[addr + i * 16 + lane] = nl_t_t128_nowz_wdata[lane*8 +: 8];
    end
    @(negedge clk_slow); nl_t_t128_nowz_wready = 0;
    nl_t_t128_nowz_bid = id; nl_t_t128_nowz_bresp = 2'd0; nl_t_t128_nowz_bvalid = 1;
    @(posedge clk_slow); while (!nl_t_t128_nowz_bready) @(posedge clk_slow);
    @(negedge clk_slow); nl_t_t128_nowz_bvalid = 0;
  end
end

task automatic drive_s128_w(
  input [31:0] addr, input [7:0] len, input [3:0] snoop, input [1:0] cmo,
  input [10:0] nid, input niden, input [4:0] lpid, input lpiden, input bit dl
);
  integer i;
  @(negedge clk_fast);
  nl_i_s128_awid = 2'd0; nl_i_s128_awaddr = addr; nl_i_s128_awlen = len;
  nl_i_s128_awsize = 3'd4; nl_i_s128_awburst = 2'd1; nl_i_s128_awcache = 4'b1111;
  nl_i_s128_awlock = 0; nl_i_s128_awprot = 3'b010; nl_i_s128_awdomain = 2'd1;
  nl_i_s128_awsnoop = snoop; nl_i_s128_awcmo = cmo;
  nl_i_s128_awstashnid = nid; nl_i_s128_awstashniden = niden;
  nl_i_s128_awstashlpid = lpid; nl_i_s128_awstashlpiden = lpiden;
  nl_i_s128_awvalid = 1;
  @(posedge clk_fast); while (!nl_i_s128_awready) @(posedge clk_fast);
  @(negedge clk_fast); nl_i_s128_awvalid = 0;
  if (!dl) begin
    for (i = 0; i <= len; i = i + 1) begin
      nl_i_s128_wdata = 128'ha5a5a5a5_5a5a5a5a_01020304_05060708;
      nl_i_s128_wstrb = 16'hffff; nl_i_s128_wlast = (i == len); nl_i_s128_wvalid = 1;
      @(posedge clk_fast); while (!nl_i_s128_wready) @(posedge clk_fast);
      @(negedge clk_fast); nl_i_s128_wvalid = 0;
    end
  end
  nl_i_s128_bready = 1;
  @(posedge clk_fast); while (!nl_i_s128_bvalid) @(posedge clk_fast);
  check(nl_i_s128_bresp === 2'd0, "S128_BRESP");
  @(negedge clk_fast); nl_i_s128_bready = 0;
endtask

task automatic drive_s32_w(
  input [31:0] addr, input [7:0] len, input [3:0] snoop, input [1:0] cmo,
  input [10:0] nid, input niden, input [4:0] lpid, input lpiden, input bit dl
);
  integer i;
  @(negedge clk_fast);
  nl_i_s32_awid = 2'd0; nl_i_s32_awaddr = addr; nl_i_s32_awlen = len;
  nl_i_s32_awsize = 3'd2; nl_i_s32_awburst = 2'd1; nl_i_s32_awcache = 4'b1111;
  nl_i_s32_awlock = 0; nl_i_s32_awprot = 3'b010; nl_i_s32_awdomain = 2'd1;
  nl_i_s32_awsnoop = snoop; nl_i_s32_awcmo = cmo;
  nl_i_s32_awstashnid = nid; nl_i_s32_awstashniden = niden;
  nl_i_s32_awstashlpid = lpid; nl_i_s32_awstashlpiden = lpiden;
  nl_i_s32_awvalid = 1;
  @(posedge clk_fast); while (!nl_i_s32_awready) @(posedge clk_fast);
  @(negedge clk_fast); nl_i_s32_awvalid = 0;
  if (!dl) begin
    for (i = 0; i <= len; i = i + 1) begin
      nl_i_s32_wdata = 32'h5a5a_0000 | i;
      nl_i_s32_wstrb = 4'hf; nl_i_s32_wlast = (i == len); nl_i_s32_wvalid = 1;
      @(posedge clk_fast); while (!nl_i_s32_wready) @(posedge clk_fast);
      @(negedge clk_fast); nl_i_s32_wvalid = 0;
    end
  end
  nl_i_s32_bready = 1;
  @(posedge clk_fast); while (!nl_i_s32_bvalid) @(posedge clk_fast);
  check(nl_i_s32_bresp === 2'd0, "S32_BRESP");
  @(negedge clk_fast); nl_i_s32_bready = 0;
endtask

integer k, pos;
reg [10:0] wnid; reg [4:0] wlpid;
initial begin
  {inits}
  reset_n = 0;
  for (k = 0; k < 128; k = k + 1) begin mem32[k] = 8'hcc; mem128[k] = 8'hcc; end
  repeat (10) @(negedge clk_slow);
  reset_n = 1;
  repeat (4) @(posedge clk_fast);

  // 1) Walking AWCMO (0..3) on BOTH 128->32 (data + dataless) and 32->128 (data + dataless) across CDC!
  for (k = 0; k < 4; k = k + 1) begin
    drive_s128_w(32'h00010000, 8'd3, 4'd6, k[1:0], 11'd0, 0, 5'd0, 0, 1);
    check(t32_snoop == 4'd6 && t32_cmo == k[1:0], $sformatf("WALK_CMO_DL_128_32_%0d", k));
    drive_s128_w(32'h00010040, 8'd0, 4'd10, k[1:0], 11'd0, 0, 5'd0, 0, 0);
    check(t32_snoop == 4'd10 && t32_cmo == k[1:0], $sformatf("WALK_CMO_W_128_32_%0d", k));
    drive_s32_w(32'h00020000, 8'd15, 4'd6, k[1:0], 11'd0, 0, 5'd0, 0, 1);
    check(t128_snoop == 4'd6 && t128_cmo == k[1:0], $sformatf("WALK_CMO_DL_32_128_%0d", k));
    drive_s32_w(32'h00020040, 8'd0, 4'd10, k[1:0], 11'd0, 0, 5'd0, 0, 0);
    check(t128_snoop == 4'd10 && t128_cmo == k[1:0], $sformatf("WALK_CMO_W_32_128_%0d", k));
  end

  // 2) Walking 1s across all 11 bits of AWSTASHNID + 0 + 0x7ff + enable=0 on 128->32 and 32->128!
  for (k = 0; k < 13; k = k + 1) begin
    wnid = (k < 11) ? (11'd1 << k) : ((k == 11) ? 11'd0 : 11'h7ff);
    drive_s128_w(32'h00010080, 8'd0, 4'd8, 2'd0, wnid, 1, 5'd0, 0, 0);
    check(t32_snoop == 4'd8 && t32_niden == 1 && t32_nid == wnid && t32_lpiden == 0, $sformatf("WALK_NID_128_32_%0d", k));
    drive_s32_w(32'h00020080, 8'd0, 4'd8, 2'd0, wnid, 1, 5'd0, 0, 0);
    check(t128_snoop == 4'd8 && t128_niden == 1 && t128_nid == wnid && t128_lpiden == 0, $sformatf("WALK_NID_32_128_%0d", k));
  end
  drive_s128_w(32'h00010080, 8'd0, 4'd8, 2'd0, 11'h555, 0, 5'd0, 0, 0);
  check(t32_niden == 0 && t32_lpiden == 0, "NIDEN_LOW_128_32");
  drive_s32_w(32'h00020080, 8'd0, 4'd8, 2'd0, 11'h555, 0, 5'd0, 0, 0);
  check(t128_niden == 0 && t128_lpiden == 0, "NIDEN_LOW_32_128");

  // 3) Walking 1s across all 5 bits of AWSTASHLPID + 0 + 0x1f on 128->32 and 32->128!
  for (k = 0; k < 7; k = k + 1) begin
    wlpid = (k < 5) ? (5'd1 << k) : ((k == 5) ? 5'd0 : 5'h1f);
    drive_s128_w(32'h000100c0, 8'd3, 4'd12, 2'd0, 11'h2aa, 1, wlpid, 1, 1);
    check(t32_snoop == 4'd12 && t32_niden == 1 && t32_nid == 11'h2aa && t32_lpiden == 1 && t32_lpid == wlpid,
          $sformatf("WALK_LPID_128_32_%0d", k));
    drive_s32_w(32'h000200c0, 8'd15, 4'd13, 2'd0, 11'h555, 1, wlpid, 1, 1);
    check(t128_snoop == 4'd13 && t128_niden == 1 && t128_nid == 11'h555 && t128_lpiden == 1 && t128_lpid == wlpid,
          $sformatf("WALK_LPID_32_128_%0d", k));
  end

  // 4) RRESP PREFETCHED merge across 128->32 + clamping + 32->128 pass-through!
  // 4a: All 4 32-bit sub-beats return PREFETCHED (4) -> s128 sees PREFETCHED (4)
  t32_rresp_pat[0] = 3'd4; t32_rresp_pat[1] = 3'd4; t32_rresp_pat[2] = 3'd4; t32_rresp_pat[3] = 3'd4;
  @(negedge clk_fast);
  nl_i_s128_arid = 2'd0; nl_i_s128_araddr = 32'h00010000; nl_i_s128_arlen = 8'd0;
  nl_i_s128_arsize = 3'd4; nl_i_s128_arburst = 2'd1; nl_i_s128_arcache = 4'b1111;
  nl_i_s128_ardomain = 2'd1; nl_i_s128_arsnoop = 4'd0; nl_i_s128_arvalid = 1;
  @(posedge clk_fast); while (!nl_i_s128_arready) @(posedge clk_fast);
  @(negedge clk_fast); nl_i_s128_arvalid = 0; nl_i_s128_rready = 1;
  @(posedge clk_fast); while (!nl_i_s128_rvalid) @(posedge clk_fast);
  check(nl_i_s128_rresp === 3'd4, $sformatf("PF_ALL4 got=%0d", nl_i_s128_rresp));
  check(nl_i_s128_rdata === 128'h11223303_11223302_11223301_11223300,
        $sformatf("PF_ALL4_DATA got=%0h", nl_i_s128_rdata));
  @(negedge clk_fast); nl_i_s128_rready = 0;

  // 4b: One sub-beat OKAY (0) at each position 0..3 -> OKAY wins over PREFETCHED with intact data!
  for (pos = 0; pos < 4; pos = pos + 1) begin
    t32_rresp_pat[0] = 3'd4; t32_rresp_pat[1] = 3'd4; t32_rresp_pat[2] = 3'd4; t32_rresp_pat[3] = 3'd4;
    t32_rresp_pat[pos] = 3'd0;
    @(negedge clk_fast); nl_i_s128_arvalid = 1;
    @(posedge clk_fast); while (!nl_i_s128_arready) @(posedge clk_fast);
    @(negedge clk_fast); nl_i_s128_arvalid = 0; nl_i_s128_rready = 1;
    @(posedge clk_fast); while (!nl_i_s128_rvalid) @(posedge clk_fast);
    check(nl_i_s128_rresp === 3'd0, $sformatf("PF_MIX_OKAY_%0d got=%0d", pos, nl_i_s128_rresp));
    check(nl_i_s128_rdata === 128'h11223303_11223302_11223301_11223300,
          $sformatf("PF_MIX_OKAY_DATA_%0d got=%0h", pos, nl_i_s128_rdata));
    @(negedge clk_fast); nl_i_s128_rready = 0;
  end

  // 4c: One sub-beat SLVERR (2) + 3 PREFETCHED -> SLVERR wins!
  t32_rresp_pat[0] = 3'd4; t32_rresp_pat[1] = 3'd2; t32_rresp_pat[2] = 3'd4; t32_rresp_pat[3] = 3'd4;
  @(negedge clk_fast); nl_i_s128_arvalid = 1;
  @(posedge clk_fast); while (!nl_i_s128_arready) @(posedge clk_fast);
  @(negedge clk_fast); nl_i_s128_arvalid = 0; nl_i_s128_rready = 1;
  @(posedge clk_fast); while (!nl_i_s128_rvalid) @(posedge clk_fast);
  check(nl_i_s128_rresp === 3'd2, $sformatf("PF_MIX_ERR got=%0d", nl_i_s128_rresp));
  @(negedge clk_fast); nl_i_s128_rready = 0;

  // 4d: Non-prefetch initiator s128_nopf receives 2-bit OKAY (0) when target returns PREFETCHED!
  t32_rresp_pat[0] = 3'd4; t32_rresp_pat[1] = 3'd4; t32_rresp_pat[2] = 3'd4; t32_rresp_pat[3] = 3'd4;
  @(negedge clk_fast);
  nl_i_s128_nopf_arid = 2'd0; nl_i_s128_nopf_araddr = 32'h00010000; nl_i_s128_nopf_arlen = 8'd0;
  nl_i_s128_nopf_arsize = 3'd4; nl_i_s128_nopf_arburst = 2'd1; nl_i_s128_nopf_arcache = 4'b1111;
  nl_i_s128_nopf_ardomain = 2'd1; nl_i_s128_nopf_arsnoop = 4'd0; nl_i_s128_nopf_arvalid = 1;
  @(posedge clk_fast); while (!nl_i_s128_nopf_arready) @(posedge clk_fast);
  @(negedge clk_fast); nl_i_s128_nopf_arvalid = 0; nl_i_s128_nopf_rready = 1;
  @(posedge clk_fast); while (!nl_i_s128_nopf_rvalid) @(posedge clk_fast);
  check(nl_i_s128_nopf_rresp === 2'd0, $sformatf("PF_CLAMP got=%0d", nl_i_s128_nopf_rresp));
  check(nl_i_s128_nopf_rdata === 128'h11223303_11223302_11223301_11223300,
        $sformatf("PF_CLAMP_DATA got=%0h", nl_i_s128_nopf_rdata));
  @(negedge clk_fast); nl_i_s128_nopf_rready = 0;

  // 4e: 32->128 upsized read gets PREFETCHED (4) with exact low-word data
  t128_rresp_val = 3'd4;
  @(negedge clk_fast);
  nl_i_s32_arid = 2'd0; nl_i_s32_araddr = 32'h00020000; nl_i_s32_arlen = 8'd0;
  nl_i_s32_arsize = 3'd2; nl_i_s32_arburst = 2'd1; nl_i_s32_arcache = 4'b1111;
  nl_i_s32_ardomain = 2'd1; nl_i_s32_arsnoop = 4'd0; nl_i_s32_arvalid = 1;
  @(posedge clk_fast); while (!nl_i_s32_arready) @(posedge clk_fast);
  @(negedge clk_fast); nl_i_s32_arvalid = 0; nl_i_s32_rready = 1;
  @(posedge clk_fast); while (!nl_i_s32_rvalid) @(posedge clk_fast);
  check(nl_i_s32_rresp === 3'd4, $sformatf("PF_32_128 got=%0d", nl_i_s32_rresp));
  check(nl_i_s32_rdata === 32'h76543210, $sformatf("PF_32_128_DATA got=%0h", nl_i_s32_rdata));
  @(negedge clk_fast); nl_i_s32_rready = 0;

  // 5) Cross-width + CDC WriteZero expansion: 128->32 (t32_nowz) & 32->128 (t128_nowz)!
  drive_s128_w(32'h00030040, 8'd3, 4'd7, 2'd0, 11'd0, 0, 5'd0, 0, 1);
  for (k = 0; k < 128; k = k + 1)
    check(mem32[k] === ((k >= 64) ? 8'h00 : 8'hcc), $sformatf("WZ_128_32_BYTE_%0d", k));
  drive_s32_w(32'h00040040, 8'd15, 4'd7, 2'd0, 11'd0, 0, 5'd0, 0, 1);
  for (k = 0; k < 128; k = k + 1)
    check(mem128[k] === ((k >= 64) ? 8'h00 : 8'hcc), $sformatf("WZ_32_128_BYTE_%0d", k));

  if (errors == 0) $display("CHECK_PASS ACE5_BITS_CDC");
  else $display("CHECK_FAIL ACE5_BITS_CDC errors=%0d", errors);
  $finish;
end
initial begin #3000000; $display("CHECK_FAIL TIMEOUT_BITS_CDC"); $finish; end
endmodule
'''
    return run_sim(work, cache, tb, "CHECK_PASS ACE5_BITS_CDC")


# ---------------------------------------------------------------------------
# Mode persist: two-part Persist B in both orders, multi-outstanding, pooled IDs
# ---------------------------------------------------------------------------


def run_persist(cli, work, cache):
    p_axi5 = dict(
        shareable=True,
        read_snoop_width=4,
        write_snoop_width=4,
        cmo_on_read=True,
        cmo_on_write=True,
        write_plus_cmo=True,
        persist_cmo=True,
    )
    cfg = dict(
        schema_version=10,
        name="ace5_persist",
        address_width=32,
        clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n")],
        initiators=[
            dict(
                name="cpu",
                clock_domain="main",
                protocol="ace5_lite",
                data_width=64,
                id_width=3,
                len_width=8,
                max_outstanding=4,
                axi5=p_axi5,
            ),
            dict(
                name="cpu_np",
                clock_domain="main",
                protocol="ace5_lite",
                data_width=64,
                id_width=2,
                len_width=8,
                axi5=dict(
                    shareable=True,
                    read_snoop_width=4,
                    write_snoop_width=4,
                    cmo_on_read=True,
                    cmo_on_write=True,
                    write_plus_cmo=True,
                    persist_cmo=False,
                ),
            ),
        ],
        targets=[
            dict(
                name="t_fields",
                clock_domain="main",
                protocol="ace5_lite",
                data_width=64,
                id_width=5,
                len_width=8,
                max_outstanding=4,
                attributes="amba",
                axi5=p_axi5,
                mappings=[dict(base="0x00010000", size="0x10000", local_address="0x0")],
            ),
            dict(
                name="t_pooled",
                clock_domain="main",
                protocol="ace5_lite",
                data_width=64,
                id_width=2,
                id_policy="pooled",
                len_width=8,
                max_outstanding=4,
                attributes="amba",
                axi5=p_axi5,
                mappings=[dict(base="0x00020000", size="0x10000", local_address="0x0")],
            ),
            dict(
                name="t_nopersist",
                clock_domain="main",
                protocol="ace5_lite",
                data_width=64,
                id_width=5,
                len_width=8,
                attributes="amba",
                axi5=dict(
                    shareable=True,
                    read_snoop_width=4,
                    write_snoop_width=4,
                    cmo_on_read=True,
                    cmo_on_write=True,
                    write_plus_cmo=True,
                    persist_cmo=False,
                ),
                mappings=[dict(base="0x00030000", size="0x10000", local_address="0x0")],
            ),
        ],
        transport=dict(data_width=64, max_outstanding=4),
        connectivity="all",
        output=dict(backend="verilog", language="verilog_2001"),
    )
    ports = generate_network(cli, work, "ace5_persist", cfg)
    decls, inits, conn = sv_decls(ports)

    # Response modes encoded in awaddr[11:8] for t_fields and t_pooled:
    #   0: combined (bcomp=1, bpersist=is_p, OKAY)
    #   1: Comp-first (bcomp=1,bp=0,OKAY -> bcomp=0,bp=1,OKAY)
    #   2: Persist-first (bcomp=0,bp=1,OKAY -> bcomp=1,bp=0,OKAY)
    #   3: Comp-SLVERR then Persist-OKAY
    #   4: Comp-OKAY then Persist-SLVERR
    #   5: Hold part 2 until trigger_part2 is asserted (for interleaved multi-outstanding!)
    def responder(name, idw):
        p = f"nl_t_{name}_"
        return f'''
reg [{idw - 1}:0] {name}_q_id [0:7];
reg [3:0] {name}_q_mode [0:7];
reg {name}_q_isp [0:7];
integer {name}_q_head = 0, {name}_q_tail = 0, {name}_aw_cnt = 0;

initial begin : tgt_{name}_rx
  reg [3:0] snp; reg [1:0] cmo; reg [3:0] mode; integer rem, i;
  {p}awready = 0; {p}wready = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_main); {p}awready = 1;
    @(posedge clk_main); while (!{p}awvalid) @(posedge clk_main);
    snp = {p}awsnoop; cmo = {p}awcmo; mode = {p}awaddr[11:8]; rem = {p}awlen + 1;
    {name}_q_id[{name}_q_tail & 7] = {p}awid;
    {name}_q_mode[{name}_q_tail & 7] = mode;
    {name}_q_isp[{name}_q_tail & 7] = ((snp == 4'd6 || snp == 4'd10 || snp == 4'd11) && cmo[1]);
    {name}_aw_cnt = {name}_aw_cnt + 1;
    @(negedge clk_main); {p}awready = 0;
    if (snp != 4'd6) begin
      {p}wready = 1;
      for (i = 0; i < rem; i = i + 1) begin
        @(posedge clk_main); while (!{p}wvalid) @(posedge clk_main);
      end
      @(negedge clk_main); {p}wready = 0;
    end
    {name}_q_tail = {name}_q_tail + 1;
  end
end

task automatic {name}_send_b(input [{idw - 1}:0] bid, input [1:0] resp, input comp, input pers);
  @(negedge clk_main);
  {p}bid = bid; {p}bresp = resp; {p}bcomp = comp; {p}bpersist = pers; {p}bvalid = 1;
  @(posedge clk_main); while (!{p}bready) @(posedge clk_main);
  @(negedge clk_main); {p}bvalid = 0;
endtask

task automatic {name}_wait_aw(input integer n, output [{idw - 1}:0] id);
  while (({name}_q_tail - {name}_q_head) < n) @(posedge clk_main);
  id = {name}_q_id[({name}_q_head + n - 1) & 7];
endtask

initial begin : tgt_{name}_tx
  reg [{idw - 1}:0] id0, id1, id2, id3;
  reg [3:0] m; reg isp;
  {p}bvalid = 0;
  wait (reset_n);
  forever begin
    while ({name}_q_head == {name}_q_tail) @(posedge clk_main);
    m = {name}_q_mode[{name}_q_head & 7];
    if (m == 4'd5) begin
      // Interleaved 4-outstanding batch: wait for all 4 requests!
      while (({name}_q_tail - {name}_q_head) < 4) @(posedge clk_main);
      id0 = {name}_q_id[({name}_q_head + 0) & 7]; // Comp-first CSP
      id1 = {name}_q_id[({name}_q_head + 1) & 7]; // Plain write
      id2 = {name}_q_id[({name}_q_head + 2) & 7]; // Persist-first WPCMO CSDP
      id3 = {name}_q_id[({name}_q_head + 3) & 7]; // Combined CSP
      {name}_send_b(id0, 2'd0, 1'b1, 1'b0); // id0 part 1 (Comp)
      {name}_send_b(id2, 2'd0, 1'b0, 1'b1); // id2 part 1 (Persist)
      {name}_send_b(id1, 2'd0, 1'b1, 1'b0); // id1 completes immediately (non-persist)
      {name}_send_b(id3, 2'd0, 1'b1, 1'b1); // id3 completes immediately (combined)
      {name}_send_b(id0, 2'd0, 1'b0, 1'b1); // id0 part 2 (Persist) -> id0 completes
      {name}_send_b(id2, 2'd2, 1'b1, 1'b0); // id2 part 2 (Comp SLVERR) -> id2 completes SLVERR
      {name}_q_head = {name}_q_head + 4;
    end else if (m >= 4'd6 && m <= 4'd11) begin
      // Same-AWID 2-outstanding Persist sequences. A separate Persist keeps no order, so the
      // target port holds the second persistent CMO until the first has its Persist: each beat
      // waits for the AW of its write only.
      id0 = {name}_q_id[{name}_q_head & 7];
      if (m == 4'd6) begin // cp_cp: Comp0, Persist0, then Comp1, Persist1
        {name}_send_b(id0, 2'd0, 1'b1, 1'b0);
        {name}_send_b(id0, 2'd0, 1'b0, 1'b1);
        {name}_wait_aw(2, id1);
        {name}_send_b(id1, 2'd0, 1'b1, 1'b0);
        {name}_send_b(id1, 2'd0, 1'b0, 1'b1);
      end else if (m == 4'd7) begin // pp_cc
        {name}_send_b(id0, 2'd0, 1'b0, 1'b1);
        {name}_wait_aw(2, id1);
        {name}_send_b(id1, 2'd0, 1'b0, 1'b1);
        {name}_send_b(id0, 2'd0, 1'b1, 1'b0);
        {name}_send_b(id1, 2'd0, 1'b1, 1'b0);
      end else if (m == 4'd8) begin // pc_pc with Persist error on tx0
        {name}_send_b(id0, 2'd2, 1'b0, 1'b1);
        {name}_send_b(id0, 2'd0, 1'b1, 1'b0);
        {name}_wait_aw(2, id1);
        {name}_send_b(id1, 2'd0, 1'b0, 1'b1);
        {name}_send_b(id1, 2'd0, 1'b1, 1'b0);
      end else if (m == 4'd9) begin // cn_p: persist tx0 Comp, plain tx1 Comp, persist tx0 Persist
        {name}_send_b(id0, 2'd0, 1'b1, 1'b0);
        {name}_wait_aw(2, id1);
        {name}_send_b(id1, 2'd0, 1'b1, 1'b0);
        {name}_send_b(id0, 2'd0, 1'b0, 1'b1);
      end else if (m == 4'd10) begin // pn_c: persist tx0 Persist, persist tx0 Comp, plain tx1 Comp
        {name}_send_b(id0, 2'd0, 1'b0, 1'b1);
        {name}_send_b(id0, 2'd0, 1'b1, 1'b0);
        {name}_wait_aw(2, id1);
        {name}_send_b(id1, 2'd0, 1'b1, 1'b0);
      end else begin // m == 11: cp_cp with Comp error on tx1
        {name}_send_b(id0, 2'd0, 1'b1, 1'b0);
        {name}_send_b(id0, 2'd0, 1'b0, 1'b1);
        {name}_wait_aw(2, id1);
        {name}_send_b(id1, 2'd2, 1'b1, 1'b0);
        {name}_send_b(id1, 2'd0, 1'b0, 1'b1);
      end
      {name}_q_head = {name}_q_head + 2;
    end else begin
      id0 = {name}_q_id[{name}_q_head & 7];
      isp = {name}_q_isp[{name}_q_head & 7];
      {name}_q_head = {name}_q_head + 1;
      if (!isp || m == 4'd0) begin
        {name}_send_b(id0, 2'd0, 1'b1, isp);
      end else if (m == 4'd1) begin
        {name}_send_b(id0, 2'd0, 1'b1, 1'b0);
        repeat (2) @(posedge clk_main);
        {name}_send_b(id0, 2'd0, 1'b0, 1'b1);
      end else if (m == 4'd2) begin
        {name}_send_b(id0, 2'd0, 1'b0, 1'b1);
        repeat (2) @(posedge clk_main);
        {name}_send_b(id0, 2'd0, 1'b1, 1'b0);
      end else if (m == 4'd3) begin
        {name}_send_b(id0, 2'd2, 1'b1, 1'b0);
        {name}_send_b(id0, 2'd0, 1'b0, 1'b1);
      end else if (m == 4'd4) begin
        {name}_send_b(id0, 2'd0, 1'b1, 1'b0);
        {name}_send_b(id0, 2'd2, 1'b0, 1'b1);
      end
    end
  end
end

initial begin : tgt_{name}_r
  reg [{idw - 1}:0] id;
  {p}arready = 0; {p}rvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_main); {p}arready = 1;
    @(posedge clk_main); while (!{p}arvalid) @(posedge clk_main);
    id = {p}arid;
    check({p}arsnoop == 4'd10 && {p}arlen == 8'd7, "{name}_AR_CSP");
    @(negedge clk_main); {p}arready = 0;
    {p}rid = id; {p}rdata = 64'd0; {p}rresp = 2'd0; {p}rlast = 1'b1; {p}rvalid = 1;
    @(posedge clk_main); while (!{p}rready) @(posedge clk_main);
    @(negedge clk_main); {p}rvalid = 0;
  end
end
'''

    tb = f'''`timescale 1ns/1ps
module tb;
reg clk_main = 0;
always #5 clk_main = ~clk_main;
{decls}
nocloom_ace5_persist dut({conn});

integer errors = 0;
task automatic check(input ok, input string msg);
  if (!ok) begin
    errors = errors + 1;
    $display("CHECK_FAIL: %0s at %0t", msg, $time);
  end
endtask

{responder("t_fields", 5)}
{responder("t_pooled", 2)}

integer nopersist_aw = 0, nopersist_ar = 0;
always @(posedge clk_main) if (reset_n) begin
  if (nl_t_t_nopersist_awvalid) nopersist_aw <= nopersist_aw + 1;
  if (nl_t_t_nopersist_arvalid) nopersist_ar <= nopersist_ar + 1;
end

task automatic issue_w(
  input [2:0] id, input [31:0] addr, input [7:0] len, input [3:0] snoop, input [1:0] cmo, input bit dl
);
  integer i;
  @(negedge clk_main);
  nl_i_cpu_awid = id; nl_i_cpu_awaddr = addr; nl_i_cpu_awlen = len;
  nl_i_cpu_awsize = 3'd3; nl_i_cpu_awburst = 2'd1; nl_i_cpu_awcache = 4'b1111;
  nl_i_cpu_awlock = 0; nl_i_cpu_awprot = 3'b010; nl_i_cpu_awdomain = 2'd1;
  nl_i_cpu_awsnoop = snoop; nl_i_cpu_awcmo = cmo; nl_i_cpu_awvalid = 1;
  @(posedge clk_main); while (!nl_i_cpu_awready) @(posedge clk_main);
  @(negedge clk_main); nl_i_cpu_awvalid = 0;
  if (!dl) begin
    for (i = 0; i <= len; i = i + 1) begin
      nl_i_cpu_wdata = 64'h1234_5678_9abc_def0; nl_i_cpu_wstrb = 8'hff;
      nl_i_cpu_wlast = (i == len); nl_i_cpu_wvalid = 1;
      @(posedge clk_main); while (!nl_i_cpu_wready) @(posedge clk_main);
      @(negedge clk_main); nl_i_cpu_wvalid = 0;
    end
  end
endtask

task automatic take_b(input [2:0] exp_id, input [1:0] exp_resp, input bit exp_pers, input string tag);
  nl_i_cpu_bready = 1;
  @(posedge clk_main); while (!nl_i_cpu_bvalid) @(posedge clk_main);
  check(nl_i_cpu_bid === exp_id, $sformatf("%0s bid got=%0d exp=%0d", tag, nl_i_cpu_bid, exp_id));
  check(nl_i_cpu_bresp === exp_resp, $sformatf("%0s bresp got=%0d exp=%0d", tag, nl_i_cpu_bresp, exp_resp));
  check(nl_i_cpu_bcomp === 1'b1, $sformatf("%0s bcomp", tag));
  check(nl_i_cpu_bpersist === exp_pers, $sformatf("%0s bpersist got=%0b exp=%0b", tag, nl_i_cpu_bpersist, exp_pers));
  @(negedge clk_main); nl_i_cpu_bready = 0;
endtask

task automatic run_target_suite(input [31:0] base, input string tname);
  integer got; reg [3:0] seen_mask;
  // Single-outstanding: combined, Comp-first, Persist-first, Comp-err, Persist-err, non-persist CMO, plain
  issue_w(3'd0, base | 32'h000, 8'd7, 4'd6, 2'd2, 1); take_b(3'd0, 2'd0, 1, $sformatf("%0s_COMB_CSP", tname));
  issue_w(3'd1, base | 32'h100, 8'd7, 4'd6, 2'd3, 1); take_b(3'd1, 2'd0, 1, $sformatf("%0s_COMP1_CSDP", tname));
  issue_w(3'd2, base | 32'h200, 8'd7, 4'd6, 2'd2, 1); take_b(3'd2, 2'd0, 1, $sformatf("%0s_PERS1_CSP", tname));
  issue_w(3'd3, base | 32'h300, 8'd0, 4'd10, 2'd2, 0); take_b(3'd3, 2'd2, 1, $sformatf("%0s_COMP_ERR", tname));
  issue_w(3'd4, base | 32'h400, 8'd7, 4'd11, 2'd3, 0); take_b(3'd4, 2'd2, 1, $sformatf("%0s_PERS_ERR", tname));
  issue_w(3'd5, base | 32'h040, 8'd7, 4'd6, 2'd0, 1); take_b(3'd5, 2'd0, 0, $sformatf("%0s_NONPERS_CS", tname));
  issue_w(3'd6, base | 32'h080, 8'd0, 4'd0, 2'd0, 0); take_b(3'd6, 2'd0, 0, $sformatf("%0s_PLAIN_W", tname));

  // Multi-outstanding interleaved batch (4 in flight at once!)
  issue_w(3'd0, base | 32'h500, 8'd7, 4'd6, 2'd2, 1);
  issue_w(3'd1, base | 32'h540, 8'd0, 4'd0, 2'd0, 0);
  issue_w(3'd2, base | 32'h580, 8'd0, 4'd10, 2'd3, 0);
  issue_w(3'd3, base | 32'h5c0, 8'd7, 4'd6, 2'd2, 1);
  seen_mask = 4'b0;
  for (got = 0; got < 4; got = got + 1) begin
    nl_i_cpu_bready = 1;
    @(posedge clk_main); while (!nl_i_cpu_bvalid) @(posedge clk_main);
    check(nl_i_cpu_bcomp === 1'b1, $sformatf("%0s_BATCH_BCOMP", tname));
    check(!seen_mask[nl_i_cpu_bid[1:0]], $sformatf("%0s_BATCH_DUP_ID", tname));
    seen_mask[nl_i_cpu_bid[1:0]] = 1'b1;
    if (nl_i_cpu_bid == 3'd0) check(nl_i_cpu_bresp === 2'd0 && nl_i_cpu_bpersist === 1'b1, $sformatf("%0s_B0", tname));
    else if (nl_i_cpu_bid == 3'd1) check(nl_i_cpu_bresp === 2'd0 && nl_i_cpu_bpersist === 1'b0, $sformatf("%0s_B1", tname));
    else if (nl_i_cpu_bid == 3'd2) check(nl_i_cpu_bresp === 2'd2 && nl_i_cpu_bpersist === 1'b1, $sformatf("%0s_B2", tname));
    else if (nl_i_cpu_bid == 3'd3) check(nl_i_cpu_bresp === 2'd0 && nl_i_cpu_bpersist === 1'b1, $sformatf("%0s_B3", tname));
    else check(0, $sformatf("%0s_B_BAD_ID", tname));
    @(negedge clk_main); nl_i_cpu_bready = 0;
  end
  check(seen_mask == 4'b1111, $sformatf("%0s_BATCH_ALL4", tname));

  // Same-AWID 2-outstanding Persist sequences (cp_cp, pp_cc, pc_pc_err, cn_p, pn_c, cp_cp_err):
  issue_w(3'd1, base | 32'h600, 8'd7, 4'd6, 2'd2, 1);
  issue_w(3'd1, base | 32'h640, 8'd7, 4'd6, 2'd3, 1);
  take_b(3'd1, 2'd0, 1, $sformatf("%0s_SAME_CPCP_0", tname));
  take_b(3'd1, 2'd0, 1, $sformatf("%0s_SAME_CPCP_1", tname));

  issue_w(3'd2, base | 32'h700, 8'd7, 4'd6, 2'd2, 1);
  issue_w(3'd2, base | 32'h740, 8'd7, 4'd6, 2'd3, 1);
  take_b(3'd2, 2'd0, 1, $sformatf("%0s_SAME_PPCC_0", tname));
  take_b(3'd2, 2'd0, 1, $sformatf("%0s_SAME_PPCC_1", tname));

  issue_w(3'd3, base | 32'h800, 8'd7, 4'd6, 2'd2, 1);
  issue_w(3'd3, base | 32'h840, 8'd7, 4'd6, 2'd2, 1);
  take_b(3'd3, 2'd2, 1, $sformatf("%0s_SAME_PCPC_0", tname));
  take_b(3'd3, 2'd0, 1, $sformatf("%0s_SAME_PCPC_1", tname));

  issue_w(3'd4, base | 32'h900, 8'd7, 4'd6, 2'd2, 1);
  issue_w(3'd4, base | 32'h940, 8'd0, 4'd0, 2'd0, 0);
  take_b(3'd4, 2'd0, 1, $sformatf("%0s_SAME_CNP_PERS", tname));
  take_b(3'd4, 2'd0, 0, $sformatf("%0s_SAME_CNP_PLAIN", tname));

  issue_w(3'd5, base | 32'ha00, 8'd7, 4'd6, 2'd2, 1);
  issue_w(3'd5, base | 32'ha40, 8'd0, 4'd0, 2'd0, 0);
  take_b(3'd5, 2'd0, 1, $sformatf("%0s_SAME_PNC_PERS", tname));
  take_b(3'd5, 2'd0, 0, $sformatf("%0s_SAME_PNC_PLAIN", tname));

  issue_w(3'd6, base | 32'hb00, 8'd7, 4'd6, 2'd2, 1);
  issue_w(3'd6, base | 32'hb40, 8'd7, 4'd6, 2'd2, 1);
  take_b(3'd6, 2'd0, 1, $sformatf("%0s_SAME_CPCP_ERR_0", tname));
  take_b(3'd6, 2'd2, 1, $sformatf("%0s_SAME_CPCP_ERR_1", tname));

  // Follow-up persist write proves zero pooled/slot leak after batch!
  issue_w(3'd7, base | 32'h200, 8'd7, 4'd6, 2'd3, 1); take_b(3'd7, 2'd0, 1, $sformatf("%0s_POST_BATCH", tname));

  // AR CleanSharedPersist
  @(negedge clk_main);
  nl_i_cpu_arid = 3'd2; nl_i_cpu_araddr = base; nl_i_cpu_arlen = 8'd7;
  nl_i_cpu_arsize = 3'd3; nl_i_cpu_arburst = 2'd1; nl_i_cpu_arcache = 4'b1111;
  nl_i_cpu_ardomain = 2'd1; nl_i_cpu_arsnoop = 4'd10; nl_i_cpu_arvalid = 1;
  @(posedge clk_main); while (!nl_i_cpu_arready) @(posedge clk_main);
  @(negedge clk_main); nl_i_cpu_arvalid = 0; nl_i_cpu_rready = 1;
  @(posedge clk_main); while (!nl_i_cpu_rvalid) @(posedge clk_main);
  check(nl_i_cpu_rresp === 2'd0 && nl_i_cpu_rlast === 1'b1, $sformatf("%0s_AR_CSP_OK", tname));
  @(negedge clk_main); nl_i_cpu_rready = 0;
endtask

initial begin
  {inits}
  reset_n = 0;
  repeat (8) @(negedge clk_main);
  reset_n = 1;
  repeat (2) @(posedge clk_main);

  run_target_suite(32'h00010000, "FIELDS");
  run_target_suite(32'h00020000, "POOLED");

  // Non-persist target rejects AW CSP/CSDP and AR CSP locally with zero target access!
  issue_w(3'd0, 32'h00030000, 8'd7, 4'd6, 2'd2, 1); take_b(3'd0, 2'd2, 1, "NOPERS_AW_CSP");
  issue_w(3'd1, 32'h00030040, 8'd0, 4'd10, 2'd3, 0); take_b(3'd1, 2'd2, 1, "NOPERS_WPCMO_CSDP");
  @(negedge clk_main);
  nl_i_cpu_arid = 3'd1; nl_i_cpu_araddr = 32'h00030000; nl_i_cpu_arlen = 8'd7;
  nl_i_cpu_arsize = 3'd3; nl_i_cpu_arburst = 2'd1; nl_i_cpu_arcache = 4'b1111;
  nl_i_cpu_ardomain = 2'd1; nl_i_cpu_arsnoop = 4'd10; nl_i_cpu_arvalid = 1;
  @(posedge clk_main); while (!nl_i_cpu_arready) @(posedge clk_main);
  @(negedge clk_main); nl_i_cpu_arvalid = 0; nl_i_cpu_rready = 1;
  @(posedge clk_main); while (!nl_i_cpu_rvalid) @(posedge clk_main);
  check(nl_i_cpu_rresp === 2'd2 && nl_i_cpu_rlast === 1'b1, "NOPERS_AR_CSP_ERR");
  @(negedge clk_main); nl_i_cpu_rready = 0;
  check(nopersist_aw == 0 && nopersist_ar == 0, "NOPERS_NO_LEAK");

  // Non-persist initiator cpu_np sending AWCMO[1]=1 gets local SLVERR with zero leak to t_fields!
  begin
    integer pre_aw;
    pre_aw = t_fields_aw_cnt;
    @(negedge clk_main);
    nl_i_cpu_np_awid = 2'd0; nl_i_cpu_np_awaddr = 32'h00010000; nl_i_cpu_np_awlen = 8'd7;
    nl_i_cpu_np_awsize = 3'd3; nl_i_cpu_np_awburst = 2'd1; nl_i_cpu_np_awcache = 4'b1111;
    nl_i_cpu_np_awdomain = 2'd1; nl_i_cpu_np_awsnoop = 4'd6; nl_i_cpu_np_awcmo = 2'd2;
    nl_i_cpu_np_awvalid = 1;
    @(posedge clk_main); while (!nl_i_cpu_np_awready) @(posedge clk_main);
    @(negedge clk_main); nl_i_cpu_np_awvalid = 0; nl_i_cpu_np_bready = 1;
    @(posedge clk_main); while (!nl_i_cpu_np_bvalid) @(posedge clk_main);
    check(nl_i_cpu_np_bresp === 2'd2, "NP_INIT_CSP_SLVERR");
    @(negedge clk_main); nl_i_cpu_np_bready = 0;
    check(t_fields_aw_cnt == pre_aw, "NP_INIT_NO_LEAK");
  end

  if (errors == 0) $display("CHECK_PASS ACE5_PERSIST");
  else $display("CHECK_FAIL ACE5_PERSIST errors=%0d", errors);
  $finish;
end
initial begin #2000000; $display("CHECK_FAIL TIMEOUT_PERSIST"); $finish; end
endmodule
'''
    return run_sim(work, cache, tb, "CHECK_PASS ACE5_PERSIST")


# ---------------------------------------------------------------------------
# Mode check: interface_check: all clean traffic & fault injection
# ---------------------------------------------------------------------------


def run_check(cli, work, cache):
    chk_axi5 = dict(
        shareable=True,
        read_snoop_width=4,
        write_snoop_width=5,
        cmo_on_write=True,
        write_plus_cmo=True,
        persist_cmo=True,
        cache_stash="full",
        stash_nid=True,
        stash_lpid=True,
        prefetch=True,
        write_deferrable=True,
        interface_check="all",
    )
    cfg = dict(
        schema_version=10,
        name="ace5_op_chk",
        address_width=32,
        clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n")],
        initiators=[
            dict(
                name="cpu",
                clock_domain="main",
                protocol="ace5_lite",
                data_width=64,
                id_width=2,
                len_width=8,
                axi5=chk_axi5,
            )
        ],
        targets=[
            dict(
                name="ram",
                clock_domain="main",
                protocol="ace5_lite",
                data_width=64,
                id_width=4,
                len_width=8,
                attributes="amba",
                axi5=chk_axi5,
                mappings=[dict(base="0x0", size="0x10000", local_address="0x0")],
            )
        ],
        transport=dict(data_width=64),
        connectivity="all",
        output=dict(backend="verilog", language="verilog_2001"),
    )
    ports = generate_network(cli, work, "ace5_op_chk", cfg)
    derived = {
        "nl_i_cpu_awvalidchk": "~nl_i_cpu_awvalid",
        "nl_i_cpu_awidchk": "~^nl_i_cpu_awid",
        "nl_i_cpu_awaddrchk": "{ ~^nl_i_cpu_awaddr[31:24], ~^nl_i_cpu_awaddr[23:16], ~^nl_i_cpu_awaddr[15:8], ~^nl_i_cpu_awaddr[7:0] }",
        "nl_i_cpu_awlenchk": "~^nl_i_cpu_awlen",
        "nl_i_cpu_awctlchk0": "~^{nl_i_cpu_awprot, nl_i_cpu_awlock, nl_i_cpu_awburst, nl_i_cpu_awsize}",
        "nl_i_cpu_awctlchk1": "~^nl_i_cpu_awcache",
        "nl_i_cpu_awctlchk2": "~^{nl_i_cpu_awsnoop, nl_i_cpu_awdomain}",
        "nl_i_cpu_awctlchk3": "(~^nl_i_cpu_awcmo) ^ inj_awctlchk3",
        "nl_i_cpu_awstashnidchk": "(~^{nl_i_cpu_awstashniden, nl_i_cpu_awstashnid}) ^ inj_nidchk",
        "nl_i_cpu_awstashlpidchk": "(~^{nl_i_cpu_awstashlpiden, nl_i_cpu_awstashlpid}) ^ inj_lpidchk",
        "nl_i_cpu_wvalidchk": "~nl_i_cpu_wvalid",
        "nl_i_cpu_wdatachk": "{"
        + ", ".join(f"~^nl_i_cpu_wdata[{i*8+7}:{i*8}]" for i in range(7, -1, -1))
        + "}",
        "nl_i_cpu_wstrbchk": "~^nl_i_cpu_wstrb",
        "nl_i_cpu_wlastchk": "~nl_i_cpu_wlast",
        "nl_i_cpu_breadychk": "~nl_i_cpu_bready",
        "nl_i_cpu_arvalidchk": "~nl_i_cpu_arvalid",
        "nl_i_cpu_aridchk": "~^nl_i_cpu_arid",
        "nl_i_cpu_araddrchk": "{ ~^nl_i_cpu_araddr[31:24], ~^nl_i_cpu_araddr[23:16], ~^nl_i_cpu_araddr[15:8], ~^nl_i_cpu_araddr[7:0] }",
        "nl_i_cpu_arlenchk": "~^nl_i_cpu_arlen",
        "nl_i_cpu_arctlchk0": "~^{nl_i_cpu_arprot, nl_i_cpu_arlock, nl_i_cpu_arburst, nl_i_cpu_arsize}",
        "nl_i_cpu_arctlchk1": "~^nl_i_cpu_arcache",
        "nl_i_cpu_arctlchk2": "~^{nl_i_cpu_arsnoop, nl_i_cpu_ardomain}",
        "nl_i_cpu_rreadychk": "~nl_i_cpu_rready",
        "nl_t_ram_awreadychk": "~nl_t_ram_awready",
        "nl_t_ram_wreadychk": "~nl_t_ram_wready",
        "nl_t_ram_bvalidchk": "~nl_t_ram_bvalid",
        "nl_t_ram_bidchk": "~^nl_t_ram_bid",
        "nl_t_ram_brespchk": "(~^{nl_t_ram_bpersist, nl_t_ram_bcomp, nl_t_ram_bresp}) ^ inj_brespchk",
        "nl_t_ram_arreadychk": "~nl_t_ram_arready",
        "nl_t_ram_rvalidchk": "~nl_t_ram_rvalid",
        "nl_t_ram_ridchk": "~^nl_t_ram_rid",
        "nl_t_ram_rdatachk": "{"
        + ", ".join(f"~^nl_t_ram_rdata[{i*8+7}:{i*8}]" for i in range(7, -1, -1))
        + "}",
        "nl_t_ram_rrespchk": "(~^nl_t_ram_rresp) ^ inj_rrespchk",
        "nl_t_ram_rlastchk": "~nl_t_ram_rlast",
    }
    decls, inits, conn = sv_decls(ports, derived=derived)
    tb = f'''`timescale 1ns/1ps
module tb;
reg clk_main = 0;
always #5 clk_main = ~clk_main;
reg inj_awctlchk3 = 0, inj_nidchk = 0, inj_lpidchk = 0, inj_brespchk = 0, inj_rrespchk = 0;
{decls}
nocloom_ace5_op_chk dut({conn});

integer errors = 0;
reg expect_clean = 1'b1;
reg [4:0] seen_i_err = 5'b0, seen_t_err = 5'b0;

task automatic check(input ok, input string msg);
  if (!ok) begin
    errors = errors + 1;
    $display("CHECK_FAIL: %0s at %0t", msg, $time);
  end
endtask

always @(posedge clk_main) if (reset_n) begin
  seen_i_err <= seen_i_err | nl_i_cpu_check_error;
  seen_t_err <= seen_t_err | nl_t_ram_check_error;
  if (expect_clean) begin
    check(nl_i_cpu_check_error == 5'b0, $sformatf("CLEAN_I_ERR=%b", nl_i_cpu_check_error));
    check(nl_t_ram_check_error == 5'b0, $sformatf("CLEAN_T_ERR=%b", nl_t_ram_check_error));
  end
  if (nl_t_ram_awvalid) begin
    check(nl_t_ram_awctlchk3 === (~^nl_t_ram_awcmo), "DUT_AWCTLCHK3");
    check(nl_t_ram_awstashnidchk === (~^{{nl_t_ram_awstashniden, nl_t_ram_awstashnid}}), "DUT_NIDCHK");
    check(nl_t_ram_awstashlpidchk === (~^{{nl_t_ram_awstashlpiden, nl_t_ram_awstashlpid}}), "DUT_LPIDCHK");
  end
  if (nl_i_cpu_bvalid)
    check(nl_i_cpu_brespchk === (~^{{nl_i_cpu_bpersist, nl_i_cpu_bcomp, nl_i_cpu_bresp}}), "DUT_BRESPCHK");
  if (nl_i_cpu_rvalid)
    check(nl_i_cpu_rrespchk === (~^nl_i_cpu_rresp), "DUT_RRESPCHK");
end

initial begin : tgt_w
  reg [3:0] id; reg [4:0] snp; reg [1:0] cmo; integer rem, i;
  nl_t_ram_awready = 0; nl_t_ram_wready = 0; nl_t_ram_bvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_ram_awready = 1;
    @(posedge clk_main); while (!nl_t_ram_awvalid) @(posedge clk_main);
    id = nl_t_ram_awid; snp = nl_t_ram_awsnoop; cmo = nl_t_ram_awcmo; rem = nl_t_ram_awlen + 1;
    @(negedge clk_main); nl_t_ram_awready = 0;
    if (snp != 5'd6 && snp != 5'd12 && snp != 5'd13 && snp != 5'd15) begin
      nl_t_ram_wready = 1;
      for (i = 0; i < rem; i = i + 1) begin
        @(posedge clk_main); while (!nl_t_ram_wvalid) @(posedge clk_main);
      end
      @(negedge clk_main); nl_t_ram_wready = 0;
    end
    if ((snp == 5'd6 || snp == 5'd10 || snp == 5'd11) && cmo[1]) begin
      nl_t_ram_bid = id; nl_t_ram_bresp = 3'd0; nl_t_ram_bcomp = 1'b1; nl_t_ram_bpersist = 1'b0; nl_t_ram_bvalid = 1;
      @(posedge clk_main); while (!nl_t_ram_bready) @(posedge clk_main);
      @(negedge clk_main); nl_t_ram_bvalid = 0;
      nl_t_ram_bid = id; nl_t_ram_bresp = 3'd0; nl_t_ram_bcomp = 1'b0; nl_t_ram_bpersist = 1'b1; nl_t_ram_bvalid = 1;
      @(posedge clk_main); while (!nl_t_ram_bready) @(posedge clk_main);
      @(negedge clk_main); nl_t_ram_bvalid = 0;
    end else begin
      nl_t_ram_bid = id; nl_t_ram_bresp = (snp == 5'd16) ? 3'd4 : 3'd0;
      nl_t_ram_bcomp = 1'b1; nl_t_ram_bpersist = 1'b0; nl_t_ram_bvalid = 1;
      @(posedge clk_main); while (!nl_t_ram_bready) @(posedge clk_main);
      @(negedge clk_main); nl_t_ram_bvalid = 0;
    end
  end
end

initial begin : tgt_r
  reg [3:0] id;
  nl_t_ram_arready = 0; nl_t_ram_rvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_ram_arready = 1;
    @(posedge clk_main); while (!nl_t_ram_arvalid) @(posedge clk_main);
    id = nl_t_ram_arid;
    @(negedge clk_main); nl_t_ram_arready = 0;
    nl_t_ram_rid = id; nl_t_ram_rdata = 64'h55aa_1234_5678_9abc;
    nl_t_ram_rresp = 3'd4; nl_t_ram_rlast = 1'b1; nl_t_ram_rvalid = 1;
    @(posedge clk_main); while (!nl_t_ram_rready) @(posedge clk_main);
    @(negedge clk_main); nl_t_ram_rvalid = 0;
  end
end

task automatic do_w(input [7:0] len, input [3:0] cache, input [1:0] dom, input [4:0] snoop,
                    input [1:0] cmo, input [10:0] nid, input niden, input [4:0] lpid, input lpiden, input bit dl);
  integer i;
  @(negedge clk_main);
  nl_i_cpu_awid = 2'd0; nl_i_cpu_awaddr = 32'h0; nl_i_cpu_awlen = len;
  nl_i_cpu_awsize = 3'd3; nl_i_cpu_awburst = 2'd1; nl_i_cpu_awcache = cache;
  nl_i_cpu_awlock = 0; nl_i_cpu_awprot = 3'b010; nl_i_cpu_awdomain = dom;
  nl_i_cpu_awsnoop = snoop; nl_i_cpu_awcmo = cmo;
  nl_i_cpu_awstashnid = nid; nl_i_cpu_awstashniden = niden;
  nl_i_cpu_awstashlpid = lpid; nl_i_cpu_awstashlpiden = lpiden;
  nl_i_cpu_awvalid = 1;
  @(posedge clk_main); while (!nl_i_cpu_awready) @(posedge clk_main);
  @(negedge clk_main); nl_i_cpu_awvalid = 0;
  if (!dl) begin
    for (i = 0; i <= len; i = i + 1) begin
      nl_i_cpu_wdata = 64'h1111_2222_3333_4444; nl_i_cpu_wstrb = 8'hff;
      nl_i_cpu_wlast = (i == len); nl_i_cpu_wvalid = 1;
      @(posedge clk_main); while (!nl_i_cpu_wready) @(posedge clk_main);
      @(negedge clk_main); nl_i_cpu_wvalid = 0;
    end
  end
  nl_i_cpu_bready = 1;
  @(posedge clk_main); while (!nl_i_cpu_bvalid) @(posedge clk_main);
  @(negedge clk_main); nl_i_cpu_bready = 0;
endtask

task automatic do_r;
  @(negedge clk_main);
  nl_i_cpu_arid = 2'd0; nl_i_cpu_araddr = 32'h0; nl_i_cpu_arlen = 8'd0;
  nl_i_cpu_arsize = 3'd3; nl_i_cpu_arburst = 2'd1; nl_i_cpu_arcache = 4'b1111;
  nl_i_cpu_ardomain = 2'd1; nl_i_cpu_arsnoop = 4'd0; nl_i_cpu_arvalid = 1;
  @(posedge clk_main); while (!nl_i_cpu_arready) @(posedge clk_main);
  @(negedge clk_main); nl_i_cpu_arvalid = 0; nl_i_cpu_rready = 1;
  @(posedge clk_main); while (!nl_i_cpu_rvalid) @(posedge clk_main);
  check(nl_i_cpu_rresp === 3'd4, "CHK_RPREFETCHED");
  @(negedge clk_main); nl_i_cpu_rready = 0;
endtask

initial begin
  {inits}
  reset_n = 0;
  repeat (8) @(negedge clk_main);
  reset_n = 1;
  repeat (2) @(posedge clk_main);

  // Clean traffic: CSP (two-part B + BPERSIST), WUPS (NID+LPID), Prefetch, WriteDeferrable (DEFER), Read (PREFETCHED)
  expect_clean = 1'b1;
  do_w(8'd0, 4'b1111, 2'd1, 5'd10, 2'd2, 11'd0, 0, 5'd0, 0, 0);
  do_w(8'd0, 4'b1111, 2'd1, 5'd8, 2'd0, 11'h5a5, 1, 5'h1a, 1, 0);
  do_w(8'd7, 4'b1111, 2'd1, 5'd15, 2'd0, 11'd0, 0, 5'd0, 0, 1);
  do_w(8'd7, 4'b0010, 2'd3, 5'd16, 2'd0, 11'd0, 0, 5'd0, 0, 0);
  do_r();
  repeat (4) @(posedge clk_main);
  check(seen_i_err == 5'b0 && seen_t_err == 5'b0, "CLEAN_ALL_ZERO");

  // Fault injection: AWCTLCHK3, AWSTASHNIDCHK, AWSTASHLPIDCHK -> initiator AW bit (0)
  expect_clean = 1'b0;
  seen_i_err = 5'b0; inj_awctlchk3 = 1;
  do_w(8'd0, 4'b1111, 2'd1, 5'd10, 2'd1, 11'd0, 0, 5'd0, 0, 0);
  inj_awctlchk3 = 0; repeat (2) @(posedge clk_main);
  check(seen_i_err[0], "INJ_AWCTLCHK3");

  seen_i_err = 5'b0; inj_nidchk = 1;
  do_w(8'd0, 4'b1111, 2'd1, 5'd8, 2'd0, 11'h111, 1, 5'd0, 0, 0);
  inj_nidchk = 0; repeat (2) @(posedge clk_main);
  check(seen_i_err[0], "INJ_AWSTASHNIDCHK");

  seen_i_err = 5'b0; inj_lpidchk = 1;
  do_w(8'd0, 4'b1111, 2'd1, 5'd8, 2'd0, 11'h111, 1, 5'h05, 1, 0);
  inj_lpidchk = 0; repeat (2) @(posedge clk_main);
  check(seen_i_err[0], "INJ_AWSTASHLPIDCHK");

  // Fault injection: BRESPCHK (target B bit 2) & RRESPCHK (target R bit 4)
  seen_t_err = 5'b0; inj_brespchk = 1;
  do_w(8'd0, 4'b1111, 2'd1, 5'd10, 2'd2, 11'd0, 0, 5'd0, 0, 0);
  inj_brespchk = 0; repeat (2) @(posedge clk_main);
  check(seen_t_err[2], "INJ_BRESPCHK");

  seen_t_err = 5'b0; inj_rrespchk = 1;
  do_r();
  inj_rrespchk = 0; repeat (2) @(posedge clk_main);
  check(seen_t_err[4], "INJ_RRESPCHK");

  if (errors == 0) $display("CHECK_PASS ACE5_CHECK");
  else $display("CHECK_FAIL ACE5_CHECK errors=%0d", errors);
  $finish;
end
initial begin #1000000; $display("CHECK_FAIL TIMEOUT_CHECK"); $finish; end
endmodule
'''
    return run_sim(work, cache, tb, "CHECK_PASS ACE5_CHECK")


# ---------------------------------------------------------------------------
# Mode shareable_cache: ReadShared/ReadClean/WriteBackFull/WriteEvictFull/OKAYDIRTY
# ---------------------------------------------------------------------------


def run_shareable_cache(cli, work, cache):
    sc_axi5 = dict(shareable=True, read_snoop_width=4, write_snoop_width=4, shareable_cache=True)
    cfg = dict(
        schema_version=10,
        name="ace5_sc_bench",
        address_width=32,
        clock_gating=False,
        reset_ports=[dict(name="reset_n")],
        clock_domains=[dict(name="main", clock_port="clk_main", reset_port="reset_n")],
        initiators=[
            dict(
                name="cpu128",
                clock_domain="main",
                protocol="ace5_lite",
                data_width=128,
                id_width=2,
                len_width=8,
                axi5=sc_axi5,
            ),
            dict(
                name="cpu_plain",
                clock_domain="main",
                protocol="ace5_lite",
                data_width=64,
                id_width=2,
                len_width=8,
            ),
        ],
        targets=[
            dict(
                name="l3_128",
                clock_domain="main",
                protocol="ace5_lite",
                data_width=128,
                id_width=5,
                len_width=8,
                attributes="amba",
                axi5=sc_axi5,
                mappings=[dict(base="0x00010000", size="0x10000", local_address="0x0")],
            ),
            dict(
                name="l3_32",
                clock_domain="main",
                protocol="ace5_lite",
                data_width=32,
                id_width=5,
                len_width=8,
                attributes="amba",
                axi5=sc_axi5,
                mappings=[dict(base="0x00020000", size="0x10000", local_address="0x0")],
            ),
            dict(
                name="plain_ace",
                clock_domain="main",
                protocol="ace5_lite",
                data_width=64,
                id_width=5,
                len_width=8,
                attributes="amba",
                mappings=[dict(base="0x00030000", size="0x10000", local_address="0x0")],
            ),
            dict(
                name="cut_l3",
                clock_domain="main",
                protocol="ace5_lite",
                data_width=64,
                id_width=5,
                len_width=8,
                attributes="amba",
                axi5=sc_axi5,
                mappings=[dict(base="0x00040000", size="0x10000", local_address="0x0")],
            ),
        ],
        transport=dict(
            data_width=64,
            packet_limits=[dict(source="cpu128", target="cut_l3", max_bytes=32)],
        ),
        connectivity="all",
        output=dict(backend="verilog", language="verilog_2001"),
    )
    ports = generate_network(cli, work, "ace5_sc_bench", cfg)
    decls, inits, conn = sv_decls(ports)
    tb = f'''`timescale 1ns/1ps
module tb;
reg clk_main = 0;
always #5 clk_main = ~clk_main;
{decls}
nocloom_ace5_sc_bench dut({conn});

integer errors = 0;
task automatic check(input ok, input string msg);
  if (!ok) begin
    errors = errors + 1;
    $display("CHECK_FAIL: %0s at %0t", msg, $time);
  end
endtask

integer l3_128_aw = 0, l3_128_ar = 0, l3_32_ar = 0, pace_aw = 0, pace_ar = 0, cut_aw = 0, cut_ar = 0;
reg [3:0] l3_128_wsnp, l3_128_rsnp, l3_32_rsnp, pace_wsnp;
reg [3:0] cut_wsnp [0:3];

// Target l3_128
initial begin : t_l3_128_w
  reg [4:0] id; integer rem, i;
  nl_t_l3_128_awready = 0; nl_t_l3_128_wready = 0; nl_t_l3_128_bvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_l3_128_awready = 1;
    @(posedge clk_main); while (!nl_t_l3_128_awvalid) @(posedge clk_main);
    id = nl_t_l3_128_awid; l3_128_wsnp = nl_t_l3_128_awsnoop; rem = nl_t_l3_128_awlen + 1;
    l3_128_aw = l3_128_aw + 1;
    @(negedge clk_main); nl_t_l3_128_awready = 0; nl_t_l3_128_wready = 1;
    for (i = 0; i < rem; i = i + 1) begin
      @(posedge clk_main); while (!nl_t_l3_128_wvalid) @(posedge clk_main);
    end
    @(negedge clk_main); nl_t_l3_128_wready = 0;
    nl_t_l3_128_bid = id; nl_t_l3_128_bresp = 2'd0; nl_t_l3_128_bvalid = 1;
    @(posedge clk_main); while (!nl_t_l3_128_bready) @(posedge clk_main);
    @(negedge clk_main); nl_t_l3_128_bvalid = 0;
  end
end

initial begin : t_l3_128_r
  reg [4:0] id; integer rem, i;
  nl_t_l3_128_arready = 0; nl_t_l3_128_rvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_l3_128_arready = 1;
    @(posedge clk_main); while (!nl_t_l3_128_arvalid) @(posedge clk_main);
    id = nl_t_l3_128_arid; l3_128_rsnp = nl_t_l3_128_arsnoop; rem = nl_t_l3_128_arlen + 1;
    l3_128_ar = l3_128_ar + 1;
    @(negedge clk_main); nl_t_l3_128_arready = 0;
    for (i = 0; i < rem; i = i + 1) begin
      @(negedge clk_main);
      nl_t_l3_128_rid = id; nl_t_l3_128_rdata = 128'hdeadbeef_cafebabe_11223344_55660000 | i;
      nl_t_l3_128_rresp = (l3_128_rsnp == 4'd1) ? 3'd6 : 3'd0;
      nl_t_l3_128_rlast = (i == rem - 1); nl_t_l3_128_rvalid = 1;
      @(posedge clk_main); while (!nl_t_l3_128_rready) @(posedge clk_main);
      @(negedge clk_main); nl_t_l3_128_rvalid = 0;
    end
  end
end

// Target l3_32 (32-bit, returns OKAYDIRTY on every beat!)
initial begin : t_l3_32_r
  reg [4:0] id; integer rem, i;
  nl_t_l3_32_arready = 0; nl_t_l3_32_rvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_l3_32_arready = 1;
    @(posedge clk_main); while (!nl_t_l3_32_arvalid) @(posedge clk_main);
    id = nl_t_l3_32_arid; l3_32_rsnp = nl_t_l3_32_arsnoop; rem = nl_t_l3_32_arlen + 1;
    l3_32_ar = l3_32_ar + 1;
    @(negedge clk_main); nl_t_l3_32_arready = 0;
    for (i = 0; i < rem; i = i + 1) begin
      @(negedge clk_main);
      nl_t_l3_32_rid = id; nl_t_l3_32_rdata = 32'hcafe_0000 | i;
      nl_t_l3_32_rresp = 3'd6; nl_t_l3_32_rlast = (i == rem - 1); nl_t_l3_32_rvalid = 1;
      @(posedge clk_main); while (!nl_t_l3_32_rready) @(posedge clk_main);
      @(negedge clk_main); nl_t_l3_32_rvalid = 0;
    end
  end
end

// Target plain_ace (no shareable_cache)
initial begin : t_pace_w
  reg [4:0] id; integer rem, i;
  nl_t_plain_ace_awready = 0; nl_t_plain_ace_wready = 0; nl_t_plain_ace_bvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_plain_ace_awready = 1;
    @(posedge clk_main); while (!nl_t_plain_ace_awvalid) @(posedge clk_main);
    id = nl_t_plain_ace_awid; pace_wsnp = nl_t_plain_ace_awsnoop; rem = nl_t_plain_ace_awlen + 1;
    pace_aw = pace_aw + 1;
    @(negedge clk_main); nl_t_plain_ace_awready = 0; nl_t_plain_ace_wready = 1;
    for (i = 0; i < rem; i = i + 1) begin
      @(posedge clk_main); while (!nl_t_plain_ace_wvalid) @(posedge clk_main);
    end
    @(negedge clk_main); nl_t_plain_ace_wready = 0;
    nl_t_plain_ace_bid = id; nl_t_plain_ace_bresp = 2'd0; nl_t_plain_ace_bvalid = 1;
    @(posedge clk_main); while (!nl_t_plain_ace_bready) @(posedge clk_main);
    @(negedge clk_main); nl_t_plain_ace_bvalid = 0;
  end
end
always @(posedge clk_main) if (reset_n && nl_t_plain_ace_arvalid) pace_ar <= pace_ar + 1;

// Target cut_l3 (pair max_bytes=32)
initial begin : t_cut_w
  reg [4:0] id; integer rem, i;
  nl_t_cut_l3_awready = 0; nl_t_cut_l3_wready = 0; nl_t_cut_l3_bvalid = 0;
  wait (reset_n);
  forever begin
    @(negedge clk_main); nl_t_cut_l3_awready = 1;
    @(posedge clk_main); while (!nl_t_cut_l3_awvalid) @(posedge clk_main);
    id = nl_t_cut_l3_awid; rem = nl_t_cut_l3_awlen + 1;
    if (cut_aw < 4) cut_wsnp[cut_aw] = nl_t_cut_l3_awsnoop;
    cut_aw = cut_aw + 1;
    @(negedge clk_main); nl_t_cut_l3_awready = 0; nl_t_cut_l3_wready = 1;
    for (i = 0; i < rem; i = i + 1) begin
      @(posedge clk_main); while (!nl_t_cut_l3_wvalid) @(posedge clk_main);
    end
    @(negedge clk_main); nl_t_cut_l3_wready = 0;
    nl_t_cut_l3_bid = id; nl_t_cut_l3_bresp = 2'd0; nl_t_cut_l3_bvalid = 1;
    @(posedge clk_main); while (!nl_t_cut_l3_bready) @(posedge clk_main);
    @(negedge clk_main); nl_t_cut_l3_bvalid = 0;
  end
end
always @(posedge clk_main) if (reset_n && nl_t_cut_l3_arvalid) cut_ar <= cut_ar + 1;

task automatic sc_read(input [31:0] addr, input [7:0] len, input [3:0] cache, input lock,
                       input [1:0] dom, input [3:0] snoop, input [2:0] exp_resp,
                       input [1:0] data_mode, input string tag);
  integer i;
  reg [127:0] exp_data;
  reg [31:0] w0, w1, w2, w3;
  @(negedge clk_main);
  nl_i_cpu128_arid = 2'd0; nl_i_cpu128_araddr = addr; nl_i_cpu128_arlen = len;
  nl_i_cpu128_arsize = 3'd4; nl_i_cpu128_arburst = 2'd1; nl_i_cpu128_arcache = cache;
  nl_i_cpu128_arlock = lock; nl_i_cpu128_arprot = 3'b010; nl_i_cpu128_ardomain = dom;
  nl_i_cpu128_arsnoop = snoop; nl_i_cpu128_arvalid = 1;
  @(posedge clk_main); while (!nl_i_cpu128_arready) @(posedge clk_main);
  @(negedge clk_main); nl_i_cpu128_arvalid = 0;
  for (i = 0; i <= len; i = i + 1) begin
    nl_i_cpu128_rready = 1;
    @(posedge clk_main); while (!nl_i_cpu128_rvalid) @(posedge clk_main);
    check(nl_i_cpu128_rresp === exp_resp, $sformatf("%0s rresp[%0d] got=%0d exp=%0d", tag, i, nl_i_cpu128_rresp, exp_resp));
    if (data_mode == 2'd1) begin
      exp_data = 128'hdeadbeef_cafebabe_11223344_55660000 | i;
      check(nl_i_cpu128_rdata === exp_data, $sformatf("%0s rdata[%0d] got=%0h", tag, i, nl_i_cpu128_rdata));
    end else if (data_mode == 2'd2) begin
      w0 = 32'hcafe_0000 | (i * 4 + 0);
      w1 = 32'hcafe_0000 | (i * 4 + 1);
      w2 = 32'hcafe_0000 | (i * 4 + 2);
      w3 = 32'hcafe_0000 | (i * 4 + 3);
      exp_data = {{w3, w2, w1, w0}};
      check(nl_i_cpu128_rdata === exp_data, $sformatf("%0s rdata32[%0d] got=%0h", tag, i, nl_i_cpu128_rdata));
    end
    check(nl_i_cpu128_rlast === (i == len), $sformatf("%0s rlast", tag));
    @(negedge clk_main); nl_i_cpu128_rready = 0;
  end
endtask

task automatic sc_write(input [31:0] addr, input [7:0] len, input [3:0] cache, input lock,
                        input [1:0] dom, input [3:0] snoop, input [1:0] exp_resp, input string tag);
  integer i;
  @(negedge clk_main);
  nl_i_cpu128_awid = 2'd1; nl_i_cpu128_awaddr = addr; nl_i_cpu128_awlen = len;
  nl_i_cpu128_awsize = 3'd4; nl_i_cpu128_awburst = 2'd1; nl_i_cpu128_awcache = cache;
  nl_i_cpu128_awlock = lock; nl_i_cpu128_awprot = 3'b010; nl_i_cpu128_awdomain = dom;
  nl_i_cpu128_awsnoop = snoop; nl_i_cpu128_awvalid = 1;
  @(posedge clk_main); while (!nl_i_cpu128_awready) @(posedge clk_main);
  @(negedge clk_main); nl_i_cpu128_awvalid = 0;
  for (i = 0; i <= len; i = i + 1) begin
    nl_i_cpu128_wdata = 128'ha5a5a5a5_5a5a5a5a_01234567_89abcdef;
    nl_i_cpu128_wstrb = 16'hffff; nl_i_cpu128_wlast = (i == len); nl_i_cpu128_wvalid = 1;
    @(posedge clk_main); while (!nl_i_cpu128_wready) @(posedge clk_main);
    @(negedge clk_main); nl_i_cpu128_wvalid = 0;
  end
  nl_i_cpu128_bready = 1;
  @(posedge clk_main); while (!nl_i_cpu128_bvalid) @(posedge clk_main);
  check(nl_i_cpu128_bresp === exp_resp, $sformatf("%0s bresp got=%0d exp=%0d", tag, nl_i_cpu128_bresp, exp_resp));
  @(negedge clk_main); nl_i_cpu128_bready = 0;
endtask

integer pre_aw, pre_ar;
initial begin
  {inits}
  reset_n = 0;
  repeat (8) @(negedge clk_main);
  reset_n = 1;
  repeat (2) @(posedge clk_main);

  // 1) Supporting target l3_128: ReadShared (OKAYDIRTY=6 + RDATA), ReadClean (OKAY=0 + RDATA), WBF (3), WEF (5), WNSF (1)
  sc_read(32'h00010000, 8'd3, 4'b1111, 0, 2'd1, 4'd1, 3'd6, 2'd1, "L3_READSHARED_DIRTY");
  check(l3_128_rsnp == 4'd1, "L3_RS_SNP");
  sc_read(32'h00010040, 8'd3, 4'b1111, 0, 2'd2, 4'd2, 3'd0, 2'd1, "L3_READCLEAN");
  check(l3_128_rsnp == 4'd2, "L3_RC_SNP");
  sc_write(32'h00010080, 8'd3, 4'b1111, 0, 2'd1, 4'd3, 2'd0, "L3_WBF");
  check(l3_128_wsnp == 4'd3, "L3_WBF_SNP");
  sc_write(32'h000100c0, 8'd3, 4'b1111, 0, 2'd2, 4'd5, 2'd0, "L3_WEF");
  check(l3_128_wsnp == 4'd5, "L3_WEF_SNP");
  // shareable_cache alone enables WriteNoSnoopFull (AWSNOOP=1 in NSH) and passes it to l3_128:
  sc_write(32'h00010140, 8'd3, 4'b0010, 0, 2'd0, 4'd1, 2'd0, "L3_WNSF_VIA_SC");
  check(l3_128_wsnp == 4'd1, "L3_WNSF_VIA_SC_SNP");

  // 2) 128->32 downsize to l3_32 preserves OKAYDIRTY (6) and RDATA; cpu_plain clamps to 2-bit OKAY with RDATA!
  sc_read(32'h00020000, 8'd3, 4'b1111, 0, 2'd1, 4'd1, 3'd6, 2'd2, "L3_32_READSHARED_DIRTY");
  check(l3_32_rsnp == 4'd1, "L3_32_RS_SNP");
  @(negedge clk_main);
  nl_i_cpu_plain_arid = 2'd0; nl_i_cpu_plain_araddr = 32'h00020040; nl_i_cpu_plain_arlen = 8'd0;
  nl_i_cpu_plain_arsize = 3'd3; nl_i_cpu_plain_arburst = 2'd1; nl_i_cpu_plain_arcache = 4'b1111;
  nl_i_cpu_plain_ardomain = 2'd1; nl_i_cpu_plain_arsnoop = 4'd0; nl_i_cpu_plain_arvalid = 1;
  @(posedge clk_main); while (!nl_i_cpu_plain_arready) @(posedge clk_main);
  @(negedge clk_main); nl_i_cpu_plain_arvalid = 0; nl_i_cpu_plain_rready = 1;
  @(posedge clk_main); while (!nl_i_cpu_plain_rvalid) @(posedge clk_main);
  check(nl_i_cpu_plain_rresp === 2'd0, "PLAIN_OKAYDIRTY_CLAMP");
  check(nl_i_cpu_plain_rdata === 64'hcafe0001_cafe0000, "PLAIN_OKAYDIRTY_DATA");
  @(negedge clk_main); nl_i_cpu_plain_rready = 0;

  // 3) Non-supporting target plain_ace: RS/RC -> SLVERR (0 AR), WBF -> WUF (1), WEF -> OKAY (0 AW), WNSF -> WNS (0)!
  sc_read(32'h00030000, 8'd3, 4'b1111, 0, 2'd1, 4'd1, 3'd2, 2'd0, "PACE_RS_SLVERR");
  sc_read(32'h00030040, 8'd3, 4'b1111, 0, 2'd1, 4'd2, 3'd2, 2'd0, "PACE_RC_SLVERR");
  check(pace_ar == 0, "PACE_NO_AR");
  sc_write(32'h00030080, 8'd3, 4'b1111, 0, 2'd1, 4'd3, 2'd0, "PACE_WBF_TO_WUF");
  check(pace_aw == 1 && pace_wsnp == 4'd1, "PACE_WBF_SNP");
  sc_write(32'h000300c0, 8'd3, 4'b1111, 0, 2'd1, 4'd5, 2'd0, "PACE_WEF_LOCAL_OKAY");
  check(pace_aw == 1, "PACE_WEF_NO_AW");
  sc_write(32'h00030140, 8'd3, 4'b0010, 0, 2'd0, 4'd1, 2'd0, "PACE_WNSF_VIA_SC");
  check(pace_aw == 2 && pace_wsnp == 4'd0, "PACE_WNSF_TO_WNS");

  // 4) Cutting pair cut_l3 (max_bytes=32): RS/RC -> SLVERR (0 AR), WEF -> OKAY (0 AW), WBF -> 2x WUPtl (0)!
  sc_read(32'h00040000, 8'd3, 4'b1111, 0, 2'd1, 4'd1, 3'd2, 2'd0, "CUT_RS_SLVERR");
  sc_read(32'h00040040, 8'd3, 4'b1111, 0, 2'd1, 4'd2, 3'd2, 2'd0, "CUT_RC_SLVERR");
  check(cut_ar == 0, "CUT_NO_AR");
  sc_write(32'h00040080, 8'd3, 4'b1111, 0, 2'd1, 4'd5, 2'd0, "CUT_WEF_LOCAL_OKAY");
  check(cut_aw == 0, "CUT_WEF_NO_AW");
  sc_write(32'h000400c0, 8'd3, 4'b1111, 0, 2'd1, 4'd3, 2'd0, "CUT_WBF_TO_WUPTL");
  check(cut_aw == 2 && cut_wsnp[0] == 4'd0 && cut_wsnp[1] == 4'd0, "CUT_WBF_SNP");

  // 5) Malformed requests (NSH, Device, lock=1, wrong len) -> local SLVERR, 0 leak to l3_128!
  pre_aw = l3_128_aw; pre_ar = l3_128_ar;
  sc_read(32'h00010100, 8'd3, 4'b1111, 0, 2'd0, 4'd1, 3'd2, 2'd0, "ERR_RS_NSH");
  sc_read(32'h00010100, 8'd3, 4'b0000, 0, 2'd1, 4'd2, 3'd2, 2'd0, "ERR_RC_DEV");
  sc_read(32'h00010100, 8'd1, 4'b1111, 0, 2'd1, 4'd1, 3'd2, 2'd0, "ERR_RS_LEN");
  sc_write(32'h00010100, 8'd3, 4'b1111, 0, 2'd0, 4'd3, 2'd2, "ERR_WBF_NSH");
  sc_write(32'h00010100, 8'd3, 4'b1111, 1, 2'd1, 4'd5, 2'd2, "ERR_WEF_LOCK");
  sc_write(32'h00010100, 8'd1, 4'b1111, 0, 2'd1, 4'd5, 2'd2, "ERR_WEF_LEN");
  check(l3_128_aw == pre_aw && l3_128_ar == pre_ar, "SC_MALFORMED_NO_LEAK");

  if (errors == 0) $display("CHECK_PASS ACE5_SHAREABLE_CACHE");
  else $display("CHECK_FAIL ACE5_SHAREABLE_CACHE errors=%0d", errors);
  $finish;
end
initial begin #1000000; $display("CHECK_FAIL TIMEOUT_SC"); $finish; end
endmodule
'''
    return run_sim(work, cache, tb, "CHECK_PASS ACE5_SHAREABLE_CACHE")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--cli", type=Path, required=True)
    p.add_argument("--work", type=Path, required=True)
    p.add_argument("--mode", choices=MODES, required=True)
    args = p.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix=f"ace5-op-{args.mode}-", dir=args.work))
    cache = args.work / "cache"
    runners = {
        "opcodes": run_opcodes,
        "bits_cdc": run_bits_cdc,
        "persist": run_persist,
        "check": run_check,
        "shareable_cache": run_shareable_cache,
    }
    return runners[args.mode](args.cli.resolve(), work, cache)


if __name__ == "__main__":
    raise SystemExit(main())
