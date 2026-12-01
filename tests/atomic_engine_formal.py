"""SymbiYosys proof and phase cover for the atomic: network target adapter engine.

Proves on generated RTL:
  - Hold rule: no upstream write admitted from DRAIN through ANSWER.
  - Drain rule: engine never enters ISSUE_READ while earlier writes are in flight.
  - Atomicity: no write enters the target adapter between the engine's read and write,
    and no write occurs when Compare does not match or the read errors.
  - Joined response mutual exclusion: wrsp.valid and rrsp.valid never overlap in ANSWER.
  - Answer rule: every atomic yields exactly one B and the exact expected R beat count
    (0 for Store, op_len + 1 for Load/Swap/Compare) with proper first/last framing.
Covers every engine phase: CAPTURE, DRAIN (with in-flight writes), ISSUE_READ, WAIT_READ,
COMPUTE, WRITE, Compare-mismatch skip, ANSWER (Store and data-returning), and RELEASE.
"""

import argparse
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile


def make_formal_top(ports, module):
    """Build formal_top.sv around the generated atomic engine outlet."""
    inputs = [(n, w) for n, w, inp in ports if inp and n not in ("nl_clk", "nl_reset_n")]
    outputs = [(n, w) for n, w, inp in ports if not inp]
    port_decls = ["input wire nl_clk"] + [
        f"input wire [{w - 1}:0] {n}" if w > 1 else f"input wire {n}"
        for n, w in inputs
    ]
    wire_decls = [
        f"wire [{w - 1}:0] {n};" if w > 1 else f"wire {n};"
        for n, w in outputs
    ]
    conns = [".nl_clk(nl_clk)", ".nl_reset_n(nl_reset_n)"] + [
        f".{n}({n})" for n, _ in inputs + outputs
    ]
    # Collect upstream wreq/rreq payload signal names for stability assumptions.
    wreq_sigs = [n for n, _ in inputs if n.startswith("nl_wreq_") and n != "nl_wreq_valid"]
    rreq_sigs = [n for n, _ in inputs if n.startswith("nl_rreq_") and n != "nl_rreq_valid"]
    wreq_stable = "\n    ".join(f"assume($stable({s}));" for s in wreq_sigs)
    rreq_stable = "\n    ".join(f"assume($stable({s}));" for s in rreq_sigs)

    return f"""`default_nettype none
module formal_top(
  {("," + chr(10) + "  ").join(port_decls)}
);
  reg nl_reset_n = 1'b0;
  reg past_valid = 1'b0;
  always @(posedge nl_clk) begin
    nl_reset_n <= 1'b1;
    past_valid <= 1'b1;
  end

  {chr(10).join("  " + w for w in wire_decls)}

  {module} dut (
    {("," + chr(10) + "    ").join(conns)}
  );

  // Shorthands for engine and inner write-stage control state probes.
  wire [2:0] eng_state       = nl_probe_w_x_atomic_state;
  wire       eng_in_flight_w = nl_probe_w_x_atomic_in_flight;
  wire       eng_w_in_pkt    = nl_probe_w_x_atomic_w_in_pkt;
  wire       eng_dn_r_mid    = nl_probe_w_x_atomic_dn_r_mid;
  wire [2:0] eng_beat        = nl_probe_w_x_atomic_beat;
  wire       eng_w_sent_all  = nl_probe_w_x_atomic_w_sent_all;
  wire       eng_do_write    = nl_probe_w_x_atomic_do_write;
  wire       eng_read_err    = nl_probe_w_x_atomic_read_err;
  wire [1:0] eng_read_res    = nl_probe_w_x_atomic_read_result;
  wire [1:0] eng_write_res   = nl_probe_w_x_atomic_write_result;
  wire       eng_b_sent      = nl_probe_w_x_atomic_b_sent;
  wire       eng_r_sent      = nl_probe_w_x_atomic_r_sent;
  wire [5:0] eng_op          = nl_probe_w_x_atomic_op;
  wire [3:0] eng_op_len      = nl_probe_w_x_atomic_op_len;
  wire       eng_ret_data    = eng_op[0];
  wire       in_w_busy       = nl_probe_w_x_busy;
  wire       in_w_full       = nl_probe_w_x_full;
  wire       in_w_done       = nl_probe_w_x_done;
  wire       in_w_aw_pend    = nl_probe_w_x_aw_pending;
  wire       in_w_rsp_full   = nl_probe_w_x_response_full;
  wire       in_w_reject     = nl_probe_w_x_reject;
  wire       in_w_drop       = nl_probe_w_x_beat_drop;
  wire [3:0] in_w_rem        = nl_probe_w_x_remaining;
  wire       in_pool_cnt     = nl_probe_pool_x_count;
  wire       in_r_cnt        = nl_probe_r_x_count;
  wire       in_r_full       = nl_probe_r_x_full;
  wire       in_r_spare      = nl_probe_r_x_spare;
  wire       in_r_rcvd       = nl_probe_r_x_received;
  wire       in_r_unissued   = nl_probe_r_x_unissued;
  wire       in_r_rsp_last   = nl_probe_r_x_response_last;
  wire       in_r_spare_last = nl_probe_r_x_spare_last;
  wire       in_r_tag        = nl_probe_r_x_slot0_x_tag;
  wire       in_r_tail       = nl_probe_r_x_tail;

  localparam [2:0] ST_IDLE       = 3'd0;
  localparam [2:0] ST_CAPTURE    = 3'd1;
  localparam [2:0] ST_DRAIN      = 3'd2;
  localparam [2:0] ST_ISSUE_READ = 3'd3;
  localparam [2:0] ST_WAIT_READ  = 3'd4;
  localparam [2:0] ST_COMPUTE    = 3'd5;
  localparam [2:0] ST_WRITE      = 3'd6;
  localparam [2:0] ST_ANSWER     = 3'd7;

  // ---------------- Upstream Weft Request Protocol Assumptions ----------------
  reg       up_in_w = 1'b0;
  reg [3:0] up_w_beat = 4'd0;
  reg [3:0] up_w_len = 4'd0;
  reg [5:0] up_w_atom = 6'd0;
  reg [2:0] up_w_size = 3'd0;

  wire up_w_fire = nl_reset_n && nl_wreq_valid && nl_wreq_ready;
  wire up_r_fire = nl_reset_n && nl_rreq_valid && nl_rreq_ready;
  wire [3:0] in_op4 = nl_wreq_atomic[5:2];
  wire in_is_cmp = (in_op4 == 4'd10) || (in_op4 == 4'd11);

  always @(posedge nl_clk) begin
    if (!nl_reset_n) begin
      up_in_w <= 1'b0;
      up_w_beat <= 4'd0;
      up_w_len <= 4'd0;
      up_w_atom <= 6'd0;
      up_w_size <= 3'd0;
    end else if (up_w_fire) begin
      if (nl_wreq_last) begin
        up_in_w <= 1'b0;
        up_w_beat <= 4'd0;
      end else begin
        up_in_w <= 1'b1;
        up_w_beat <= up_w_beat + 4'd1;
        if (!up_in_w) begin
          up_w_len <= nl_wreq_length;
          up_w_atom <= nl_wreq_atomic;
          up_w_size <= nl_wreq_size;
        end
      end
    end
  end

  always @* begin
    if (!nl_reset_n) begin
      assume(!nl_wreq_valid);
      assume(!nl_rreq_valid);
      assume(!nl_axi_bvalid);
      assume(!nl_axi_rvalid);
    end else begin
      // Well-formed Weft write packets (contract points 1, 6, 21).
      if (nl_wreq_valid) begin
        assume(nl_wreq_write == 1'b1);
        assume(nl_wreq_error == 1'b0);
        assume(nl_wreq_source == 2'd0 || nl_wreq_source == 2'd2);
        assume(nl_wreq_size <= 3'd2);
        assume(nl_wreq_first == !up_in_w);
        if (!up_in_w) begin
          assume(nl_wreq_last == (nl_wreq_length == 4'd0));
          if (nl_wreq_atomic != 6'd0) begin
            assume(in_op4 >= 4'd1 && in_op4 <= 4'd11);
            assume(nl_wreq_burst == 2'd1);
            if (in_is_cmp) begin
              assume(nl_wreq_atomic[0] == 1'b1);
              assume(nl_wreq_length == 4'd0 || nl_wreq_length == 4'd1 ||
                     nl_wreq_length == 4'd3 || nl_wreq_length == 4'd7);
              if (nl_wreq_length == 4'd0) assume(nl_wreq_size >= 3'd1);
              else assume(nl_wreq_size == 3'd2);
            end else begin
              assume(nl_wreq_length <= 4'd1);
              if (nl_wreq_length != 4'd0) assume(nl_wreq_size == 3'd2);
            end
          end
        end else begin
          assume(nl_wreq_length == up_w_len);
          assume(nl_wreq_atomic == up_w_atom);
          assume(nl_wreq_size == up_w_size);
          assume(nl_wreq_last == (up_w_beat == up_w_len));
        end
      end
      // Well-formed Weft read packets.
      if (nl_rreq_valid) begin
        assume(nl_rreq_write == 1'b0);
        assume(nl_rreq_error == 1'b0);
        assume(nl_rreq_first == 1'b1 && nl_rreq_last == 1'b1);
        assume(nl_rreq_atomic == 6'd0);
        assume(nl_rreq_source == 2'd1 || nl_rreq_source == 2'd3);
        assume(nl_rreq_size <= 3'd2);
      end
    end
  end

  // AXI/Weft channel stability while valid && !ready.
  always @(posedge nl_clk) begin
    if (past_valid && $past(nl_reset_n) && nl_reset_n) begin
      if ($past(nl_wreq_valid && !nl_wreq_ready)) begin
        assume(nl_wreq_valid);
        {wreq_stable}
      end
      if ($past(nl_rreq_valid && !nl_rreq_ready)) begin
        assume(nl_rreq_valid);
        {rreq_stable}
      end
      if ($past(nl_axi_bvalid && !nl_axi_bready)) begin
        assume(nl_axi_bvalid);
        assume($stable(nl_axi_bid));
        assume($stable(nl_axi_bresp));
      end
      if ($past(nl_axi_rvalid && !nl_axi_rready)) begin
        assume(nl_axi_rvalid);
        assume($stable(nl_axi_rid));
        assume($stable(nl_axi_rdata));
        assume($stable(nl_axi_rresp));
        assume($stable(nl_axi_rlast));
      end
    end
  end

  // ---------------- AXI Subordinate Protocol Model (for valid B and R) ----------------
  // Tracks issued AXI writes/reads so the formal subordinate only returns legal B/R.
  reg [2:0] axi_w_aw_cnt = 3'd0;
  reg [2:0] axi_w_wlast_cnt = 3'd0;
  reg [2:0] axi_r_cnt = 3'd0;
  reg [3:0] axi_r_len0 = 4'd0;
  reg [3:0] axi_r_beat = 4'd0;
  reg [2:0] axi_r_id0 = 3'd0;

  wire axi_aw_fire = nl_reset_n && nl_axi_awvalid && nl_axi_awready;
  wire axi_wl_fire = nl_reset_n && nl_axi_wvalid && nl_axi_wready && nl_axi_wlast;
  wire axi_b_fire  = nl_reset_n && nl_axi_bvalid && nl_axi_bready;
  wire axi_ar_fire = nl_reset_n && nl_axi_arvalid && nl_axi_arready;
  wire axi_r_fire  = nl_reset_n && nl_axi_rvalid && nl_axi_rready;
  wire axi_rl_fire = axi_r_fire && nl_axi_rlast;

  always @(posedge nl_clk) begin
    if (!nl_reset_n) begin
      axi_w_aw_cnt <= 3'd0;
      axi_w_wlast_cnt <= 3'd0;
      axi_r_cnt <= 3'd0;
      axi_r_len0 <= 4'd0;
      axi_r_beat <= 4'd0;
      axi_r_id0 <= 3'd0;
    end else begin
      axi_w_aw_cnt <= axi_w_aw_cnt + axi_aw_fire - axi_b_fire;
      axi_w_wlast_cnt <= axi_w_wlast_cnt + axi_wl_fire - axi_b_fire;
      axi_r_cnt <= axi_r_cnt + axi_ar_fire - axi_rl_fire;
      if (axi_ar_fire && axi_r_cnt == 3'd0) begin
        axi_r_len0 <= nl_axi_arlen;
        axi_r_id0 <= nl_axi_arid;
      end
      if (axi_r_fire) begin
        if (nl_axi_rlast) axi_r_beat <= 4'd0;
        else axi_r_beat <= axi_r_beat + 4'd1;
      end
    end
  end

  always @* begin
    if (nl_reset_n) begin
      // Subordinate sends B only after both AW and WLAST have arrived.
      if (axi_w_aw_cnt == 3'd0 || axi_w_wlast_cnt == 3'd0)
        assume(!nl_axi_bvalid);
      // Subordinate responds to AR in order when single-read or restricts to legal R.
      if (axi_r_cnt == 3'd0)
        assume(!nl_axi_rvalid);
      else if (axi_r_cnt == 3'd1 && nl_axi_rvalid) begin
        assume(nl_axi_rid == axi_r_id0);
        assume(nl_axi_rlast == (axi_r_beat == axi_r_len0));
      end
    end
  end

  // ---------------- Shadow Trackers for Hold, Drain, Answer & Cover ----------------
  reg       ans_b_seen = 1'b0;
  reg [2:0] ans_r_beats = 3'd0;
  reg       ans_r_last_seen = 1'b0;
  reg       saw_write_phase = 1'b0;
  reg       saw_skip_phase = 1'b0;
  reg       completed_write_atomic = 1'b0;
  reg       completed_skip_atomic = 1'b0;
  reg [1:0] wr_during_atomic_rw = 2'd0;

  wire up_wrsp_fire = nl_reset_n && nl_wrsp_valid && nl_wrsp_ready;
  wire up_rrsp_fire = nl_reset_n && nl_rrsp_valid && nl_rrsp_ready;
  wire eng_ans_r_fire = (eng_state == ST_ANSWER) && !eng_r_sent && !eng_dn_r_mid && up_rrsp_fire;
  wire eng_ans_b_fire = (eng_state == ST_ANSWER) && !eng_b_sent && eng_r_sent && !eng_dn_r_mid && up_wrsp_fire;

  always @(posedge nl_clk) begin
    if (!nl_reset_n) begin
      ans_b_seen <= 1'b0;
      ans_r_beats <= 3'd0;
      ans_r_last_seen <= 1'b0;
      saw_write_phase <= 1'b0;
      saw_skip_phase <= 1'b0;
      completed_write_atomic <= 1'b0;
      completed_skip_atomic <= 1'b0;
      wr_during_atomic_rw <= 2'd0;
    end else begin
      completed_write_atomic <= 1'b0;
      completed_skip_atomic <= 1'b0;
      if (eng_state == ST_IDLE) begin
        ans_b_seen <= 1'b0;
        ans_r_beats <= 3'd0;
        ans_r_last_seen <= 1'b0;
        saw_write_phase <= 1'b0;
        saw_skip_phase <= 1'b0;
        wr_during_atomic_rw <= 2'd0;
      end else begin
        if (eng_state == ST_WRITE) saw_write_phase <= 1'b1;
        if (eng_state == ST_COMPUTE && !eng_read_err && !eng_do_write) saw_skip_phase <= 1'b1;
        if (eng_state == ST_ISSUE_READ || eng_state == ST_WAIT_READ ||
            eng_state == ST_COMPUTE || eng_state == ST_WRITE) begin
          if (axi_aw_fire) wr_during_atomic_rw <= wr_during_atomic_rw + 2'd1;
        end
        if (eng_ans_r_fire) begin
          ans_r_beats <= ans_r_beats + 3'd1;
          if (nl_rrsp_last) ans_r_last_seen <= 1'b1;
        end
        if (eng_ans_b_fire) begin
          ans_b_seen <= 1'b0;
          ans_r_beats <= 3'd0;
          ans_r_last_seen <= 1'b0;
          wr_during_atomic_rw <= 2'd0;
          saw_write_phase <= 1'b0;
          saw_skip_phase <= 1'b0;
          if (saw_write_phase) completed_write_atomic <= 1'b1;
          else completed_skip_atomic <= 1'b1;
        end
      end
    end
  end

  // ---------------- Safety Assertions ----------------
  always @* begin
    if (nl_reset_n) begin
      // P1 (Hold): engine admits NO upstream writes from DRAIN through ANSWER.
      if (eng_state >= ST_DRAIN)
        assert(!nl_wreq_ready);

      // P2 (Drain before Read): once past DRAIN, zero earlier writes are in flight.
      if (eng_state >= ST_ISSUE_READ)
        assert(eng_in_flight_w == 1'b0);

      // P3 (No write on Compare mismatch or read error): WRITE state implies do_write && !read_err.
      if (eng_state == ST_WRITE)
        assert(eng_do_write && !eng_read_err);

      // P4 (No write admitted or leaking B during WRITE): up_wrsp_valid is 0 during WRITE.
      if (eng_state == ST_WRITE)
        assert(!nl_wrsp_valid);

      // P5 (Joined response mutual exclusion): in ANSWER, wrsp.valid and rrsp.valid never overlap.
      if (eng_state == ST_ANSWER)
        assert(!(nl_wrsp_valid && nl_rrsp_valid));

      // P6 (Answer framing & exact counts):
      if (eng_state == ST_ANSWER && !eng_r_sent && !eng_dn_r_mid) begin
        assert(nl_rrsp_valid);
        assert(nl_rrsp_first == (eng_beat == 3'd0));
        assert(nl_rrsp_last == (eng_beat == eng_op_len[2:0]));
        assert(eng_ret_data == 1'b1);
      end
      if (eng_state == ST_ANSWER && eng_r_sent && !eng_b_sent && !eng_dn_r_mid) begin
        assert(nl_wrsp_valid);
        assert(nl_wrsp_first == 1'b1 && nl_wrsp_last == 1'b1);
      end
      // On atomic completion (B fires in ANSWER): exactly 1 B and exact R beat count!
      if (eng_ans_b_fire) begin
        assert(ans_b_seen == 1'b0);
        if (eng_ret_data) begin
          assert(ans_r_beats == (eng_op_len[2:0] + 3'd1));
          assert(ans_r_last_seen == 1'b1);
        end else begin
          assert(ans_r_beats == 3'd0);
        end
      end

      // P7 (Atomicity between Read and Write on the AXI port):
      // Before WRITE starts (ISSUE_READ, WAIT_READ, COMPUTE), no write AW fires at the target,
      // and across the entire RMW window at most 1 AW (the engine's own) fires!
      if (eng_state == ST_ISSUE_READ || eng_state == ST_WAIT_READ || eng_state == ST_COMPUTE) begin
        assert(!axi_aw_fire);
        assert(wr_during_atomic_rw == 2'd0);
      end
      if (eng_state == ST_WRITE)
        assert(wr_during_atomic_rw <= 2'd1);

      // P8 (A6.4.8 error propagation & DECERR preservation in ANSWER):
      // Both R and B carry read_res on read error else write_res, and failed R returns zero data.
      if (eng_state == ST_ANSWER && !eng_r_sent && !eng_dn_r_mid) begin
        assert(nl_rrsp_result == (eng_read_err ? eng_read_res : eng_write_res));
        if (eng_read_err || eng_write_res != 2'd0)
          assert(nl_rrsp_data == 32'd0);
      end
      if (eng_state == ST_ANSWER && eng_r_sent && !eng_b_sent && !eng_dn_r_mid) begin
        assert(nl_wrsp_result == (eng_read_err ? eng_read_res : eng_write_res));
      end

      // P9 (Internal read tag MSB isolation): WAIT_READ owns the inner read slot with tag bit 1,
      // and no other state can hold a tag-1 read in the inner adapter.
      if (eng_state == ST_WAIT_READ)
        assert(in_r_cnt && in_r_tag);
      else if (in_r_cnt)
        assert(!in_r_tag);
    end
  end

  // Inductive invariants linking inner write stage and shadow registers to engine state.
  always @* begin
    if (nl_reset_n) begin
      // Upstream write-packet framing matches engine's ordinary-packet tracker.
      assert(up_in_w == (eng_w_in_pkt || eng_state == ST_CAPTURE));
      if (eng_w_in_pkt) assert(eng_state == ST_IDLE && eng_in_flight_w);
      if (up_in_w) assert(up_w_beat >= 4'd1 && up_w_beat <= up_w_len);
      else assert(up_w_beat == 4'd0);
      assert(!in_w_reject && !in_w_drop);
      if (in_w_busy && !in_w_done) begin
        if (eng_state == ST_WRITE)
          assert(in_w_rem == (eng_op_len + 4'd1 - {{1'b0, eng_beat}}));
        else
          assert(in_w_rem == (up_w_len + 4'd1 - up_w_beat));
      end
      // Shared 1-slot inner pool invariant: pool.count == w.busy + r.count <= 1.
      assert(!in_r_tail);
      assert(!(in_w_busy && in_r_cnt));
      assert(in_pool_cnt == (in_w_busy || in_r_cnt));
      if (!in_r_cnt) begin
        assert(!in_r_full && !in_r_spare && !in_r_rcvd && !in_r_unissued);
      end
      if (in_r_unissued) begin
        assert(!in_r_full && !in_r_spare && !in_r_rcvd);
      end
      if (in_r_spare) begin
        assert(in_r_full && !in_r_rsp_last);
      end
      assert(in_r_rcvd == ((in_r_full && in_r_rsp_last) || (in_r_spare && in_r_spare_last)));
      // Inner write-stage occupancy invariant: idle write stage has no pending AW, W or B;
      // a staged B implies AW and W already finished.
      if (!in_w_busy) begin
        assert(!in_w_full && !in_w_aw_pend && !in_w_rsp_full);
      end
      if (in_w_rsp_full) begin
        assert(in_w_done && !in_w_full && !in_w_aw_pend);
      end
      if (eng_state != ST_WRITE) begin
        assert(in_w_busy == eng_in_flight_w);
        if (in_w_busy) assert(in_w_done == !eng_w_in_pkt);
      end else begin
        // During WRITE, inner write stage becomes busy as soon as beat 0 is accepted.
        assert(in_w_busy == (eng_beat != 3'd0 || eng_w_sent_all));
        if (in_w_busy) assert(in_w_done == eng_w_sent_all);
        if (!eng_w_sent_all) assert(eng_beat <= eng_op_len[2:0]);
        assert(wr_during_atomic_rw <= (in_w_busy && !in_w_aw_pend ? 2'd1 : 2'd0));
        assert(!eng_b_sent);
        assert(eng_r_sent == !eng_ret_data);
      end
      if (eng_state <= ST_DRAIN) begin
        assert(wr_during_atomic_rw == 2'd0);
      end
      if (eng_state != ST_IDLE) begin
        assert(eng_op_len <= 4'd3);
      end
      if (eng_state == ST_ANSWER) begin
        assert(!eng_b_sent && !ans_b_seen);
        if (!eng_ret_data) begin
          assert(eng_r_sent == 1'b1);
          assert(ans_r_beats == 3'd0);
        end else if (!eng_r_sent) begin
          assert(ans_r_beats == eng_beat);
          assert(eng_beat <= eng_op_len[2:0]);
          assert(!ans_r_last_seen);
        end else begin
          assert(ans_r_beats == (eng_op_len[2:0] + 3'd1));
          assert(ans_r_last_seen == 1'b1);
        end
      end else begin
        assert(!ans_b_seen && ans_r_beats == 3'd0 && !ans_r_last_seen);
      end
    end
  end

  // ---------------- Cover Every Engine Phase ----------------
  always @(posedge nl_clk) begin
    if (nl_reset_n) begin
      cov_idle:       cover(eng_state == ST_IDLE);
      cov_capture:    cover(eng_state == ST_CAPTURE);
      cov_drain_busy: cover(eng_state == ST_DRAIN && eng_in_flight_w == 1'b1);
      cov_issue_read: cover(eng_state == ST_ISSUE_READ);
      cov_wait_read:  cover(eng_state == ST_WAIT_READ);
      cov_compute:    cover(eng_state == ST_COMPUTE);
      cov_write:      cover(eng_state == ST_WRITE);
      cov_skip:       cover(eng_state == ST_ANSWER && !eng_do_write && !eng_read_err);
      cov_ans_data:   cover(eng_state == ST_ANSWER && eng_ret_data && !eng_r_sent);
      cov_ans_store:  cover(eng_state == ST_ANSWER && !eng_ret_data && !eng_b_sent);
      cov_done_write: cover(completed_write_atomic && eng_state == ST_IDLE);
      cov_done_skip:  cover(completed_skip_atomic && eng_state == ST_IDLE);
    end
  end
endmodule
"""


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--fixture", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--prove-depth", type=int, default=4)
    parser.add_argument("--cover-depth", type=int, default=32)
    args = parser.parse_args()

    args.work.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="proof-", dir=args.work)).resolve()
    subprocess.run([str(args.fixture.resolve()), str(work), "engine"], check=True, timeout=60)
    ports = [
        (n, int(w), int(i))
        for n, w, i in (line.split() for line in (work / "ports.tsv").read_text().splitlines())
    ]
    module = re.search(r"module\s+(\w+)", (work / "network.v").read_text())[1]
    (work / "formal_top.sv").write_text(make_formal_top(ports, module))

    # Do NOT use sby -f; work is a freshly created directory.
    sby_text = f"""[tasks]
prove
cover

[options]
prove: mode prove
prove: depth {args.prove_depth}
prove: timeout 300
cover: mode cover
cover: depth {args.cover_depth}
cover: timeout 300

[engines]
smtbmc z3

[script]
read_verilog -formal network.v
read_verilog -formal -sv formal_top.sv
prep -top formal_top

[files]
network.v
formal_top.sv
"""
    (work / "atomic_engine.sby").write_text(sby_text)
    env = dict(os.environ)
    env["COLUMNS"] = "4096"
    with subprocess.Popen(
        ["sby", "atomic_engine.sby"], cwd=work, stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT, text=True, start_new_session=True, env=env,
    ) as proc:
        try:
            out, _ = proc.communicate(timeout=660)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            out, _ = proc.communicate()
            print(out)
            print("TIMEOUT", work)
            return 1
    print(out)
    print("WORK:", work)
    for task in ("prove", "cover"):
        status = work / f"atomic_engine_{task}" / "status"
        if not status.exists() or status.read_text().split()[0] != "PASS":
            print(f"TASK {task} FAILED (status={status.read_text().strip() if status.exists() else 'missing'})")
            return 1
    print("ATOMIC_ENGINE_FORMAL_PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
