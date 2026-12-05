#!/usr/bin/env python3
"""SymbiYosys formal proofs for striped address region packet cutting, order and response merge.

Exercises the production planner (`build_network_plan` -> `packet_profile`) and lowered
`axi4_packetizer` RTL for a 4-member striped AXI4 region (G = 16 bytes, 32-bit data, single
outstanding context `max_outstanding = 1` with up to 4 cut packets in flight). Uses `sby` with
`abc pdr` for unbounded `prove` tasks and `smtbmc z3` for `cover` tasks on both write and read
channels:

  - Every emitted cut packet stays strictly inside one 16-byte stripe.
  - Cut packets cover every beat of the burst in exact AXI4 INCR/WRAP address order without gaps
    or duplicates.
  - A cut packet whose stripe member differs from the previous cut packet of the burst only leaves
    after all earlier packets of the burst have answered (`serialize` / `hold_packets`).
  - Write response merge emits exactly one B per burst with merged error code after all packets
    answer; read response merge delivers exact beat count, original RLAST, ID and beat data order.
  - Cover tasks witness multi-stripe bursts crossing >= 3 stripes with errors completing end-to-end.
"""
import argparse
import shutil
import subprocess
import tempfile
import time
from pathlib import Path


def load_ports(ports_tsv: Path):
    ports = []
    for raw in ports_tsv.read_text(encoding="utf-8").splitlines():
        name, width, is_in = raw.split()
        ports.append((name, int(width), int(is_in) == 1))
    return ports


def instantiate_dut(ports, driven: dict[str, str]) -> str:
    decls, conns = [], []
    for name, width, is_in in ports:
        vec = f"[{width - 1}:0] " if width > 1 else ""
        if is_in:
            expr = driven.get(name, f"{width}'d0")
            decls.append(f"wire {vec}{name} = {expr};")
        else:
            decls.append(f"wire {vec}{name};")
        conns.append(f".{name}({name})")
    return "\n".join(decls) + "\n\nnocloom_axi4_packetizer_probe dut (\n  " + ",\n  ".join(conns) + "\n);\n"


def write_harness(ports) -> str:
    driven = {
        "nl_clk": "clk",
        "nl_reset_n": "rst_n",
        "nl_up_wreq_valid": "up_w_valid",
        "nl_up_wreq_write": "1'b1",
        "nl_up_wreq_protection": "3'b000",
        "nl_up_wreq_length": "{1'b0, cfg_len}",
        "nl_up_wreq_size": "3'd2",
        "nl_up_wreq_burst": "cfg_wrap ? 2'd2 : 2'd1",
        "nl_up_wreq_cache": "4'b0011",
        "nl_up_wreq_address": "up_w_addr",
        "nl_up_wreq_start_address": "cfg_base",
        "nl_up_wreq_tag": "cfg_tag",
        "nl_up_wreq_id": "cfg_id",
        "nl_up_wreq_source": "1'b0",
        "nl_up_wreq_count": "6'd4",
        "nl_up_wreq_ends": "up_w_last",
        "nl_up_wreq_wrap_end": "1'b0",
        "nl_up_wreq_error": "1'b0",
        "nl_up_wreq_first": "up_w_first",
        "nl_up_wreq_last": "up_w_last",
        "nl_up_wreq_data": "32'h0",
        "nl_up_wreq_be": "4'hf",
        "nl_hint_write_start": "cfg_base",
        "nl_hint_write_address": "up_w_addr",
        "nl_hint_write_length": "{1'b0, cfg_len}",
        "nl_hint_write_dropping": "1'b0",
        "nl_down_wreq_ready": "down_wreq_ready_any",
        "nl_down_wrsp_valid": "down_wrsp_valid",
        "nl_down_wrsp_address": "32'd0",
        "nl_down_wrsp_result": "down_wrsp_err ? 2'b10 : 2'b00",
        "nl_down_wrsp_tag": "cfg_tag",
        "nl_down_wrsp_id": "cfg_id",
        "nl_down_wrsp_source": "1'b0",
        "nl_down_wrsp_count": "6'd4",
        "nl_down_wrsp_error": "1'b0",
        "nl_down_wrsp_first": "1'b1",
        "nl_down_wrsp_last": "1'b1",
        "nl_down_wrsp_data": "32'd0",
        "nl_up_wrsp_ready": "up_wrsp_ready_any",
    }
    b_tag_chk = " && nl_up_wrsp_tag == cfg_tag" if any(n == "nl_up_wrsp_tag" for n, _, _ in ports) else ""
    dut = instantiate_dut(ports, driven)
    return f"""module formal_w;
(* gclk *) reg clk;
reg init = 1'b1;
wire rst_n = !init;

(* anyconst *) reg [9:0] cfg_word;
(* anyconst *) reg [2:0] cfg_len;
(* anyconst *) reg cfg_wrap;
(* anyconst *) reg [1:0] cfg_id;
wire [1:0] cfg_tag = cfg_id;

// Legal burst configuration inside [0x1000, 0x1fc0), 4-byte aligned.
// WRAP bursts in AXI4 have length 2, 4, 8 or 16; test 4-beat (16B, inside stripe)
// and 8-beat (32B, crossing two stripes).
wire cfg_legal = (cfg_word <= 10'd1000) && (!cfg_wrap || cfg_len == 3'd3 || cfg_len == 3'd7);
wire [31:0] cfg_base = 32'h00001000 + {{20'd0, cfg_word, 2'b00}};

function [31:0] beat_addr;
  input [31:0] start_a;
  input [2:0] beat;
  input [2:0] len;
  input is_wrap;
  reg [31:0] wrap_sz, wrap_base, off;
  begin
    if (!is_wrap) begin
      beat_addr = start_a + {{27'd0, beat, 2'b00}};
    end else if (len == 3'd3) begin
      wrap_base = start_a & 32'hfffffff0;
      off = ((start_a & 32'h0000000f) + {{27'd0, beat, 2'b00}}) & 32'h0000000f;
      beat_addr = wrap_base + off;
    end else begin
      wrap_base = start_a & 32'hffffffe0;
      off = ((start_a & 32'h0000001f) + {{27'd0, beat, 2'b00}}) & 32'h0000001f;
      beat_addr = wrap_base + off;
    end
  end
endfunction

(* anyseq *) reg up_w_offer_any;
(* anyseq *) reg down_wreq_ready_any;
(* anyseq *) reg down_wrsp_want_any;
(* anyseq *) reg down_wrsp_err_any;
(* anyseq *) reg up_wrsp_ready_any;

reg [3:0] up_beat = 4'd0;
reg up_holding = 1'b0;
wire up_more = (up_beat <= {{1'b0, cfg_len}});
wire up_w_valid = rst_n && up_more && (up_holding || up_w_offer_any);
wire up_w_first = (up_beat == 4'd0);
wire up_w_last = (up_beat == {{1'b0, cfg_len}});
wire [31:0] up_w_addr = beat_addr(cfg_base, up_beat[2:0], cfg_len, cfg_wrap);

reg [3:0] down_beat = 4'd0;
reg [3:0] pkts_sent = 4'd0;
reg [3:0] in_flight = 4'd0;
reg [1:0] prev_member = 2'd0;
reg [27:0] cur_pkt_stripe = 28'd0;
reg in_pkt = 1'b0;
reg saw_err = 1'b0;
reg b_seen = 1'b0;

// Hold valid/err stable on down_wrsp until accepted by DUT
reg b_hold_valid = 1'b0;
reg b_hold_err = 1'b0;
wire down_wrsp_valid = rst_n && (b_hold_valid || (in_flight != 4'd0 && down_wrsp_want_any));
wire down_wrsp_err = b_hold_valid ? b_hold_err : down_wrsp_err_any;

{dut}

wire up_w_fire = nl_up_wreq_valid && nl_up_wreq_ready;
wire down_w_fire = nl_down_wreq_valid && nl_down_wreq_ready;
wire down_b_fire = nl_down_wrsp_valid && nl_down_wrsp_ready;
wire up_b_fire = nl_up_wrsp_valid && nl_up_wrsp_ready;

wire [31:0] exp_down_addr = beat_addr(cfg_base, down_beat[2:0], cfg_len, cfg_wrap);
wire [31:0] pkt_end_addr = nl_down_wreq_address + {{26'd0, nl_down_wreq_length, 2'b00}};

always @(posedge clk) begin
  assume(cfg_legal);
  if (init) begin
    init <= 1'b0;
  end else begin
    // Up-face request stability
    if (up_w_valid && !nl_up_wreq_ready) up_holding <= 1'b1;
    else if (up_w_fire) begin
      up_holding <= 1'b0;
      up_beat <= up_beat + 4'd1;
    end

    // Down-face B stability
    if (down_wrsp_valid && !nl_down_wrsp_ready) begin
      b_hold_valid <= 1'b1;
      b_hold_err <= down_wrsp_err;
    end else if (down_b_fire) begin
      b_hold_valid <= 1'b0;
    end

    // --- Core formal assertions on cut write packets ---
    if (down_w_fire) begin
      STRIPE_W_NO_EXTRA_BEAT: assert(down_beat <= {{1'b0, cfg_len}});
      STRIPE_W_ORDER_ADDR: assert(nl_down_wreq_address == exp_down_addr);
      if (nl_down_wreq_first) begin
        STRIPE_W_PKT_LEN_BOUND: assert(nl_down_wreq_length <= 4'd3);
        STRIPE_W_NO_CROSS_HEAD: assert(
          (nl_down_wreq_burst == 2'd2) ? (nl_down_wreq_length <= 4'd3)
                                       : (pkt_end_addr[31:4] == nl_down_wreq_address[31:4])
        );
        if (pkts_sent != 4'd0 && nl_down_wreq_address[5:4] != prev_member) begin
          // A packet to a new member MUST wait until all earlier packets of the burst answered.
          STRIPE_W_SERIALIZE_MEMBER: assert(in_flight == 4'd0);
        end
        cur_pkt_stripe <= nl_down_wreq_address[31:4];
        prev_member <= nl_down_wreq_address[5:4];
        in_pkt <= !nl_down_wreq_last;
      end else begin
        STRIPE_W_NO_CROSS_BEAT: assert(in_pkt && nl_down_wreq_address[31:4] == cur_pkt_stripe);
        if (nl_down_wreq_last) in_pkt <= 1'b0;
      end
      down_beat <= down_beat + 4'd1;
      if (nl_down_wreq_last) pkts_sent <= pkts_sent + 4'd1;
    end

    // Track in-flight cut packets and merged error flag
    case ({{down_w_fire && nl_down_wreq_last, down_b_fire}})
      2'b10: in_flight <= in_flight + 4'd1;
      2'b01: in_flight <= in_flight - 4'd1;
      default: ;
    endcase
    if (down_b_fire) begin
      if (down_wrsp_err) saw_err <= 1'b1;
    end

    // Up-face merged B assertions
    if (up_b_fire) begin
      STRIPE_W_ONE_B: assert(!b_seen);
      STRIPE_W_ALL_SENT: assert(down_beat == {{1'b0, cfg_len}} + 4'd1);
      STRIPE_W_ALL_ANSWERED: assert(in_flight == (down_b_fire ? 4'd1 : 4'd0));
      STRIPE_W_B_MERGED_CODE: assert(
        nl_up_wrsp_result == ((saw_err || (down_b_fire && down_wrsp_err)) ? 2'b10 : 2'b00)
      );
      STRIPE_W_B_ID: assert(nl_up_wrsp_id == cfg_id{b_tag_chk});
      b_seen <= 1'b1;
    end

    // Reachability cover: multi-stripe burst crossing >= 3 stripes with error completes cleanly
    STRIPE_W_COVER_MULTI: cover(b_seen && pkts_sent >= 4'd3 && saw_err);
    STRIPE_W_COVER_WRAP_CROSS: cover(b_seen && cfg_wrap && cfg_len == 3'd7 && pkts_sent >= 4'd2);
  end
end
endmodule
"""


def read_harness(ports) -> str:
    driven = {
        "nl_clk": "clk",
        "nl_reset_n": "rst_n",
        "nl_up_rreq_valid": "up_r_valid",
        "nl_up_rreq_write": "1'b0",
        "nl_up_rreq_protection": "3'b000",
        "nl_up_rreq_length": "{1'b0, cfg_len}",
        "nl_up_rreq_size": "3'd2",
        "nl_up_rreq_burst": "cfg_wrap ? 2'd2 : 2'd1",
        "nl_up_rreq_cache": "4'b0011",
        "nl_up_rreq_address": "cfg_base",
        "nl_up_rreq_start_address": "cfg_base",
        "nl_up_rreq_tag": "cfg_tag",
        "nl_up_rreq_id": "cfg_id",
        "nl_up_rreq_source": "1'b0",
        "nl_up_rreq_count": "6'd4",
        "nl_up_rreq_ends": "1'b1",
        "nl_up_rreq_wrap_end": "1'b0",
        "nl_up_rreq_error": "1'b0",
        "nl_up_rreq_first": "1'b1",
        "nl_up_rreq_last": "1'b1",
        "nl_up_rreq_data": "32'd0",
        "nl_up_rreq_be": "4'd0",
        "nl_hint_read_start": "cfg_base",
        "nl_down_rreq_ready": "down_rreq_ready_any",
        "nl_down_rrsp_valid": "down_rrsp_valid",
        "nl_down_rrsp_address": "32'd0",
        "nl_down_rrsp_result": "down_rrsp_err ? 2'b10 : 2'b00",
        "nl_down_rrsp_tag": "cfg_tag",
        "nl_down_rrsp_id": "cfg_id",
        "nl_down_rrsp_source": "1'b0",
        "nl_down_rrsp_count": "6'd4",
        "nl_down_rrsp_error": "1'b0",
        "nl_down_rrsp_first": "down_rrsp_first",
        "nl_down_rrsp_last": "down_rrsp_last",
        "nl_down_rrsp_data": "down_rrsp_data",
        "nl_up_rrsp_ready": "up_rrsp_ready_any",
    }
    r_tag_chk = " && nl_up_rrsp_tag == cfg_tag" if any(n == "nl_up_rrsp_tag" for n, _, _ in ports) else ""
    dut = instantiate_dut(ports, driven)
    return f"""module formal_r;
(* gclk *) reg clk;
reg init = 1'b1;
wire rst_n = !init;

(* anyconst *) reg [9:0] cfg_word;
(* anyconst *) reg [2:0] cfg_len;
(* anyconst *) reg cfg_wrap;
(* anyconst *) reg [1:0] cfg_id;
wire [1:0] cfg_tag = cfg_id;

wire cfg_legal = (cfg_word <= 10'd1000) && (!cfg_wrap || cfg_len == 3'd3 || cfg_len == 3'd7);
wire [31:0] cfg_base = 32'h00001000 + {{20'd0, cfg_word, 2'b00}};

function [31:0] beat_addr;
  input [31:0] start_a;
  input [2:0] beat;
  input [2:0] len;
  input is_wrap;
  reg [31:0] wrap_base, off;
  begin
    if (!is_wrap) begin
      beat_addr = start_a + {{27'd0, beat, 2'b00}};
    end else if (len == 3'd3) begin
      wrap_base = start_a & 32'hfffffff0;
      off = ((start_a & 32'h0000000f) + {{27'd0, beat, 2'b00}}) & 32'h0000000f;
      beat_addr = wrap_base + off;
    end else begin
      wrap_base = start_a & 32'hffffffe0;
      off = ((start_a & 32'h0000001f) + {{27'd0, beat, 2'b00}}) & 32'h0000001f;
      beat_addr = wrap_base + off;
    end
  end
endfunction

(* anyseq *) reg up_r_offer_any;
(* anyseq *) reg down_rreq_ready_any;
(* anyseq *) reg down_rrsp_want_any;
(* anyseq *) reg down_rrsp_err_any;
(* anyseq *) reg up_rrsp_ready_any;

reg up_r_sent = 1'b0;
reg up_r_holding = 1'b0;
wire up_r_valid = rst_n && !up_r_sent && (up_r_holding || up_r_offer_any);

reg [3:0] down_beat = 4'd0;
reg [3:0] pkts_sent = 4'd0;
reg [1:0] prev_member = 2'd0;

// 4-entry FIFO of in-flight cut read packet lengths (max 4 in flight)
reg [2:0] fifo_len0 = 3'd0, fifo_len1 = 3'd0, fifo_len2 = 3'd0, fifo_len3 = 3'd0;
reg [1:0] fifo_head = 2'd0;
reg [1:0] fifo_tail = 2'd0;
reg [2:0] in_flight = 3'd0;
reg [2:0] resp_beat_in_pkt = 3'd0;

wire [2:0] head_len =
  (fifo_head == 2'd0) ? fifo_len0 :
  (fifo_head == 2'd1) ? fifo_len1 :
  (fifo_head == 2'd2) ? fifo_len2 : fifo_len3;

reg r_hold_valid = 1'b0;
reg r_hold_err = 1'b0;
wire down_rrsp_valid = rst_n && (r_hold_valid || (in_flight != 3'd0 && down_rrsp_want_any));
wire down_rrsp_err = r_hold_valid ? r_hold_err : down_rrsp_err_any;
wire down_rrsp_first = (resp_beat_in_pkt == 3'd0);
wire down_rrsp_last = (resp_beat_in_pkt == head_len);
reg [3:0] down_r_total = 4'd0;
wire [31:0] down_rrsp_data = {{28'hA5A5000, down_r_total}};

// Track upstream read beat count, completion and cover error flag
reg [3:0] up_r_beats = 4'd0;
reg up_r_done = 1'b0;
reg saw_err = 1'b0;

{dut}

wire up_r_fire = nl_up_rreq_valid && nl_up_rreq_ready;
wire down_r_fire = nl_down_rreq_valid && nl_down_rreq_ready;
wire down_rrsp_fire = nl_down_rrsp_valid && nl_down_rrsp_ready;
wire up_rrsp_fire = nl_up_rrsp_valid && nl_up_rrsp_ready;

wire [31:0] exp_down_addr = beat_addr(cfg_base, down_beat[2:0], cfg_len, cfg_wrap);
wire [31:0] pkt_end_addr = nl_down_rreq_address + {{26'd0, nl_down_rreq_length, 2'b00}};

always @(posedge clk) begin
  assume(cfg_legal);
  if (init) begin
    init <= 1'b0;
  end else begin
    if (up_r_valid && !nl_up_rreq_ready) up_r_holding <= 1'b1;
    else if (up_r_fire) begin
      up_r_holding <= 1'b0;
      up_r_sent <= 1'b1;
    end

    if (down_rrsp_valid && !nl_down_rrsp_ready) begin
      r_hold_valid <= 1'b1;
      r_hold_err <= down_rrsp_err;
    end else if (down_rrsp_fire) begin
      r_hold_valid <= 1'b0;
    end

    // --- Core formal assertions on cut read packets ---
    if (down_r_fire) begin
      STRIPE_R_NO_EXTRA_BEAT: assert(down_beat <= {{1'b0, cfg_len}});
      STRIPE_R_ORDER_ADDR: assert(nl_down_rreq_address == exp_down_addr);
      STRIPE_R_PKT_LEN_BOUND: assert(nl_down_rreq_length <= 4'd3);
      STRIPE_R_NO_CROSS: assert(
        (nl_down_rreq_burst == 2'd2) ? (nl_down_rreq_length <= 4'd3)
                                     : (pkt_end_addr[31:4] == nl_down_rreq_address[31:4])
      );
      STRIPE_R_CONSERVE_END: assert(down_beat + {{1'b0, nl_down_rreq_length[2:0]}} <= {{1'b0, cfg_len}});
      if (pkts_sent != 4'd0 && nl_down_rreq_address[5:4] != prev_member) begin
        // A read packet to a new member MUST wait until all earlier packets answered.
        STRIPE_R_SERIALIZE_MEMBER: assert(in_flight == 3'd0);
      end
      prev_member <= nl_down_rreq_address[5:4];
      down_beat <= down_beat + {{1'b0, nl_down_rreq_length[2:0]}} + 4'd1;
      pkts_sent <= pkts_sent + 4'd1;
      case (fifo_tail)
        2'd0: fifo_len0 <= nl_down_rreq_length[2:0];
        2'd1: fifo_len1 <= nl_down_rreq_length[2:0];
        2'd2: fifo_len2 <= nl_down_rreq_length[2:0];
        default: fifo_len3 <= nl_down_rreq_length[2:0];
      endcase
      fifo_tail <= fifo_tail + 2'd1;
    end

    if (down_rrsp_fire) begin
      down_r_total <= down_r_total + 4'd1;
      if (down_rrsp_err) saw_err <= 1'b1;
      if (down_rrsp_last) begin
        resp_beat_in_pkt <= 3'd0;
        fifo_head <= fifo_head + 2'd1;
      end else begin
        resp_beat_in_pkt <= resp_beat_in_pkt + 3'd1;
      end
    end

    case ({{down_r_fire, down_rrsp_fire && down_rrsp_last}})
      2'b10: in_flight <= in_flight + 3'd1;
      2'b01: in_flight <= in_flight - 3'd1;
      default: ;
    endcase

    // Up-face R assertions: exact beat count, exact original RLAST, exact beat order & ID
    if (up_rrsp_fire) begin
      STRIPE_R_NO_EXTRA_RESP: assert(!up_r_done && up_r_beats <= {{1'b0, cfg_len}});
      STRIPE_R_RLAST: assert(nl_up_rrsp_last == (up_r_beats == {{1'b0, cfg_len}}));
      STRIPE_R_ID: assert(nl_up_rrsp_id == cfg_id{r_tag_chk});
      STRIPE_R_DATA_ORDER: assert(nl_up_rrsp_data == {{28'hA5A5000, up_r_beats}});
      if (up_r_beats == {{1'b0, cfg_len}}) up_r_done <= 1'b1;
      up_r_beats <= up_r_beats + 4'd1;
    end

    STRIPE_R_COVER_MULTI: cover(up_r_done && pkts_sent >= 4'd3 && saw_err);
    STRIPE_R_COVER_WRAP_CROSS: cover(up_r_done && cfg_wrap && cfg_len == 3'd7 && pkts_sent >= 4'd2);
  end
end
endmodule
"""


def run_sby_task(work: Path, name: str, top: str, harness: str, rtl_path: Path,
                 mode: str, depth: int, engine: str, timeout: int) -> None:
    task_dir = work / name
    task_dir.mkdir(parents=True, exist_ok=True)
    (task_dir / "network.v").write_bytes(rtl_path.read_bytes())
    (task_dir / "tb.sv").write_text(harness, encoding="utf-8")
    aigsmt = "aigsmt z3\n" if engine.startswith("abc") else ""
    sby_text = f"""[options]
mode {mode}
depth {depth}
timeout {timeout}
{aigsmt}
[engines]
{engine}

[script]
read -formal network.v tb.sv
prep -top {top} -flatten
async2sync
dffunmap

[files]
network.v
tb.sv
"""
    (task_dir / "task.sby").write_text(sby_text, encoding="utf-8")
    t0 = time.monotonic()
    res = subprocess.run(
        ["sby", "task.sby"],
        cwd=task_dir,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        timeout=timeout + 30,
        check=False,
    )
    dt = time.monotonic() - t0
    (task_dir / "sby.log").write_text(res.stdout, encoding="utf-8")
    if res.returncode != 0:
        raise AssertionError(f"sby {name} ({mode}/{engine}) FAILED ({dt:.1f}s):\n{res.stdout[-2500:]}")
    print(f"PASS sby {name} ({mode}, {engine}, depth={depth}, {dt:.1f}s)")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fixture", required=True)
    parser.add_argument("--work", required=True, type=Path)
    parser.add_argument("--timeout", type=int, default=240)
    args = parser.parse_args()

    args.work.mkdir(parents=True, exist_ok=True)
    run_dir = Path(tempfile.mkdtemp(prefix="stripe_sby_", dir=args.work.resolve()))
    gen_dir = run_dir / "dut"
    gen = subprocess.run(
        [args.fixture, str(gen_dir), "stripe"],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, check=False,
    )
    if gen.returncode != 0:
        raise AssertionError(f"fixture failed:\n{gen.stdout}")
    ports = load_ports(gen_dir / "ports.tsv")
    rtl_path = gen_dir / "network.v"

    # Unbounded proofs (abc pdr) and cover checks (smtbmc z3)
    w_sv = write_harness(ports)
    r_sv = read_harness(ports)
    run_sby_task(run_dir, "write_prove", "formal_w", w_sv, rtl_path,
                 "prove", 32, "abc pdr", args.timeout)
    run_sby_task(run_dir, "write_cover", "formal_w", w_sv, rtl_path,
                 "cover", 48, "smtbmc z3", args.timeout)
    run_sby_task(run_dir, "read_prove", "formal_r", r_sv, rtl_path,
                 "prove", 32, "abc pdr", args.timeout)
    run_sby_task(run_dir, "read_cover", "formal_r", r_sv, rtl_path,
                 "cover", 48, "smtbmc z3", args.timeout)
    print("STRIPE_FORMAL_SBY_PASS write_prove write_cover read_prove read_cover")
    work_root = args.work.resolve()
    assert not run_dir.is_symlink()
    assert run_dir.resolve() != work_root and run_dir.resolve().is_relative_to(work_root)
    shutil.rmtree(run_dir)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
