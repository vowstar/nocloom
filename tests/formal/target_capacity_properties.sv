// SPDX-License-Identifier: Apache-2.0
// Engine-neutral IEEE 1800 SystemVerilog Assertions (J1 to J12) for compact
// large-capacity AXI4/AXI3 target adapters. No tool-specific directives.

module target_capacity_properties #(
  parameter int unsigned K = 32,
  parameter int unsigned W_SLOTS = 32,
  parameter int unsigned R_SLOTS = 32,
  parameter int unsigned ID_W = 2,
  parameter int unsigned KEY_W = 2,
  parameter int unsigned PHYS_ID_W = 2,
  parameter int unsigned LEN_W = 4,
  parameter int unsigned DATA_W = 32,
  parameter int unsigned BYTE_SEL_W = 2,
  parameter int unsigned RUSER_W = 1,
  parameter bit SPLIT = 1'b0,
  parameter bit ILV = 1'b1,
  parameter bit DIRECT = 1'b0,
  parameter bit FUSED_MERGE = 1'b0,
  parameter bit WRAP_READS = 1'b0,
  parameter bit KEYED_R_PROGRESS = 1'b0,
  parameter bit POOLED = 1'b0,
  parameter int unsigned R_POOL_SLOTS = 1,
  parameter int unsigned W_POOL_SLOTS = 1,
  parameter bit USE_KEYED_W_CNT = 1'b0,
  parameter int unsigned W_NUM_CNT_KEYS = 1,
  parameter int unsigned TIMEOUT_CYCLES = 0,
  parameter int unsigned WD_W = 1,
  parameter bit REPORT_ONLY = 1'b0,
  parameter bit SHARE_RESP = 1'b1,
  parameter bit ENV_LEGAL_TARGET = 1'b1,
  parameter bit ENV_LEGAL_B = ENV_LEGAL_TARGET,
  parameter bit CHECK_LIVENESS = 1'b0,
  parameter bit CHECK_ORDER_STEP = 1'b0,
  parameter bit MULTI_WRITE = 1'b0,
  parameter bit NATIVE_WRITES = 1'b0,
  parameter bit CHECK_SHARED_ACCOUNT = 1'b0,
  parameter bit CHECK_LONG_READ = 1'b0,
  parameter bit CHECK_MIXED_B = 1'b0,
  parameter int unsigned P_CW = $clog2(K + 1),
  parameter int unsigned W_CW = $clog2(W_SLOTS + 1),
  parameter int unsigned R_CW = $clog2(R_SLOTS + 1),
  parameter int unsigned W_IW = (W_SLOTS > 1) ? $clog2(W_SLOTS) : 1,
  parameter int unsigned R_IW = (R_SLOTS > 1) ? $clog2(R_SLOTS) : 1,
  parameter int unsigned R_AW = SPLIT ? ((R_SLOTS <= 1) ? 1 : $clog2(R_SLOTS))
                                      : ((K <= 1) ? 1 : $clog2(K)),
  parameter int unsigned W_AW = SPLIT ? ((W_SLOTS <= 1) ? 1 : $clog2(W_SLOTS))
                                      : ((K <= 1) ? 1 : $clog2(K))
) (
  input logic clk,
  input logic nl_reset_n,

  // Target-side AXI handshake observations.
  input logic                  nl_axi_awvalid,
  input logic                  nl_axi_awready,
  input logic [PHYS_ID_W-1:0]  nl_axi_awid,
  input logic                  nl_axi_wvalid,
  input logic                  nl_axi_wready,
  input logic                  nl_axi_wlast,
  input logic                  nl_axi_bvalid,
  input logic                  nl_axi_bready,
  input logic [PHYS_ID_W-1:0]  nl_axi_bid,
  input logic [1:0]            nl_axi_bresp,
  input logic                  nl_axi_arvalid,
  input logic                  nl_axi_arready,
  input logic [PHYS_ID_W-1:0]  nl_axi_arid,
  input logic [LEN_W-1:0]      nl_axi_arlen,
  input logic [2:0]            nl_axi_arsize,
  input logic                  nl_axi_rvalid,
  input logic                  nl_axi_rready,
  input logic [PHYS_ID_W-1:0]  nl_axi_rid,
  input logic                  nl_axi_rlast,
  input logic [1:0]            nl_axi_rresp,
  input logic [DATA_W-1:0]     nl_axi_rdata,
  input logic [RUSER_W-1:0]    nl_axi_ruser,

  // Upstream request and response handshake observations.
  input logic                  w_req_valid,
  input logic                  w_req_ready,
  input logic                  w_req_first,
  input logic                  w_req_last,
  input logic                  w_req_error,
  input logic [ID_W-1:0]       w_req_id,
  input logic                  r_req_valid,
  input logic                  r_req_ready,
  input logic                  r_req_error,
  input logic [ID_W-1:0]       r_req_id,
  input logic [LEN_W-1:0]      r_req_len,
  input logic [2:0]            r_req_size,
  input logic [LEN_W+BYTE_SEL_W:0] r_req_addr_low,
  input logic [1:0]            r_req_burst,
  input logic                  w_rsp_valid,
  input logic                  w_rsp_ready,
  input logic [ID_W-1:0]       w_rsp_id,
  input logic [1:0]            w_rsp_code,
  input logic                  r_rsp_valid,
  input logic                  r_rsp_ready,
  input logic [ID_W-1:0]       r_rsp_id,
  input logic [1:0]            r_rsp_code,
  input logic                  r_rsp_first,
  input logic                  r_rsp_last,
  input logic [DATA_W-1:0]     r_rsp_data,
  input logic [RUSER_W-1:0]    r_rsp_user,
  input logic                  r_rsp_cut,

  // Nondeterministic free observer selectors.
  input logic                  trk_pick,
  input logic [BYTE_SEL_W-1:0] trk_byte_sel,
  input logic [LEN_W-1:0]      trk_beat_sel,
  input logic                  fifo_pick_a,
  input logic                  fifo_pick_b,
  input logic                  g_pick_a,
  input logic                  g_pick_b,

  // Pool and delayed-release probes.
  input logic [P_CW-1:0]       pool_count,
  input logic                  pool_full,
  input logic                  pool_nearly_full,
  input logic [W_CW-1:0]       write_pool_count,
  input logic [R_CW-1:0]       read_pool_count,
  input logic                  read_pool_full,
  input logic                  write_pool_full,
  input logic                  read_release,
  input logic [R_IW-1:0]       read_release_row,
  input logic                  write_release,
  input logic                  write_release_has_row,
  input logic [R_CW-1:0]       r_live_count,

  // Row table probes (read/shared rows 0..R_SLOTS-1; split write rows 0..W_SLOTS-1).
  input logic [R_SLOTS-1:0][2:0]        r_state,
  input logic [R_SLOTS-1:0]             r_is_read,
  input logic [R_SLOTS-1:0][KEY_W-1:0]  r_key,
  input logic [R_SLOTS-1:0][R_AW-1:0]   r_ahead,
  input logic [R_SLOTS-1:0][LEN_W-1:0]  r_left,
  input logic [W_SLOTS-1:0][2:0]        w_state,
  input logic [W_SLOTS-1:0]             w_is_read,
  input logic [W_SLOTS-1:0][KEY_W-1:0]  w_key,
  input logic [W_SLOTS-1:0][W_AW-1:0]   w_ahead,
  input logic [R_SLOTS-1:0][R_IW-1:0]   r_order_row,
  input logic [R_SLOTS-1:0][1:0]        r_order_tag,
  input logic [W_SLOTS-1:0][W_IW-1:0]   w_order_row,
  input logic [W_SLOTS-1:0][1:0]        w_order_tag,
  input logic [W_SLOTS-1:0][KEY_W-1:0]  w_order_key,
  input logic [R_IW-1:0]                r_ord_admit_row,
  input logic                          r_ord_admit_is_local,
  input logic [R_IW-1:0]                r_ord_retire_row,
  input logic                          r_ord_local_load,
  input logic [R_IW-1:0]                r_ord_local_row,
  input logic [W_CW-1:0]                w_ord_count,
  input logic [W_IW-1:0]                w_ord_admit_row,
  input logic [KEY_W-1:0]               w_ord_admit_key,
  input logic                          w_ord_admit_is_local,
  input logic                          w_ord_retire,
  input logic [W_IW-1:0]                w_ord_retire_row,

  // AR, H[0..1], local_active, B hold, and output stall probes.
  input logic                  ar_pending,
  input logic                  ar_blocked,
  input logic [R_IW-1:0]       ar_row,
  input logic [KEY_W-1:0]      ar_id,
  input logic [1:0]            buf_used,
  input logic                  buf_enq,
  input logic                  buf_deq,
  input logic                  buf_tail_p0,
  input logic                  buf_tail_p1,
  input logic [R_IW-1:0]       buf0_row,
  input logic [R_IW-1:0]       buf1_row,
  input logic [KEY_W-1:0]      buf0_key,
  input logic [KEY_W-1:0]      buf1_key,
  input logic [DATA_W-1:0]     buf0_data,
  input logic [DATA_W-1:0]     buf1_data,
  input logic [1:0]            buf0_code,
  input logic [1:0]            buf1_code,
  input logic                  buf0_tail,
  input logic                  buf1_tail,
  input logic [R_CW-1:0]       r_owed,
  input logic                  local_valid,
  input logic                  local_load_req,
  input logic                  local_turn,
  input logic [R_IW-1:0]       local_row,
  input logic [LEN_W-1:0]      local_left,
  input logic                  local_first,
  input logic [1:0]            local_code,
  input logic                  out_stalled,
  input logic [1:0]            out_owner,
  input logic [R_IW-1:0]       out_row,
  input logic                  burst_held,
  input logic                  r_receive,
  input logic                  r_receive_tail,
  input logic [R_IW-1:0]       r_receive_row,
  input logic                  r_direct_offer,
  input logic                  h_push,
  input logic                  h_pop,
  input logic                  r_pop_evt,
  input logic                  r_accept_evt,
  input logic                  w_busy,
  input logic                  w_head_in,
  input logic                  w_head_pending,
  input logic                  w_accept_evt,
  input logic                  w_push_evt,
  input logic                  w_refused_evt,
  input logic                  b_parked,
  input logic [PHYS_ID_W-1:0]  b_parked_phys,
  input logic                  bhold_valid,
  input logic                  bhold_has_row,
  input logic [W_IW-1:0]       bhold_row,
  input logic                  w_b_fire_evt,
  input logic                  w_tail_pending,
  input logic [W_IW-1:0]       w_tail_slot,
  input logic                  timeout_failed,
  input logic                  timeout_b_owed,
  input logic [4:0]            timeout_waiting,
  input logic [4:0][WD_W-1:0]  timeout_count,
  input logic                  held_ar,
  input logic                  held_aw,
  input logic                  held_w,

  // Optional keyed write admission counters and pooled physical ID tables.
  input logic [W_NUM_CNT_KEYS-1:0][W_CW-1:0] w_key_cnt,
  input logic [R_POOL_SLOTS-1:0][R_CW-1:0]   r_id_pool_cnt,
  input logic [R_POOL_SLOTS-1:0][KEY_W-1:0]  r_id_pool_key,
  input logic [W_POOL_SLOTS-1:0][W_CW-1:0]   w_id_pool_cnt,
  input logic [W_POOL_SLOTS-1:0][KEY_W-1:0]  w_id_pool_key
);

  localparam logic [2:0] ST_FREE         = 3'd0;
  localparam logic [2:0] ST_NATIVE       = 3'd1;
  localparam logic [2:0] ST_LOCAL_MISS   = 3'd2;
  localparam logic [2:0] ST_LOCAL_ERR    = 3'd3;
  localparam logic [2:0] ST_LOCAL_ACTIVE = 3'd4;
  localparam logic [2:0] ST_ORDERED      = 3'd5;
  localparam logic [2:0] ST_WRITE_WAIT   = 3'd6;

  localparam int unsigned N_PHYS = (1 << PHYS_ID_W);
  localparam int unsigned N_IDS  = (1 << ID_W);
  // A direction can fill its own pool. Round up for circular pointer wrap.
  // A bad nonpooled RID can retire a different row and leave its AR in the ledger.
  localparam int unsigned R_PTR_W = (POOLED || ENV_LEGAL_TARGET) ? R_IW :
                                    $clog2((K > 4) ? K : 4);
  localparam int unsigned R_DEPTH = 1 << R_PTR_W;
  localparam int unsigned W_DEPTH = 1 << W_IW;

  default clocking cb @(posedge clk); endclocking
  default disable iff (!nl_reset_n);

  // =========================================================================
  // Post-Reset Indicator and Previous-Cycle Observer State
  // =========================================================================
  logic                           f_init;
  logic [R_SLOTS-1:0][2:0]        r_prev_state;
  logic [R_SLOTS-1:0]             r_prev_ord_live;
  logic [R_SLOTS-1:0][R_AW-1:0]   r_prev_ahead;
  logic [W_SLOTS-1:0][2:0]        w_prev_state;
  logic [W_SLOTS-1:0]             w_prev_armed;
  logic [W_SLOTS-1:0][W_AW-1:0]   w_prev_ahead;
  logic                           prev_timeout_failed;
  logic                           prev_local_valid;
  logic [R_IW-1:0]                prev_local_row;
  logic [R_POOL_SLOTS-1:0][R_CW-1:0]  r_pool_prev_cnt;
  logic [R_POOL_SLOTS-1:0][KEY_W-1:0] r_pool_prev_key;
  logic [W_POOL_SLOTS-1:0][W_CW-1:0]  w_pool_prev_cnt;
  logic [W_POOL_SLOTS-1:0][KEY_W-1:0] w_pool_prev_key;

  // =========================================================================
  // Independent Target & Upstream Scoreboards (driven ONLY by port handshakes)
  // =========================================================================
  logic [R_CW-1:0] sb_r_cnt [0:N_PHYS-1];
  logic [W_CW-1:0] sb_aw_cnt [0:N_PHYS-1];
  logic [W_CW-1:0] sb_w_total;
  logic [W_CW-1:0] sb_aw_total;
  logic [R_CW-1:0] sb_r_total;
  logic [LEN_W-1:0] sb_r_len_q [0:N_PHYS-1][0:R_DEPTH-1];
  logic [R_PTR_W-1:0] sb_r_head [0:N_PHYS-1];
  logic [R_PTR_W-1:0] sb_r_tail [0:N_PHYS-1];
  logic [LEN_W-1:0] sb_r_rem [0:N_PHYS-1];
  logic             sb_r_mid [0:N_PHYS-1];
  logic [PHYS_ID_W-1:0] sb_unpaired_aw [0:W_DEPTH-1];
  logic [W_IW-1:0] sb_aw_head, sb_aw_tail;
  logic [W_CW-1:0] sb_aw_unpaired, sb_w_unpaired;
  logic [W_CW-1:0] sb_completed_w [0:N_PHYS-1];

  // Upstream external obligations (independent of DUT row tables).
  logic [R_CW-1:0] up_r_live;
  logic [W_CW-1:0] up_w_live;
  logic [R_CW-1:0] ext_id_live [0:N_IDS-1];

  wire sb_ar_fire  = nl_axi_arvalid && nl_axi_arready;
  wire sb_r_fire   = nl_axi_rvalid && nl_axi_rready;
  wire sb_aw_fire  = nl_axi_awvalid && nl_axi_awready;
  wire sb_w_last   = nl_axi_wvalid && nl_axi_wready && nl_axi_wlast;
  wire sb_b_fire   = nl_axi_bvalid && nl_axi_bready;
  wire up_r_fire   = r_req_valid && r_req_ready;
  wire up_w_fire   = w_req_valid && w_req_ready && w_req_first;
  wire up_rrsp_hs  = r_rsp_valid && r_rsp_ready;
  wire up_rrsp_tl  = up_rrsp_hs && r_rsp_last;
  wire up_wrsp_hs  = w_rsp_valid && w_rsp_ready;

  wire sb_r_has_id = (sb_r_cnt[nl_axi_rid] != '0);
  wire [LEN_W-1:0] sb_r_cur_rem = sb_r_mid[nl_axi_rid] ? sb_r_rem[nl_axi_rid]
                                                       : sb_r_len_q[nl_axi_rid][sb_r_head[nl_axi_rid]];
  wire sb_r_exp_last = sb_r_has_id && (sb_r_cur_rem == '0);
  wire sb_r_fin = sb_r_fire && sb_r_exp_last;
  // AXI4 orders W packets by AW, even if one channel handshakes first. A B is legal
  // only after its own ID has a completed pair, not just an AW and some other WLAST.
  wire sb_pair_old_aw = (sb_aw_unpaired != '0) && sb_w_last;
  wire sb_pair_new_aw = sb_aw_fire &&
      ((sb_w_unpaired != '0) || ((sb_aw_unpaired == '0) && sb_w_last));
  wire sb_write_pair = sb_pair_old_aw || sb_pair_new_aw;
  wire [PHYS_ID_W-1:0] sb_pair_id =
      sb_pair_old_aw ? sb_unpaired_aw[sb_aw_head] : nl_axi_awid;

  always_ff @(posedge clk or negedge nl_reset_n) begin
    if (!nl_reset_n) begin
      sb_aw_head <= '0;
      sb_aw_tail <= '0;
      sb_aw_unpaired <= '0;
      sb_w_unpaired <= '0;
      for (int unsigned p = 0; p < N_PHYS; p++)
        sb_completed_w[p] <= '0;
    end else if (!timeout_failed) begin
      sb_aw_unpaired <= sb_aw_unpaired + W_CW'(sb_aw_fire) - W_CW'(sb_write_pair);
      sb_w_unpaired <= sb_w_unpaired + W_CW'(sb_w_last) - W_CW'(sb_write_pair);
      if (sb_aw_fire && !sb_pair_new_aw) begin
        sb_unpaired_aw[sb_aw_tail] <= nl_axi_awid;
        sb_aw_tail <= sb_aw_tail + 1'b1;
      end
      if (sb_pair_old_aw)
        sb_aw_head <= sb_aw_head + 1'b1;
      for (int unsigned p = 0; p < N_PHYS; p++)
        sb_completed_w[p] <= sb_completed_w[p] +
          W_CW'(sb_write_pair && sb_pair_id == PHYS_ID_W'(p)) -
          W_CW'(sb_b_fire && nl_axi_bid == PHYS_ID_W'(p));
    end
  end

  always_ff @(posedge clk or negedge nl_reset_n) begin
    if (!nl_reset_n) begin
      sb_r_total <= '0;
      sb_aw_total <= '0;
      sb_w_total <= '0;
      up_r_live <= '0;
      up_w_live <= '0;
      for (int unsigned p = 0; p < N_PHYS; p++) begin
        sb_r_cnt[p] <= '0;
        sb_aw_cnt[p] <= '0;
        sb_r_head[p] <= '0;
        sb_r_tail[p] <= '0;
        sb_r_rem[p] <= '0;
        sb_r_mid[p] <= 1'b0;
      end
      for (int unsigned q = 0; q < N_IDS; q++)
        ext_id_live[q] <= '0;
    end else begin
      sb_r_total <= sb_r_total + R_CW'(sb_ar_fire && !timeout_failed) - R_CW'(sb_r_fin && !timeout_failed);
      sb_aw_total <= sb_aw_total + W_CW'(sb_aw_fire && !timeout_failed) - W_CW'(sb_b_fire && !timeout_failed);
      sb_w_total <= sb_w_total + W_CW'(sb_w_last && !timeout_failed) - W_CW'(sb_b_fire && !timeout_failed);
      if (!(REPORT_ONLY && timeout_failed)) begin
        up_r_live <= up_r_live + R_CW'(up_r_fire) - R_CW'(up_rrsp_tl);
        up_w_live <= up_w_live + W_CW'(up_w_fire) - W_CW'(up_wrsp_hs);
        for (int unsigned q = 0; q < N_IDS; q++) begin
          logic inc_q, dec_q;
          inc_q = up_r_fire && (r_req_id == ID_W'(q));
          dec_q = up_rrsp_tl && (r_rsp_id == ID_W'(q));
          ext_id_live[q] <= ext_id_live[q] + R_CW'(inc_q) - R_CW'(dec_q);
        end
      end
      if (sb_ar_fire && !timeout_failed) begin
        sb_r_len_q[nl_axi_arid][sb_r_tail[nl_axi_arid]] <= nl_axi_arlen;
        sb_r_tail[nl_axi_arid] <= sb_r_tail[nl_axi_arid] + 1'b1;
      end
      if (sb_r_fire && !timeout_failed && sb_r_has_id) begin
        if (sb_r_exp_last) begin
          sb_r_head[nl_axi_rid] <= sb_r_head[nl_axi_rid] + 1'b1;
          sb_r_mid[nl_axi_rid] <= 1'b0;
        end else begin
          sb_r_rem[nl_axi_rid] <= sb_r_cur_rem - 1'b1;
          sb_r_mid[nl_axi_rid] <= 1'b1;
        end
      end
      for (int unsigned p = 0; p < N_PHYS; p++) begin
        logic ar_p, rf_p, aw_p, bf_p;
        ar_p = sb_ar_fire && !timeout_failed && (nl_axi_arid == PHYS_ID_W'(p));
        rf_p = sb_r_fin && !timeout_failed && (nl_axi_rid == PHYS_ID_W'(p));
        aw_p = sb_aw_fire && !timeout_failed && (nl_axi_awid == PHYS_ID_W'(p));
        bf_p = sb_b_fire && !timeout_failed && (nl_axi_bid == PHYS_ID_W'(p)) && (sb_aw_cnt[p] != '0);
        sb_r_cnt[p] <= sb_r_cnt[p] + R_CW'(ar_p) - R_CW'(rf_p);
        sb_aw_cnt[p] <= sb_aw_cnt[p] + W_CW'(aw_p) - W_CW'(bf_p);
      end
    end
  end

  // Legal AXI target environment assumptions (independent of DUT internals).
  logic                 sb_r_any_mid;
  logic [PHYS_ID_W-1:0] sb_r_mid_id;
  always_comb begin
    sb_r_any_mid = 1'b0;
    sb_r_mid_id  = '0;
    for (int unsigned p = 0; p < N_PHYS; p++) begin
      if (sb_r_mid[p]) begin
        sb_r_any_mid = 1'b1;
        sb_r_mid_id  = PHYS_ID_W'(p);
      end
    end
  end

  generate
    if (POOLED || ENV_LEGAL_TARGET) begin : g_read_queue
      p_j3_ar_queue_has_space: assert property (
        !timeout_failed && sb_ar_fire && !(sb_r_fin && nl_axi_rid == nl_axi_arid)
        |-> sb_r_cnt[nl_axi_arid] < R_SLOTS
      );
    end
    p_j3_aw_queue_has_space: assert property (
      !timeout_failed && sb_aw_fire && !sb_write_pair |-> sb_aw_unpaired < W_SLOTS
    );
    if (ENV_LEGAL_B) begin : g_legal_b_env
      a_env_b_issued: assume property (nl_axi_bvalid |-> sb_completed_w[nl_axi_bid] != '0);
      if (SPLIT && W_SLOTS == 2 && !SHARE_RESP && !POOLED && TIMEOUT_CYCLES == 0) begin : g_two_slots
        // The two completion stages can accept a legal B for either write row.
        p_legal_b_ready: assert property (nl_axi_bvalid |-> nl_axi_bready);
      end else begin : g_stall
        a_env_b_stable: assume property (
          nl_axi_bvalid && !nl_axi_bready |=>
            nl_axi_bvalid && $stable(nl_axi_bid) && $stable(nl_axi_bresp)
        );
      end
    end
    if (ENV_LEGAL_TARGET) begin : g_legal_env
      a_env_r_issued: assume property (
        nl_axi_rvalid |-> sb_r_has_id && (nl_axi_rlast == sb_r_exp_last)
      );
      if (!ILV) begin : g_legal_no_ilv
        a_env_r_no_interleave: assume property (
          (nl_axi_rvalid && sb_r_any_mid) |-> (nl_axi_rid == sb_r_mid_id)
        );
      end
      a_env_r_stable: assume property (
        nl_axi_rvalid && !nl_axi_rready |=>
          nl_axi_rvalid && $stable(nl_axi_rid) && $stable(nl_axi_rlast) &&
          $stable(nl_axi_rresp) && $stable(nl_axi_rdata) && $stable(nl_axi_ruser)
      );
    end
  endgenerate

  // =========================================================================
  // Derived Row Classifications
  // =========================================================================
  logic [R_SLOTS-1:0] r_owned, r_ord_live, r_local_wait, r_native_issued, r_native_unrecv;
  logic [W_SLOTS-1:0] w_owned, w_armed, w_native_wait;
  logic [P_CW:0]      r_owned_cnt, w_owned_cnt;
  logic [R_CW-1:0]    r_ord_total;

  always_comb begin
    r_owned_cnt = '0;
    w_owned_cnt = '0;
    r_ord_total = '0;
    for (int unsigned i = 0; i < R_SLOTS; i++) begin
      r_owned[i] = (r_state[i] != ST_FREE);
      r_ord_live[i] = r_is_read[i] && (r_state[i] != ST_FREE) && (r_state[i] != ST_ORDERED);
      r_local_wait[i] = r_is_read[i] &&
                        ((r_state[i] == ST_LOCAL_MISS) || (r_state[i] == ST_LOCAL_ERR) ||
                         (r_state[i] == ST_LOCAL_ACTIVE));
      r_native_issued[i] = r_is_read[i] && (r_state[i] == ST_NATIVE) &&
                           (!ar_pending || (ar_row != R_IW'(i)));
      r_native_unrecv[i] = r_native_issued[i] &&
                           !(buf_tail_p0 && (buf0_row == R_IW'(i))) &&
                           !(buf_tail_p1 && (buf1_row == R_IW'(i)));
      if (r_owned[i])
        r_owned_cnt = r_owned_cnt + 1'b1;
      if (r_ord_live[i])
        r_ord_total = r_ord_total + 1'b1;
    end
    for (int unsigned i = 0; i < W_SLOTS; i++) begin
      w_owned[i] = (w_state[i] != ST_FREE);
      w_armed[i] = !w_is_read[i] &&
                   ((w_state[i] == ST_NATIVE) || (w_state[i] == ST_LOCAL_MISS) ||
                    (w_state[i] == ST_LOCAL_ERR));
      w_native_wait[i] = !w_is_read[i] && (w_state[i] == ST_NATIVE) &&
                         (!w_tail_pending || (w_tail_slot != W_IW'(i)));
      if (w_owned[i])
        w_owned_cnt = w_owned_cnt + 1'b1;
    end
  end

  always_ff @(posedge clk or negedge nl_reset_n) begin
    if (!nl_reset_n) begin
      f_init <= 1'b1;
      r_prev_state <= '0;
      r_prev_ord_live <= '0;
      r_prev_ahead <= '0;
      w_prev_state <= '0;
      w_prev_armed <= '0;
      w_prev_ahead <= '0;
      prev_timeout_failed <= 1'b0;
      prev_local_valid <= 1'b0;
      prev_local_row <= '0;
      r_pool_prev_cnt <= '0;
      r_pool_prev_key <= '0;
      w_pool_prev_cnt <= '0;
      w_pool_prev_key <= '0;
    end else begin
      f_init <= 1'b0;
      r_prev_state <= r_state;
      r_prev_ord_live <= r_ord_live;
      r_prev_ahead <= r_ahead;
      w_prev_state <= w_state;
      w_prev_armed <= w_armed;
      w_prev_ahead <= w_ahead;
      prev_timeout_failed <= timeout_failed;
      prev_local_valid <= local_valid;
      prev_local_row <= local_row;
      r_pool_prev_cnt <= r_id_pool_cnt;
      r_pool_prev_key <= r_id_pool_key;
      w_pool_prev_cnt <= w_id_pool_cnt;
      w_pool_prev_key <= w_id_pool_key;
    end
  end

  wire [1:0] w_rowless_credit =
      {1'b0, (bhold_valid && !bhold_has_row)} +
      {1'b0, (write_release && !write_release_has_row)};

  // =========================================================================
  // J1: Pool Count Conservation, Registered Full Flags, and Capacity Bounds
  // =========================================================================
  generate
    if (SPLIT) begin : g_j1_split
      p_j1_read_pool: assert property (
        ({{(P_CW + 1 - R_CW){1'b0}}, read_pool_count} == r_owned_cnt) &&
        (read_pool_count <= R_CW'(R_SLOTS)) &&
        (read_pool_full == (read_pool_count == R_CW'(R_SLOTS)))
      );
      p_j1_write_pool: assert property (
        ({{(P_CW + 1 - W_CW){1'b0}}, write_pool_count} ==
         (w_owned_cnt + {{(P_CW - 1){1'b0}}, w_rowless_credit})) &&
        (write_pool_count <= W_CW'(W_SLOTS)) &&
        (write_pool_full == (write_pool_count == W_CW'(W_SLOTS)))
      );
    end else begin : g_j1_shared
      if (CHECK_SHARED_ACCOUNT) begin : g_ports
        logic [P_CW-1:0] port_count;
        logic read_credit, write_credit;
        wire [P_CW-1:0] reserved_head = P_CW'(w_head_in || w_head_pending);
        wire [P_CW-1:0] accepted_count = pool_count - reserved_head;
        wire [P_CW-1:0] delta = P_CW'(up_r_fire) + P_CW'(up_w_fire)
                               - P_CW'(read_credit) - P_CW'(write_credit);
        always_ff @(posedge clk or negedge nl_reset_n) begin
          if (!nl_reset_n) begin
            port_count <= '0;
            read_credit <= 1'b0;
            write_credit <= 1'b0;
          end else begin
            port_count <= port_count + delta;
            read_credit <= up_rrsp_tl;
            write_credit <= up_wrsp_hs;
          end
        end
        p_j1_port_balance: assert property (pool_count == port_count + reserved_head);
        p_j1_port_step: assert property (1'b1 |=> accepted_count == $past(accepted_count + delta));
        p_j1_full_flags: assert property (pool_full == (pool_count == P_CW'(K)) &&
                                         pool_nearly_full == (pool_count >= P_CW'(K - 1)));
        c_j1_full_mixed: cover property (pool_full && r_live_count != 0 && w_ord_count != 0);
      end
      p_j1_shared_pool: assert property (
        ({1'b0, pool_count} == (r_owned_cnt + {{(P_CW - 1){1'b0}}, w_rowless_credit})) &&
        (pool_count <= P_CW'(K)) &&
        (pool_full == (pool_count == P_CW'(K))) &&
        ((K < 2) || (pool_nearly_full == (pool_count >= P_CW'(K - 1))))
      );
    end
  endgenerate

  // =========================================================================
  // J2: Global Read Ahead Bijection, Per-Key Write Bijection, and Counters
  // =========================================================================
  logic j2_r_bound_ok, j2_r_distinct_ok;
  logic j2_w_bound_ok, j2_w_distinct_ok;
  logic j2_keyed_w_ok;

  always_comb begin
    j2_r_bound_ok = (r_live_count == r_ord_total);
    j2_r_distinct_ok = 1'b1;
    for (int unsigned i = 0; i < R_SLOTS; i++) begin
      if (r_ord_live[i] && !({{(R_CW - R_AW){1'b0}}, r_ahead[i]} < r_ord_total))
        j2_r_bound_ok = 1'b0;
      for (int unsigned j = i + 1; j < R_SLOTS; j++) begin
        if (r_ord_live[i] && r_ord_live[j] && (r_ahead[i] == r_ahead[j]))
          j2_r_distinct_ok = 1'b0;
      end
    end

    j2_w_bound_ok = 1'b1;
    j2_w_distinct_ok = 1'b1;
    for (int unsigned i = 0; i < W_SLOTS; i++) begin
      logic [W_CW-1:0] cnt_w;
      cnt_w = '0;
      for (int unsigned j = 0; j < W_SLOTS; j++) begin
        if (w_armed[j] && (w_key[j] == w_key[i]))
          cnt_w = cnt_w + W_CW'(1);
      end
      if (w_armed[i] && !({{(W_CW - W_AW){1'b0}}, w_ahead[i]} < cnt_w))
        j2_w_bound_ok = 1'b0;
      for (int unsigned j = i + 1; j < W_SLOTS; j++) begin
        if (w_armed[i] && w_armed[j] && (w_key[i] == w_key[j]) &&
            (w_ahead[i] == w_ahead[j]))
          j2_w_distinct_ok = 1'b0;
      end
    end

    j2_keyed_w_ok = 1'b1;
    if (USE_KEYED_W_CNT) begin
      for (int unsigned k = 0; k < W_NUM_CNT_KEYS; k++) begin
        logic [W_CW-1:0] exact_wc;
        exact_wc = '0;
        for (int unsigned i = 0; i < W_SLOTS; i++)
          if (w_armed[i] && (w_key[i] == KEY_W'(k)))
            exact_wc = exact_wc + W_CW'(1);
        if (w_key_cnt[k] != exact_wc)
          j2_keyed_w_ok = 1'b0;
      end
    end
  end

  p_j2_r_bound:    assert property (j2_r_bound_ok);
  p_j2_r_distinct: assert property (j2_r_distinct_ok);
  p_j2_w_bound:    assert property (j2_w_bound_ok);
  p_j2_w_distinct: assert property (j2_w_distinct_ok);
  generate
    if (USE_KEYED_W_CNT) begin : g_j2_keyed_w
      p_j2_keyed_w_cnt: assert property (j2_keyed_w_ok);
    end
  endgenerate

  // =========================================================================
  // J3: Target Channel Obligations, Native Frontier Match, Bad RID & Bad RLAST
  // =========================================================================
  p_j3_ar_stable: assert property (
    (nl_axi_arvalid && !nl_axi_arready) |=>
      nl_axi_arvalid && $stable(nl_axi_arid) && $stable(nl_axi_arlen)
  );
  p_j3_aw_stable: assert property (
    (nl_axi_awvalid && !nl_axi_awready) |=>
      nl_axi_awvalid && $stable(nl_axi_awid)
  );
  p_j3_w_stable: assert property (
    (nl_axi_wvalid && !nl_axi_wready) |=>
      nl_axi_wvalid && $stable(nl_axi_wlast)
  );
  p_j3_up_r_live_exact: assert property (
    !(REPORT_ONLY && timeout_failed) |-> (up_r_live == r_ord_total)
  );
  p_j3_no_unsolicited_target: assert property (
    !timeout_failed |-> (
      (!nl_axi_arvalid || (r_ord_total != '0)) &&
      (!nl_axi_awvalid || (w_owned_cnt != '0)) &&
      (!nl_axi_wvalid  || (w_owned_cnt != '0))
    )
  );
  p_j3_no_unsolicited_up_rsp: assert property (
    !(REPORT_ONLY && timeout_failed) |-> (
      (!r_rsp_valid || (up_r_live != '0)) &&
      (!w_rsp_valid || (up_w_live != '0))
    )
  );

  logic [KEY_W-1:0] obs_r_key, obs_b_key;
  wire              obs_r_pool_owned = !POOLED ||
      ((int'(nl_axi_rid) < R_POOL_SLOTS) && (r_id_pool_cnt[nl_axi_rid] != '0));
  wire              obs_b_pool_owned = !POOLED ||
      ((int'(nl_axi_bid) < W_POOL_SLOTS) && (w_id_pool_cnt[nl_axi_bid] != '0));
  always_comb begin
    if (POOLED) begin
      obs_r_key = obs_r_pool_owned ? r_id_pool_key[nl_axi_rid] : '0;
      obs_b_key = obs_b_pool_owned ? w_id_pool_key[nl_axi_bid] : '0;
    end else begin
      obs_r_key = nl_axi_rid[KEY_W-1:0];
      obs_b_key = nl_axi_bid[KEY_W-1:0];
    end
  end

  // Minimum global r_ahead among key-matched unreceived native rows and among ALL unreceived
  // native rows (illegal-RID fallback). Any global minimum over r_native_unrecv is automatically
  // its own key's unreceived frontier.
  logic [R_SLOTS-1:0] obs_r_match_mask, obs_r_fb_mask;
  logic [R_IW-1:0]    obs_r_match_idx, obs_r_fb_idx;
  logic               obs_r_match_any, obs_r_fb_any;
  logic [R_AW-1:0]    obs_r_match_min, obs_r_fb_min;
  logic               obs_r_fb_is_key_frontier;
  logic [W_SLOTS-1:0] obs_b_match;

  always_comb begin
    obs_r_match_any = 1'b0;
    obs_r_match_idx = '0;
    obs_r_match_min = {R_AW{1'b1}};
    obs_r_fb_any    = 1'b0;
    obs_r_fb_idx    = '0;
    obs_r_fb_min    = {R_AW{1'b1}};
    for (int unsigned i = 0; i < R_SLOTS; i++) begin
      if (r_native_unrecv[i]) begin
        if (!obs_r_fb_any || (r_ahead[i] < obs_r_fb_min)) begin
          obs_r_fb_any = 1'b1;
          obs_r_fb_idx = R_IW'(i);
          obs_r_fb_min = r_ahead[i];
        end
        if (obs_r_pool_owned && (r_key[i] == obs_r_key)) begin
          if (!obs_r_match_any || (r_ahead[i] < obs_r_match_min)) begin
            obs_r_match_any = 1'b1;
            obs_r_match_idx = R_IW'(i);
            obs_r_match_min = r_ahead[i];
          end
        end
      end
    end
    obs_r_match_mask = '0;
    obs_r_fb_mask    = '0;
    if (obs_r_match_any)
      obs_r_match_mask[obs_r_match_idx] = 1'b1;
    if (obs_r_fb_any)
      obs_r_fb_mask[obs_r_fb_idx] = 1'b1;

    obs_r_fb_is_key_frontier = 1'b1;
    if (obs_r_fb_any) begin
      for (int unsigned j = 0; j < R_SLOTS; j++) begin
        if (r_native_unrecv[j] && (r_key[j] == r_key[obs_r_fb_idx]) &&
            (r_ahead[j] < r_ahead[obs_r_fb_idx]))
          obs_r_fb_is_key_frontier = 1'b0;
      end
    end

    for (int unsigned i = 0; i < W_SLOTS; i++) begin
      obs_b_match[i] = obs_b_pool_owned && w_native_wait[i] &&
                       (w_ahead[i] == '0) && (w_key[i] == obs_b_key);
    end
  end

  wire obs_r_sel_any   = obs_r_match_any || (!POOLED && obs_r_fb_any);
  wire [R_IW-1:0] obs_r_sel_idx = obs_r_match_any ? obs_r_match_idx : obs_r_fb_idx;
  // A matching physical ID uses the length captured at AR, including fused reads.
  // An unowned ID has no external transaction, so check the chosen fallback row.
  wire obs_r_exp_tail  = (FUSED_MERGE && obs_r_match_any) ?
                         sb_r_exp_last : (r_left[obs_r_sel_idx] == '0);
  wire obs_r_bad_rid   = sb_r_fire && !timeout_failed && !POOLED && !obs_r_match_any && obs_r_fb_any;
  wire obs_r_bad_rlast = sb_r_fire && !timeout_failed && obs_r_match_any && (nl_axi_rlast != obs_r_exp_tail);
  wire obs_r_direct_avail = DIRECT && (buf_used == 2'd0) && sb_r_fire && !timeout_failed && obs_r_sel_any;
  wire obs_r_direct_offer = r_direct_offer;
  wire obs_r_direct_pop   = obs_r_direct_offer && r_rsp_ready;

  p_j3_b_match_oh: assert property ($onehot0(obs_b_match));
  p_j3_r_match_oh: assert property ($onehot0(obs_r_match_mask));
  p_j3_r_fb_oh:    assert property ($onehot0(obs_r_fb_mask));
  p_j3_r_fb_key_frontier: assert property (obs_r_fb_is_key_frontier);
  p_j3_r_owed_exact_rows: assert property (
    (!timeout_failed) |-> (r_owed == R_CW'($countones(r_native_unrecv)))
  );
  generate
    if (DIRECT) begin : g_j3_direct_zero_lat
      p_j3_direct_offer_immediate: assert property (
        (obs_r_direct_avail && !FUSED_MERGE && !local_valid && !bhold_valid) |-> r_rsp_valid
      );
      p_j3_direct_uses_native_owner: assert property (
        obs_r_direct_offer |-> obs_r_direct_avail && r_rsp_valid && (out_owner == 2'd0)
      );
      c_j3_direct_bypass_pop: cover property (obs_r_direct_pop);
      c_j3_direct_bypass_stall: cover property (obs_r_direct_offer && !r_rsp_ready);
    end
  endgenerate

  generate
    if (ENV_LEGAL_TARGET) begin : g_j3_legal
      p_j3_r_legal_hit: assert property (
        (sb_r_fire && !timeout_failed) |-> obs_r_match_any
      );
      p_j3_r_owed_exact: assert property (
        (!timeout_failed) |-> (r_owed == sb_r_total)
      );
      p_j3_native_tail_from_ar: assert property (
        (sb_r_fire && !timeout_failed) |->
          r_receive && (r_receive_tail == sb_r_exp_last)
      );
      p_j3_target_bounds: assert property (
        (!timeout_failed && !(REPORT_ONLY && timeout_failed)) |-> (
          (sb_r_total <= up_r_live) && (sb_r_total <= R_CW'(R_SLOTS)) &&
          (sb_aw_total <= (up_w_live + W_CW'(w_head_pending))) && (sb_aw_total <= W_CW'(W_SLOTS)) &&
          (sb_w_total <= (up_w_live + W_CW'(w_head_in))) && (sb_w_total <= W_CW'(W_SLOTS))
        )
      );
    end else begin : g_j3_illegal
      if (!POOLED) begin : g_j3_nonpooled_bad
        // An interleaved, unpacked R beat can be checked after row selection.
        if (ILV && !FUSED_MERGE) begin : g_error_stage
          wire selected_error = r_receive && !timeout_failed &&
              ((r_key[r_receive_row] != obs_r_key) || (nl_axi_rlast != r_receive_tail));
          if (!KEYED_R_PROGRESS) begin : g_row_progress
            p_j3_error_select: assert property (
              (obs_r_bad_rid || obs_r_bad_rlast) |-> selected_error &&
                r_receive_row == obs_r_sel_idx && r_receive_tail == obs_r_exp_tail
            );
          end
          p_j3_selected_error_buffered: assert property (
            selected_error && !obs_r_direct_pop |=> $past(h_push) &&
              ($past(buf_enq) ? (buf1_code == 2'd2 && buf1_row == $past(r_receive_row) &&
                                 buf1_tail == $past(r_receive_tail))
                              : (buf0_code == 2'd2 && buf0_row == $past(r_receive_row) &&
                                 buf0_tail == $past(r_receive_tail)))
          );
          if (DIRECT) begin : g_direct
            p_j3_selected_error_direct: assert property (
              selected_error && obs_r_direct_offer |->
                r_rsp_code == 2'd2 && r_rsp_data == '0 && r_rsp_last == r_receive_tail
            );
          end
        end
        if (DIRECT) begin : g_j3_bad_direct
          c_j3_bad_rid_direct: cover property (obs_r_bad_rid && obs_r_direct_offer);
          c_j3_bad_rlast_direct: cover property (obs_r_bad_rlast && obs_r_direct_offer);
          p_j3_bad_rid_slverr_direct: assert property (
            (obs_r_bad_rid && obs_r_direct_offer) |->
              ((r_rsp_code == 2'd2) && (r_rsp_data == '0) && (r_rsp_last == obs_r_exp_tail))
          );
          p_j3_bad_rlast_slverr_direct: assert property (
            (obs_r_bad_rlast && obs_r_direct_offer) |->
              ((r_rsp_code == 2'd2) && (r_rsp_data == '0) && (r_rsp_last == obs_r_exp_tail))
          );
        end
        p_j3_bad_rid_slverr_buf: assert property (
          (obs_r_bad_rid && !obs_r_direct_pop) |=>
            $past(h_push) && (($past(buf_enq) == 1'b0)
              ? ((buf0_code == 2'd2) && (buf0_row == $past(obs_r_fb_idx)) &&
                 (buf0_tail == $past(obs_r_exp_tail)))
              : ((buf1_code == 2'd2) && (buf1_row == $past(obs_r_fb_idx)) &&
                 (buf1_tail == $past(obs_r_exp_tail))))
        );
        p_j3_bad_rlast_slverr_buf: assert property (
          (obs_r_bad_rlast && !obs_r_direct_pop) |=>
            $past(h_push) && (($past(buf_enq) == 1'b0)
              ? ((buf0_code == 2'd2) && (buf0_row == $past(obs_r_match_idx)) &&
                 (buf0_tail == $past(obs_r_exp_tail)))
              : ((buf1_code == 2'd2) && (buf1_row == $past(obs_r_match_idx)) &&
                 (buf1_tail == $past(obs_r_exp_tail))))
        );
        c_j3_bad_rid_hit:   cover property (obs_r_bad_rid);
        c_j3_bad_rid_buffered: cover property (obs_r_bad_rid && !obs_r_direct_pop);
        c_j3_bad_rlast_buffered: cover property (obs_r_bad_rlast && !obs_r_direct_pop);
        c_j3_bad_rlast_hit: cover property (obs_r_bad_rlast);
      end else begin : g_j3_pooled_unowned
        p_j3_pooled_unowned_drop: assert property (
          (sb_r_fire && !timeout_failed && !obs_r_pool_owned) |=>
            (buf_enq == $past(buf_enq)) && (r_owed == $past(r_owed) + R_CW'($past(sb_ar_fire)))
        );
        c_j3_pooled_unowned_hit: cover property (sb_r_fire && !timeout_failed && !obs_r_pool_owned);
      end
    end
  endgenerate

  p_j3_tail0_live: assert property (buf_tail_p0 |-> r_ord_live[buf0_row]);
  p_j3_tail1_live: assert property (buf_tail_p1 |-> r_ord_live[buf1_row]);
  p_j3_tail_distinct: assert property ((buf_tail_p0 && buf_tail_p1) |-> (buf0_row != buf1_row));
  p_j3_buf_used_bound: assert property (buf_used <= 2'd2);

  // =========================================================================
  // J4: Row Ownership, Free-Only Allocation, and Safe Lifetime Under Stall
  // =========================================================================
  logic j4_r_no_early_free_ok, j4_w_no_early_free_ok;
  logic j4_r_alloc_from_free_ok, j4_w_alloc_from_free_ok;

  always_comb begin
    j4_r_no_early_free_ok = 1'b1;
    j4_r_alloc_from_free_ok = 1'b1;
    for (int unsigned i = 0; i < R_SLOTS; i++) begin
      if ((r_prev_state[i] != ST_FREE) && (r_prev_state[i] != ST_ORDERED) &&
          (r_state[i] == ST_FREE) && !(REPORT_ONLY && prev_timeout_failed))
        j4_r_no_early_free_ok = 1'b0;
      if (r_is_read[i] &&
          ((r_state[i] == ST_NATIVE) || (r_state[i] == ST_LOCAL_MISS) ||
           (r_state[i] == ST_LOCAL_ERR)) &&
          (r_prev_state[i] != r_state[i]) && (r_prev_state[i] != ST_FREE))
        j4_r_alloc_from_free_ok = 1'b0;
    end

    j4_w_no_early_free_ok = 1'b1;
    j4_w_alloc_from_free_ok = 1'b1;
    for (int unsigned i = 0; i < W_SLOTS; i++) begin
      if ((w_prev_state[i] != ST_FREE) && (w_prev_state[i] != ST_ORDERED) &&
          (w_state[i] == ST_FREE) && !(REPORT_ONLY && prev_timeout_failed))
        j4_w_no_early_free_ok = 1'b0;
      if ((w_state[i] == ST_WRITE_WAIT) && (w_prev_state[i] != ST_WRITE_WAIT) &&
          (w_prev_state[i] != ST_FREE))
        j4_w_alloc_from_free_ok = 1'b0;
    end
  end

  p_j4_r_no_early_free:   assert property (!f_init |-> j4_r_no_early_free_ok);
  p_j4_r_alloc_from_free: assert property (!f_init |-> j4_r_alloc_from_free_ok);
  p_j4_w_alloc_from_free: assert property (!f_init |-> j4_w_alloc_from_free_ok);
  generate
    if (SPLIT) begin : g_j4_split_w
      p_j4_w_no_early_free: assert property (!f_init |-> j4_w_no_early_free_ok);
    end
  endgenerate

  // =========================================================================
  // J5: Output Stall-Lock, Framing, and Tracked Beat + Byte Data Check
  // =========================================================================
  p_j5_rrsp_stall_stable: assert property (
    (r_rsp_valid && !r_rsp_ready) |=>
      r_rsp_valid && $stable(r_rsp_id) && $stable(r_rsp_code) &&
      $stable(r_rsp_first) && $stable(r_rsp_last) && $stable(r_rsp_data) &&
      $stable(r_rsp_user) && $stable(r_rsp_cut)
  );
  p_j5_wrsp_stall_stable: assert property (
    (w_rsp_valid && !w_rsp_ready) |=>
      w_rsp_valid && $stable(w_rsp_id) && $stable(w_rsp_code)
  );
  p_j5_local_stall_hold: assert property (
    (r_rsp_valid && !r_rsp_ready && (out_owner == 2'd1)) |=>
      local_valid && $stable(local_row) && $stable(local_left) && $stable(local_first)
  );
  p_j5_owner_stall_hold: assert property (
    (r_rsp_valid && !r_rsp_ready) |=> r_rsp_valid && $stable(out_owner) && $stable(out_row)
  );
  p_j5_rrsp_error_data_zero: assert property (
    (r_rsp_valid && ((r_rsp_code == 2'd1) || (r_rsp_code == 2'd2))) |-> (r_rsp_data == '0)
  );

  // Newly allocated read row index (visible on the cycle immediately after r_req_valid && r_req_ready).
  logic [R_SLOTS-1:0] trk_newly_r;
  logic [R_IW-1:0]    trk_new_idx;
  logic               trk_new_any;
  always_comb begin
    trk_new_any = 1'b0;
    trk_new_idx = '0;
    for (int unsigned i = 0; i < R_SLOTS; i++) begin
      trk_newly_r[i] = r_is_read[i] && (r_state[i] != ST_FREE) && (r_state[i] != ST_ORDERED) &&
                       (r_prev_state[i] == ST_FREE);
      if (trk_newly_r[i] && !trk_new_any) begin
        trk_new_any = 1'b1;
        trk_new_idx = R_IW'(i);
      end
    end
  end

  // External-upstream tracked read transaction with beat-count and byte-exact data check.
  logic [1:0]            trk_st; // 0=idle, 1=armed (row latched next cyc), 2=active, 3=done
  logic [R_IW-1:0]       trk_row;
  logic [ID_W-1:0]       trk_id;
  logic [LEN_W-1:0]      trk_len;
  logic [2:0]            trk_size;
  localparam int unsigned TRK_ADDR_W = LEN_W + BYTE_SEL_W + 1;
  logic [TRK_ADDR_W-1:0] trk_addr_low;
  logic                  trk_wrap;
  logic [R_CW-1:0]       trk_same_id_ahead;
  logic [LEN_W-1:0]      trk_in_beat, trk_out_beat;
  logic [LEN_W-1:0]      trk_beat_i;
  logic [BYTE_SEL_W-1:0] trk_byte_i;
  logic                  trk_byte_cap, trk_byte_ok;
  logic [7:0]            trk_exp_byte;
  logic                  trk_packed, trk_head_cap;
  logic [RUSER_W-1:0]    trk_head_user;

  wire trk_active = (trk_st == 2'd1) || (trk_st == 2'd2);
  wire trk_row_ready = (trk_st == 2'd2) || ((trk_st == 2'd1) && trk_new_any);
  wire [R_IW-1:0] trk_owner = (trk_st == 2'd1) ? trk_new_idx : trk_row;
  wire trk_target_hit = trk_row_ready && r_receive && (r_receive_row == trk_owner);
  // Compute the byte position from the upstream request, including the wrap at its container.
  wire [TRK_ADDR_W-1:0] trk_aligned = (trk_addr_low >> trk_size) << trk_size;
  wire [TRK_ADDR_W-1:0] trk_wrap_mask =
      ((TRK_ADDR_W'(trk_len) + TRK_ADDR_W'(1)) << trk_size) - TRK_ADDR_W'(1);
  wire [TRK_ADDR_W-1:0] trk_distance = TRK_ADDR_W'(trk_beat_i) << trk_size;
  wire [TRK_ADDR_W-1:0] trk_linear = trk_aligned + trk_distance;
  wire [TRK_ADDR_W-1:0] trk_selected_beat = trk_wrap ?
      (trk_aligned & ~trk_wrap_mask) | (trk_linear & trk_wrap_mask) : trk_linear;
  wire [TRK_ADDR_W-1:0] trk_native_offset = trk_wrap ? trk_distance :
      TRK_ADDR_W'(trk_aligned[BYTE_SEL_W-1:0]) + trk_distance;
  wire [LEN_W-1:0] trk_native_word = trk_packed ?
                       LEN_W'(trk_native_offset >> BYTE_SEL_W) : trk_beat_i;
  wire [TRK_ADDR_W-1:0] trk_selected_byte =
      ((trk_selected_beat >> BYTE_SEL_W) << BYTE_SEL_W) + TRK_ADDR_W'(trk_byte_i);
  wire trk_beat_has_byte =
      (trk_selected_byte >= ((trk_beat_i == '0) ? TRK_ADDR_W'(trk_addr_low) : trk_selected_beat)) &&
      (trk_selected_byte < trk_selected_beat + (TRK_ADDR_W'(1) << trk_size));
  wire trk_up_beat_out = trk_active && up_rrsp_hs && (r_rsp_id == trk_id) &&
                         (trk_same_id_ahead == '0) && !(REPORT_ONLY && timeout_failed);
  wire trk_up_tail_older = trk_active && up_rrsp_tl && (r_rsp_id == trk_id) &&
                           (trk_same_id_ahead != '0) && !(REPORT_ONLY && timeout_failed);

  always_ff @(posedge clk or negedge nl_reset_n) begin
    if (!nl_reset_n) begin
      trk_st <= 2'd0;
      trk_row <= '0;
      trk_id <= '0;
      trk_len <= '0;
      trk_size <= '0;
      trk_addr_low <= '0;
      trk_wrap <= 1'b0;
      trk_same_id_ahead <= '0;
      trk_in_beat <= '0;
      trk_out_beat <= '0;
      trk_beat_i <= '0;
      trk_byte_i <= '0;
      trk_byte_cap <= 1'b0;
      trk_byte_ok <= 1'b0;
      trk_exp_byte <= 8'd0;
      trk_packed <= 1'b0;
      trk_head_cap <= 1'b0;
      trk_head_user <= '0;
    end else if (trk_st == 2'd0 && trk_pick && up_r_fire && !(REPORT_ONLY && timeout_failed)) begin
      trk_st <= 2'd1;
      trk_id <= r_req_id;
      trk_len <= r_req_len;
      trk_size <= r_req_size;
      trk_addr_low <= r_req_addr_low;
      trk_wrap <= (r_req_burst == 2'd2);
      trk_same_id_ahead <= ext_id_live[r_req_id] - R_CW'(up_rrsp_tl && (r_rsp_id == r_req_id));
      trk_in_beat <= '0;
      trk_out_beat <= '0;
      trk_beat_i <= trk_beat_sel;
      trk_byte_i <= trk_byte_sel;
      trk_byte_cap <= 1'b0;
      trk_byte_ok <= 1'b0;
      trk_exp_byte <= 8'd0;
    end else if (trk_active) begin
      if (trk_st == 2'd1 && trk_new_any) begin
        trk_row <= trk_new_idx;
        trk_st <= (trk_up_beat_out && r_rsp_last) ? 2'd3 : 2'd2;
      end else if (trk_up_beat_out && r_rsp_last) begin
        trk_st <= 2'd3;
      end
      if (trk_up_tail_older)
        trk_same_id_ahead <= trk_same_id_ahead - R_CW'(1);
      if (trk_up_beat_out && !r_rsp_last)
        trk_out_beat <= trk_out_beat + LEN_W'(1);
      if (trk_row_ready && sb_ar_fire && !timeout_failed && (ar_row == trk_owner))
        trk_packed <= FUSED_MERGE && (nl_axi_arsize > trk_size);
      if (trk_target_hit) begin
        if (trk_in_beat == '0) begin
          trk_head_cap <= 1'b1;
          trk_head_user <= nl_axi_ruser;
        end
        if (trk_in_beat == trk_native_word) begin
          trk_byte_cap <= 1'b1;
          trk_byte_ok  <= (nl_axi_rresp == 2'd0) && !obs_r_bad_rid && !obs_r_bad_rlast;
          trk_exp_byte <= nl_axi_rdata[trk_byte_i * 8 +: 8];
        end
        trk_in_beat <= trk_in_beat + LEN_W'(1);
      end
    end
  end

  wire trk_direct_same_cycle_byte =
      obs_r_direct_offer && trk_target_hit && (trk_in_beat == trk_native_word) &&
      (nl_axi_rresp == 2'd0) && !obs_r_bad_rid && !obs_r_bad_rlast;

  p_j5_tracked_row_live: assert property (
    (trk_st == 2'd2 && !(REPORT_ONLY && timeout_failed)) |->
      (r_is_read[trk_row] && (r_state[trk_row] != ST_FREE) && (r_state[trk_row] != ST_ORDERED))
  );
  p_j5_tracked_framing: assert property (
    trk_up_beat_out |->
      ((r_rsp_first == (trk_out_beat == '0)) && (r_rsp_last == (trk_out_beat == trk_len)))
  );
  p_j5_tracked_byte_ref: assert property (
    (trk_up_beat_out && (trk_out_beat == trk_beat_i) &&
     (!FUSED_MERGE || trk_beat_has_byte) &&
     ((trk_byte_cap && trk_byte_ok) || trk_direct_same_cycle_byte)) |->
      ((r_rsp_code == 2'd0) &&
       (r_rsp_data[trk_byte_i * 8 +: 8] ==
        (trk_direct_same_cycle_byte ? nl_axi_rdata[trk_byte_i * 8 +: 8] : trk_exp_byte)))
  );
  p_j5_tracked_user: assert property (
    (trk_up_beat_out && (out_owner == 2'd0) &&
     (trk_head_cap || (obs_r_direct_offer && trk_target_hit && (trk_in_beat == '0)))) |->
      (r_rsp_user == (trk_head_cap ? trk_head_user : nl_axi_ruser))
  );
  if (CHECK_LONG_READ) begin : g_long_read
    c_j5_longest_tail: cover property (
      trk_up_beat_out && r_rsp_last && (&trk_len) && trk_out_beat == trk_len
    );
  end
  c_j5_tracked_complete: cover property (trk_st == 2'd3);
  c_j5_tracked_byte_hit: cover property (trk_up_beat_out && (trk_out_beat == trk_beat_i) &&
                                        (!FUSED_MERGE || trk_beat_has_byte) &&
                                        trk_byte_cap && trk_byte_ok);
  generate
    if (FUSED_MERGE) begin : g_j5_narrow
      c_j5_packed_subbyte: cover property (
        trk_up_beat_out && (trk_out_beat == trk_beat_i) && trk_packed &&
        (trk_beat_i != '0) && trk_beat_has_byte && trk_byte_cap && trk_byte_ok
      );
      if (WRAP_READS) begin : g_wrap
        c_j5_wrap_subbyte_after_turn: cover property (
          trk_up_beat_out && trk_wrap && trk_packed && (trk_out_beat == trk_beat_i) &&
          (trk_selected_beat < trk_aligned) && trk_beat_has_byte && trk_byte_cap && trk_byte_ok
        );
      end
      c_j5_packed_later_word: cover property (
        trk_up_beat_out && trk_packed && trk_out_beat == trk_beat_i &&
        trk_native_word != '0 && trk_beat_has_byte && trk_byte_cap && trk_byte_ok
      );
    end
  endgenerate

  // =========================================================================
  // J6: Independent External Source-ID -> Output FIFO, Global Order & ar_blocked
  // =========================================================================
  // Observe A and B at request handshakes, then attach each to its allocated row.
  // Only the observed response owner can advance that transaction.
  logic [1:0]      ef_st; // 0=idle, 1=have A, 2=have A & B, 3=A done
  logic [ID_W-1:0] ef_id;
  logic [R_CW-1:0] ef_a_ahead, ef_b_ahead;
  logic [R_IW-1:0] ef_row_a, ef_row_b;
  logic            ef_bind_a, ef_bind_b;

  wire ef_id_tail = up_rrsp_tl && (r_rsp_id == ef_id) && !(REPORT_ONLY && timeout_failed);
  wire [R_IW-1:0] ef_a_owner = ef_bind_a ? trk_new_idx : ef_row_a;
  wire [R_IW-1:0] ef_b_owner = ef_bind_b ? trk_new_idx : ef_row_b;

  always_ff @(posedge clk or negedge nl_reset_n) begin
    if (!nl_reset_n) begin
      ef_st <= 2'd0;
      ef_id <= '0;
      ef_a_ahead <= '0;
      ef_b_ahead <= '0;
      ef_row_a <= '0;
      ef_row_b <= '0;
      ef_bind_a <= 1'b0;
      ef_bind_b <= 1'b0;
    end else if (!(REPORT_ONLY && timeout_failed)) begin
      ef_bind_a <= 1'b0;
      ef_bind_b <= 1'b0;
      if (ef_bind_a)
        ef_row_a <= trk_new_idx;
      if (ef_bind_b)
        ef_row_b <= trk_new_idx;
      if (ef_st == 2'd0 && fifo_pick_a && up_r_fire) begin
        ef_st <= 2'd1;
        ef_bind_a <= 1'b1;
        ef_id <= r_req_id;
        ef_a_ahead <= ext_id_live[r_req_id] - R_CW'(up_rrsp_tl && (r_rsp_id == r_req_id));
      end else if (ef_st == 2'd1) begin
        if (ef_id_tail && (ef_a_ahead == '0)) begin
          ef_st <= 2'd3;
        end else begin
          if (ef_id_tail)
            ef_a_ahead <= ef_a_ahead - R_CW'(1);
          if (fifo_pick_b && up_r_fire && (r_req_id == ef_id)) begin
            ef_st <= 2'd2;
            ef_bind_b <= 1'b1;
            ef_b_ahead <= ext_id_live[ef_id] - R_CW'(ef_id_tail);
          end
        end
      end else if (ef_st == 2'd2) begin
        if (ef_id_tail && (ef_a_ahead == '0)) begin
          ef_st <= 2'd3;
        end else if (ef_id_tail) begin
          ef_a_ahead <= ef_a_ahead - R_CW'(1);
          ef_b_ahead <= ef_b_ahead - R_CW'(1);
        end
      end
    end
  end

  p_j6_ext_same_id_fifo: assert property (
    (ef_st == 2'd2 && !(REPORT_ONLY && timeout_failed)) |-> (ef_a_ahead < ef_b_ahead)
  );
  p_j6_pair_allocation: assert property (
    ((ef_bind_a || ef_bind_b) && !(REPORT_ONLY && timeout_failed)) |-> $onehot(trk_newly_r)
  );
  p_j6_pair_response_identity: assert property (
    (((ef_st == 2'd1) || (ef_st == 2'd2)) && !(REPORT_ONLY && timeout_failed) &&
     r_rsp_valid) |->
      (((r_rsp_id == ef_id) && (ef_a_ahead == '0)) == (out_row == ef_a_owner))
  );
  p_j6_pair_young_waits: assert property (
    ((ef_st == 2'd2) && !(REPORT_ONLY && timeout_failed) && r_rsp_valid) |->
      (out_row != ef_b_owner)
  );
  p_j6_ar_key_identity: assert property (
    (sb_ar_fire && !timeout_failed) |->
      (r_key[ar_row] == ar_id) && (!POOLED || (r_id_pool_cnt[nl_axi_arid] == '0) ||
                                 (r_id_pool_key[nl_axi_arid] == ar_id))
  );
  c_j6_ext_same_id_pair: cover property (ef_st == 2'd2);

  // Global arrival order pair (any IDs A older than B): preserves global rank order across
  // arbitrary completions, local responses, and timeout expiry.
  logic [1:0]      gf_st; // 0=idle, 1=have A, 2=have A & B, 3=A done
  logic [R_IW-1:0] gf_row_a, gf_row_b;

  always_ff @(posedge clk or negedge nl_reset_n) begin
    if (!nl_reset_n) begin
      gf_st <= 2'd0;
      gf_row_a <= '0;
      gf_row_b <= '0;
    end else if (gf_st == 2'd0 && g_pick_a && trk_new_any) begin
      gf_st <= 2'd1;
      gf_row_a <= trk_new_idx;
    end else if (gf_st == 2'd1) begin
      if (!r_ord_live[gf_row_a])
        gf_st <= 2'd3;
      else if (g_pick_b && trk_new_any && (trk_new_idx != gf_row_a)) begin
        gf_st <= 2'd2;
        gf_row_b <= trk_new_idx;
      end
    end else if (gf_st == 2'd2) begin
      if (!r_ord_live[gf_row_a])
        gf_st <= 2'd3;
    end
  end

  p_j6_global_rank_order: assert property (
    (gf_st == 2'd2 && r_ord_live[gf_row_a] && r_ord_live[gf_row_b]) |->
      (r_ahead[gf_row_a] < r_ahead[gf_row_b])
  );
  // Once timeout_failed is active, if both A and B are live and B is not already buffered in H
  // or active locally, B cannot retire before A.
  generate
    if ((TIMEOUT_CYCLES > 0) && !REPORT_ONLY) begin : g_j6_timeout_fifo
      p_j6_timeout_global_fifo: assert property (
        (gf_st == 2'd2 && timeout_failed && r_ord_live[gf_row_a] && r_ord_live[gf_row_b] &&
         !(buf_tail_p0 && (buf0_row == gf_row_b)) && !(buf_tail_p1 && (buf1_row == gf_row_b)) &&
         !(local_valid && (local_row == gf_row_b))) |=> (!r_ord_live[gf_row_a] || r_ord_live[gf_row_b])
      );
    end
  endgenerate
  c_j6_global_pair: cover property (gf_st == 2'd2);

  // Validate the order-queue translation against logical arrays in age order.
  // Independent stable filters remove each completed row and then append new rows.
  generate
    if (CHECK_ORDER_STEP) begin : g_j6_order_step
      logic [R_SLOTS-1:0][R_IW-1:0] next_r_row;
      logic [R_SLOTS-1:0][1:0] next_r_tag;
      logic [W_SLOTS-1:0][W_IW-1:0] next_w_row;
      logic [W_SLOTS-1:0][1:0] next_w_tag;
      logic [W_SLOTS-1:0][KEY_W-1:0] next_w_key;
      int unsigned nr, nw;
      logic [KEY_W-1:0] retired_key;
      logic promoted, same_key;

      always_comb begin
        next_r_row = '0;
        next_r_tag = '0;
        next_w_row = '0;
        next_w_tag = '0;
        next_w_key = '0;
        promoted = 1'b0;
        same_key = 1'b0;
        retired_key = '0;
        nr = 0;
        nw = 0;
        for (int i = 0; i < W_SLOTS; i++)
          if ((i < w_ord_count) && (w_order_row[i] == w_ord_retire_row))
            retired_key = w_order_key[i];
        for (int i = 0; i < R_SLOTS; i++) begin
          if ((i < r_live_count) && !(r_pop_evt && (r_order_row[i] == r_ord_retire_row))) begin
            next_r_row[nr] = r_order_row[i];
            next_r_tag[nr] = r_order_tag[i];
            if (r_ord_local_load && (r_order_row[i] == r_ord_local_row))
              next_r_tag[nr] = 2'd3;
            if (h_push && r_receive_tail && (r_order_row[i] == r_receive_row))
              next_r_tag[nr] = 2'd1;
            nr++;
          end
        end
        if (r_accept_evt && (nr < R_SLOTS)) begin
          next_r_row[nr] = r_ord_admit_row;
          next_r_tag[nr] = r_ord_admit_is_local ? 2'd2 : 2'd0;
          nr++;
        end
        for (int i = 0; i < W_SLOTS; i++) begin
          if ((i < w_ord_count) && !(w_ord_retire && (w_order_row[i] == w_ord_retire_row))) begin
            next_w_row[nw] = w_order_row[i];
            next_w_tag[nw] = w_order_tag[i];
            next_w_key[nw] = w_order_key[i];
            if (w_ord_retire && !promoted && (w_order_key[i] == retired_key)) begin
              next_w_tag[nw][1] = 1'b1;
              promoted = 1'b1;
            end
            same_key = same_key || (w_order_key[i] == w_ord_admit_key);
            nw++;
          end
        end
        if (w_push_evt && (nw < W_SLOTS)) begin
          next_w_row[nw] = w_ord_admit_row;
          next_w_tag[nw] = {!same_key, w_ord_admit_is_local};
          next_w_key[nw] = w_ord_admit_key;
          nw++;
        end
      end

      p_j6_order_counts: assert property (
        1'b1 |=> (r_live_count == R_CW'($past(nr))) && (w_ord_count == W_CW'($past(nw)))
      );
      p_j6_retire_from_output: assert property (
        (!REPORT_ONLY || !timeout_failed) |->
          (r_pop_evt == up_rrsp_tl) && (!up_rrsp_tl || (r_ord_retire_row == out_row))
      );
      for (genvar i = 0; i < R_SLOTS; i++) begin : g_r_queue
        p_j6_r_queue_step: assert property (
          (i < nr) |=> (r_order_row[i] == $past(next_r_row[i])) &&
                      (r_order_tag[i] == $past(next_r_tag[i]))
        );
      end
      for (genvar i = 0; i < W_SLOTS; i++) begin : g_w_queue
        p_j6_w_queue_step: assert property (
          (i < nw) |=> (w_order_row[i] == $past(next_w_row[i])) &&
                      (w_order_tag[i] == $past(next_w_tag[i])) &&
                      (w_order_key[i] == $past(next_w_key[i]))
        );
      end
      if (R_SLOTS >= 3) begin : g_overlap
        c_j6_simultaneous_order_events: cover property (
          up_rrsp_tl && h_push && r_receive_tail && r_accept_evt && w_ord_retire
        );
      end else begin : g_overlap
        c_j6_retire_and_receive: cover property (up_rrsp_tl && h_push && r_receive_tail);
      end
      c_j6_w_retire_and_append: cover property (
        w_ord_retire && w_push_evt
      );
    end
  endgenerate

  // Older local read of same key (or any key when !ILV) blocks AR emission.
  logic ar_has_older_local;
  always_comb begin
    ar_has_older_local = 1'b0;
    for (int unsigned i = 0; i < R_SLOTS; i++) begin
      if (r_local_wait[i] && (!ILV || (r_key[i] == ar_id)) && (r_ahead[i] < r_ahead[ar_row]))
        ar_has_older_local = 1'b1;
    end
  end
  p_j6_ar_blocked_by_local: assert property (
    (ar_pending && !timeout_failed && ar_has_older_local) |-> !nl_axi_arvalid
  );

  // =========================================================================
  // J7: Target Tail Sets Turn, Local Tail Clears Turn, Bounded Continuous Service
  // =========================================================================
  wire j7_local_finished_prev =
      !f_init && prev_local_valid &&
      ((r_state[prev_local_row] == ST_ORDERED) ||
       (REPORT_ONLY && prev_timeout_failed && (r_state[prev_local_row] == ST_FREE)));
  wire j7_native_tail_prev =
      !f_init && $past(up_rrsp_tl) && !j7_local_finished_prev;

  p_j7_target_tail_sets_turn: assert property (
    (j7_native_tail_prev && !(REPORT_ONLY && prev_timeout_failed)) |-> (local_turn == 1'b1)
  );
  p_j7_local_done_clears_turn: assert property (
    (j7_local_finished_prev && !(REPORT_ONLY && prev_timeout_failed)) |-> (local_turn == 1'b0)
  );

  // Bounded continuous service upper bound: while both local_valid and buffered native words
  // remain continuously ready, neither class can complete two consecutive tails without yielding.
  logic [1:0] j7_consec_native, j7_consec_local;
  always_ff @(posedge clk or negedge nl_reset_n) begin
    if (!nl_reset_n) begin
      j7_consec_native <= 2'd0;
      j7_consec_local  <= 2'd0;
    end else begin
      if (!local_valid || j7_local_finished_prev)
        j7_consec_native <= 2'd0;
      else if (j7_native_tail_prev && prev_local_valid && (j7_consec_native < 2'd3))
        j7_consec_native <= j7_consec_native + 2'd1;

      if ((buf_used == 2'd0) || j7_native_tail_prev)
        j7_consec_local <= 2'd0;
      else if (j7_local_finished_prev && ($past(buf_used) != 2'd0) && (j7_consec_local < 2'd3))
        j7_consec_local <= j7_consec_local + 2'd1;
    end
  end

  p_j7_bounded_native_service: assert property (
    !(REPORT_ONLY && timeout_failed) |-> (j7_consec_native <= 2'd2)
  );
  p_j7_bounded_local_service: assert property (
    !(REPORT_ONLY && timeout_failed) |-> (j7_consec_local <= 2'd1)
  );
  c_j7_local_and_native: cover property (local_valid && (buf_used != 2'd0));

  // =========================================================================
  // J8: Structural Progress and Deadlock Freedom Under Fair Target/Sinks
  // =========================================================================
  // Delayed release returns the selected row on the following edge.
  p_j8_read_release_clears: assert property (
    read_release |=> (r_state[$past(read_release_row)] == ST_FREE)
  );
  generate
    if (!SHARE_RESP) begin : g_j8_direct_offers
      p_j8_local_active_offers: assert property (
        (local_valid && !(REPORT_ONLY && timeout_failed) && !burst_held &&
         (!out_stalled || (out_owner == 2'd1)) &&
         (!ILV || DIRECT || !local_first)) |-> r_rsp_valid
      );
      if (!ILV) begin : g_j8_non_ilv_h
        p_j8_h_word_offers: assert property (
          (buf_used != 2'd0) |-> r_rsp_valid
        );
      end
    end
  endgenerate

  generate
    if (CHECK_LIVENESS) begin : g_j8_liveness
      a_j8_fair_wrsp: assume property (w_rsp_valid |-> s_eventually w_rsp_ready);
      a_j8_fair_rrsp: assume property (r_rsp_valid |-> s_eventually r_rsp_ready);
      a_j8_fair_ar: assume property (nl_axi_arvalid |-> s_eventually nl_axi_arready);
      a_j8_fair_aw: assume property (nl_axi_awvalid |-> s_eventually nl_axi_awready);
      a_j8_fair_w: assume property (nl_axi_wvalid |-> s_eventually nl_axi_wready);
      for (genvar p = 0; p < N_PHYS; p++) begin : g_j8_physical_id
        a_j8_fair_target_r: assume property (
          (!timeout_failed && (sb_r_cnt[p] != '0)) |->
            s_eventually (timeout_failed || (nl_axi_rvalid && (nl_axi_rid == PHYS_ID_W'(p))))
        );
      end
      if (ENV_LEGAL_B) begin : g_j8_target_b
        for (genvar p = 0; p < N_PHYS; p++) begin : g_id
          a_j8_fair_target_b: assume property (
            (!timeout_failed && (sb_completed_w[p] != '0)) |->
              s_eventually (timeout_failed || (nl_axi_bvalid && nl_axi_bid == PHYS_ID_W'(p)))
          );
        end
      end
      // A running native burst may hold the shared output while its next word is in flight.
      if (DIRECT || !ILV) begin : g_held_burst
        p_j8_held_burst_releases: assert property (burst_held |-> s_eventually !burst_held);
        c_j8_held_burst_releases: cover property (burst_held ##1 !burst_held);
      end
      if (MULTI_WRITE) begin : g_j8_multi_write
        // Track a selected packet by its position in the ordered target W stream. A WLAST
        // belonging to an older packet cannot satisfy the selected packet's obligation.
        logic [W_CW:0] packets_to_send, older_packets;
        logic watched;
        wire select_write = up_w_fire && !w_req_last && trk_pick && !watched;
        wire watched_last = watched && sb_w_last && (older_packets == '0);
        always_ff @(posedge clk or negedge nl_reset_n) begin
          if (!nl_reset_n) begin
            packets_to_send <= '0;
            older_packets <= '0;
            watched <= 1'b0;
          end else begin
            packets_to_send <= packets_to_send + (W_CW+1)'(up_w_fire) - (W_CW+1)'(sb_w_last);
            if (select_write) begin
              watched <= 1'b1;
              older_packets <= packets_to_send - (W_CW+1)'(sb_w_last);
            end else if (watched && sb_w_last) begin
              if (watched_last)
                watched <= 1'b0;
              else
                older_packets <= older_packets - 1'b1;
            end
          end
        end
        p_j8_write_reaches_last: assert property (
          select_write |-> s_eventually watched_last
        );
        c_j8_write_reaches_last: cover property (
          select_write ##[2:$] watched_last
        );
      end
      if (SPLIT) begin : g_j8_split
        p_j8_split_r_progress: assert property (
          (read_pool_count == R_CW'(R_SLOTS)) |-> s_eventually read_release
        );
        p_j8_split_w_progress: assert property (
          (write_pool_count == W_CW'(W_SLOTS)) |-> s_eventually write_release
        );
      end else begin : g_j8_shared
        p_j8_shared_progress: assert property (
          (pool_count == P_CW'(K)) |-> s_eventually (read_release || write_release)
        );
      end
    end
  endgenerate
  c_j8_full_h_and_local: cover property ((buf_used == 2'd2) && local_valid && bhold_valid);

  // =========================================================================
  // J9: Pooled Physical ID Table Invariants (active even when !ENV_LEGAL_TARGET)
  // =========================================================================
  generate
    if (POOLED) begin : g_j9_pooled
      for (genvar id = 0; id < R_POOL_SLOTS; id++) begin : g_read_id
        wire issued = sb_ar_fire && (nl_axi_arid == PHYS_ID_W'(id));
        wire finished = sb_r_fin && (nl_axi_rid == PHYS_ID_W'(id));
        p_j9_read_port_step: assert property (
          !timeout_failed |=> r_id_pool_cnt[id] ==
            $past(r_id_pool_cnt[id] + R_CW'(issued) - R_CW'(finished))
        );
        p_j9_read_count_from_ports: assert property (
          !timeout_failed |-> r_id_pool_cnt[id] == sb_r_cnt[id]
        );
        c_j9_read_id_retires: cover property (!timeout_failed && finished);
      end
      for (genvar id = 0; id < W_POOL_SLOTS; id++) begin : g_write_id
        p_j9_write_count_from_ports: assert property (
          !timeout_failed |-> w_id_pool_cnt[id] ==
            sb_aw_cnt[id] + W_CW'(b_parked && (b_parked_phys == PHYS_ID_W'(id)))
        );
      end
      logic [W_CW-1:0] j9_w_pool_total_exp;
      always_ff @(posedge clk or negedge nl_reset_n) begin
        if (!nl_reset_n)
          j9_w_pool_total_exp <= '0;
        else if (!timeout_failed)
          j9_w_pool_total_exp <= j9_w_pool_total_exp + W_CW'(sb_aw_fire) - W_CW'(w_b_fire_evt);
      end

      logic j9_r_ok, j9_w_ok;
      logic [R_CW-1:0] j9_r_sum;
      logic [W_CW-1:0] j9_w_sum;
      always_comb begin
        j9_r_ok = 1'b1;
        j9_r_sum = '0;
        for (int unsigned i = 0; i < R_POOL_SLOTS; i++) begin
          logic [R_CW-1:0] r_rows_on_slot;
          r_rows_on_slot = '0;
          j9_r_sum = j9_r_sum + r_id_pool_cnt[i];
          for (int unsigned r = 0; r < R_SLOTS; r++) begin
            if (r_native_unrecv[r] && (r_key[r] == r_id_pool_key[i]))
              r_rows_on_slot = r_rows_on_slot + R_CW'(1);
          end
          if (r_id_pool_cnt[i] > R_CW'(R_SLOTS))
            j9_r_ok = 1'b0;
          if (!timeout_failed && (r_id_pool_cnt[i] != '0) && (r_id_pool_cnt[i] != r_rows_on_slot))
            j9_r_ok = 1'b0;
          if (!timeout_failed && (r_id_pool_cnt[i] != sb_r_cnt[i]))
            j9_r_ok = 1'b0;
          if (!f_init && (r_pool_prev_cnt[i] > R_CW'(1)) && (r_id_pool_key[i] != r_pool_prev_key[i]))
            j9_r_ok = 1'b0;
          for (int unsigned j = i + 1; j < R_POOL_SLOTS; j++) begin
            if ((r_id_pool_cnt[i] != '0) && (r_id_pool_cnt[j] != '0) &&
                (r_id_pool_key[i] == r_id_pool_key[j]))
              j9_r_ok = 1'b0;
          end
        end
        if (!timeout_failed && (j9_r_sum != r_owed))
          j9_r_ok = 1'b0;

        j9_w_ok = 1'b1;
        j9_w_sum = '0;
        for (int unsigned i = 0; i < W_POOL_SLOTS; i++) begin
          j9_w_sum = j9_w_sum + w_id_pool_cnt[i];
          if (w_id_pool_cnt[i] > W_CW'(W_SLOTS))
            j9_w_ok = 1'b0;
          if (!timeout_failed && (w_id_pool_cnt[i] != sb_aw_cnt[i] +
              W_CW'(b_parked && (b_parked_phys == PHYS_ID_W'(i)))))
            j9_w_ok = 1'b0;
          if (!f_init && (w_pool_prev_cnt[i] > W_CW'(1)) && (w_id_pool_key[i] != w_pool_prev_key[i]))
            j9_w_ok = 1'b0;
          for (int unsigned j = i + 1; j < W_POOL_SLOTS; j++) begin
            if ((w_id_pool_cnt[i] != '0) && (w_id_pool_cnt[j] != '0) &&
                (w_id_pool_key[i] == w_id_pool_key[j]))
              j9_w_ok = 1'b0;
          end
        end
        if (!timeout_failed && (j9_w_sum != j9_w_pool_total_exp))
          j9_w_ok = 1'b0;
      end
      p_j9_r_pool_invariants: assert property (j9_r_ok);
      p_j9_w_pool_invariants: assert property (j9_w_ok);
      p_j9_ar_id_stable: assert property (
        (nl_axi_arvalid && !nl_axi_arready) |=> (nl_axi_arvalid && $stable(nl_axi_arid))
      );
      p_j9_aw_id_stable: assert property (
        (nl_axi_awvalid && !nl_axi_awready) |=> (nl_axi_awvalid && $stable(nl_axi_awid))
      );
    end
  endgenerate

  // =========================================================================
  // J10: Reset Cleanness (non-vacuous via post-reset f_init indicator)
  // =========================================================================
  p_j10_reset_state: assert property (
    f_init |-> (
      (SPLIT ? ((read_pool_count == '0) && (write_pool_count == '0) && !read_pool_full && !write_pool_full)
             : ((pool_count == '0) && !pool_full && !pool_nearly_full)) &&
      (r_live_count == '0) && (r_owned == '0) && (w_owned == '0) &&
      !ar_pending && !ar_blocked && (buf_used == 2'd0) && (r_owed == '0) &&
      !local_valid && !local_load_req && !local_turn &&
      !out_stalled && !w_busy && !bhold_valid && !b_parked && !timeout_failed
    )
  );

  // =========================================================================
  // J11: Ahead Bit-Width Non-Overflow and Non-Underflow
  // =========================================================================
  logic j11_r_uf_ok, j11_w_uf_ok;
  always_comb begin
    j11_r_uf_ok = 1'b1;
    for (int unsigned i = 0; i < R_SLOTS; i++) begin
      if (r_prev_ord_live[i] && (r_prev_ahead[i] == '0) && r_ord_live[i] && (r_ahead[i] != '0))
        j11_r_uf_ok = 1'b0;
    end
    j11_w_uf_ok = 1'b1;
    for (int unsigned i = 0; i < W_SLOTS; i++) begin
      if (w_prev_armed[i] && (w_prev_ahead[i] == '0) && w_armed[i] && (w_ahead[i] != '0))
        j11_w_uf_ok = 1'b0;
    end
  end

  p_j11_r_no_overflow:  assert property (r_accept_evt |-> (r_ord_total < R_CW'(R_SLOTS)));
  p_j11_r_no_underflow: assert property (!f_init |-> j11_r_uf_ok);
  p_j11_w_no_underflow: assert property (!f_init |-> j11_w_uf_ok);

  // =========================================================================
  // J12: Complete Timeout Watchdog (5 Channels, Unowned Pooled Timing,
  //      Held AR Freeze, and Buffered H Data Preservation)
  // =========================================================================
  generate
    if (TIMEOUT_CYCLES > 0) begin : g_j12_timeout
      logic [4:0][WD_W-1:0] elapsed;

      logic j12_any_local_b;
      always_comb begin
        j12_any_local_b = 1'b0;
        for (int unsigned i = 0; i < W_SLOTS; i++) begin
          if (!w_is_read[i] &&
              ((w_state[i] == ST_LOCAL_MISS) || (w_state[i] == ST_LOCAL_ERR)) &&
              (w_ahead[i] == '0))
            j12_any_local_b = 1'b1;
        end
      end

      wire j12_b_owned    = obs_b_pool_owned;
      wire j12_r_owned    = obs_r_pool_owned;
      wire j12_aw_wait    = !timeout_failed && nl_axi_awvalid && !nl_axi_awready;
      wire j12_w_wait     = !timeout_failed && nl_axi_wvalid  && !nl_axi_wready;
      wire j12_ar_wait    = !timeout_failed && nl_axi_arvalid && !nl_axi_arready;
      wire j12_bhold_room = !bhold_valid || (w_rsp_valid && w_rsp_ready);
      wire j12_b_wait     = !timeout_failed && timeout_b_owed && j12_bhold_room &&
                            !j12_any_local_b && !w_b_fire_evt;
      wire j12_r_wait     = !timeout_failed && (r_owed != '0) && nl_axi_rready &&
                            !(nl_axi_rvalid && j12_r_owned);
      wire j12_rsp_blk    = (!timeout_failed && timeout_b_owed && nl_axi_bvalid && j12_b_owned && !nl_axi_bready) ||
                            (!timeout_failed && (r_owed != '0) && nl_axi_rvalid && j12_r_owned && !nl_axi_rready);

      wire [4:0] j12_wait = {j12_r_wait, j12_b_wait, j12_ar_wait, j12_w_wait, j12_aw_wait} &
                             {5{!j12_rsp_blk}};
      wire [4:0] j12_expire;
      wire [4:0] j12_counted_expire;
      // AW and WLAST complete in the same write order, but either channel can lead.
      // A B accepted into parking is still owed to the completion arbiter.
      if (ENV_LEGAL_B) begin : g_b_ledger
        wire b_owed_from_ports = (sb_aw_total != '0 && sb_w_total != '0) || b_parked;
        p_j12_b_owed_has_port_debt: assert property (
          !timeout_failed && timeout_b_owed |-> b_owed_from_ports
        );
        // A local completion can block a later native B with the same ID.
        if (NATIVE_WRITES) begin : g_native_writes
          logic port_b_hold, port_b_park;
          wire port_b_pending = port_b_park || sb_b_fire;
          wire port_b_room = !port_b_hold || up_wrsp_hs;
          always_ff @(posedge clk or negedge nl_reset_n) begin
            if (!nl_reset_n) begin
              port_b_hold <= 1'b0;
              port_b_park <= 1'b0;
            end else if (!timeout_failed) begin
              port_b_hold <= (port_b_pending && port_b_room) || (port_b_hold && !up_wrsp_hs);
              port_b_park <= port_b_pending && !port_b_room;
            end
          end
          p_j12_b_parking_matches_ports: assert property (
            !timeout_failed |-> (bhold_valid == port_b_hold && b_parked == port_b_park)
          );
          p_j12_b_owed_matches_ports: assert property (
            !timeout_failed |-> timeout_b_owed ==
              ((sb_aw_total != '0 && sb_w_total != '0) || port_b_park)
          );
        end
        c_j12_b_owed_without_response: cover property (
          !timeout_failed && b_owed_from_ports && !nl_axi_bvalid
        );
        if (CHECK_MIXED_B) begin : g_mixed_writes
          logic [N_IDS-1:0] eligible;
          for (genvar id = 0; id < N_IDS; id++) begin : g_id
            // Index zero holds the newest request. A pop only changes the age of the head.
            logic [W_SLOTS-1:0] local_fifo;
            logic [W_CW:0] live, pairs, responses;
            wire admit = up_w_fire && w_req_id == ID_W'(id);
            wire visible = w_rsp_valid && w_rsp_id == ID_W'(id);
            wire pop = visible && w_rsp_ready;
            wire [W_IW-1:0] oldest = W_IW'(live - 1'b1);
            wire native_hold = visible && !local_fifo[oldest];
            wire native_pop = native_hold && w_rsp_ready;
            wire pair_in = sb_write_pair && sb_pair_id == PHYS_ID_W'(id);
            wire b_in = sb_b_fire && nl_axi_bid == PHYS_ID_W'(id);
            // The visible response already left the arbiter, even when stalled.
            wire [W_IW-1:0] next_head = oldest - W_IW'(visible);
            wire pending = live > (W_CW+1)'(visible);
            wire paired = pairs > (W_CW+1)'(native_hold);
            assign eligible[id] = pending && !local_fifo[next_head] && paired;
            always_ff @(posedge clk or negedge nl_reset_n) begin
              if (!nl_reset_n) begin
                live <= '0;
                pairs <= '0;
                responses <= '0;
              end else if (!timeout_failed) begin
                if (admit)
                  local_fifo <= (local_fifo << 1) | W_SLOTS'(w_req_error);
                live <= live + (W_CW+1)'(admit) - (W_CW+1)'(pop);
                pairs <= pairs + (W_CW+1)'(pair_in) - (W_CW+1)'(native_pop);
                responses <= responses + (W_CW+1)'(b_in) - (W_CW+1)'(native_pop);
              end
            end
            p_j12_request_fifo_bounds: assert property (
              !timeout_failed |-> live <= W_SLOTS && (!visible || live != '0)
            );
            p_j12_response_origin: assert property (
              !timeout_failed && visible |->
                (local_fifo[oldest] ? (w_rsp_code == 2'd2) : (responses != '0))
            );
            if (W_SLOTS >= 3) begin : g_local_block
              c_j12_local_blocks_paired_native: cover property (
                !timeout_failed && pending && local_fifo[next_head] && paired && !timeout_b_owed
              );
            end else begin : g_small_pool
              p_j12_local_excludes_pair: assert property (
                !timeout_failed && pending && local_fifo[next_head] |-> !paired
              );
              c_j12_local_head: cover property (
                !timeout_failed && pending && local_fifo[next_head]
              );
            end
          end
          p_j12_mixed_b_owed_matches_ports: assert property (
            !timeout_failed |-> timeout_b_owed == (|eligible)
          );
        end
      end
      // An unowned physical RID in a pooled outlet cannot consume any entry in this ledger.
      // Nonpooled illegal RID recovery may retire a different ID, so its fallback uses J3.
      if (POOLED || ENV_LEGAL_TARGET) begin : g_r_ledger
        p_j12_r_owed_matches_ports: assert property (
          !timeout_failed |-> r_owed == sb_r_total
        );
        if (POOLED) begin : g_pool_owner
          p_j12_pooled_id_owner_matches_ports: assert property (
            !timeout_failed |-> j12_r_owned == sb_r_has_id
          );
        end
        if (POOLED && !ENV_LEGAL_TARGET) begin : g_bad_rid
          c_j12_unowned_r_while_owed: cover property (
            !timeout_failed && (sb_r_total != '0) && nl_axi_rvalid && !sb_r_has_id
          );
        end
      end
      for (genvar ch = 0; ch < 5; ch++) begin : g_channel
        always_ff @(posedge clk or negedge nl_reset_n) begin
          if (!nl_reset_n)
            elapsed[ch] <= '0;
          else
            elapsed[ch] <= j12_wait[ch] ? (elapsed[ch] + 1'b1) : '0;
        end
        assign j12_expire[ch] = j12_wait[ch] && (elapsed[ch] == WD_W'(TIMEOUT_CYCLES - 1));
        assign j12_counted_expire[ch] =
            timeout_waiting[ch] && (timeout_count[ch] == WD_W'(TIMEOUT_CYCLES - 1));
        p_j12_counter_step: assert property (
          !f_init |-> timeout_count[ch] ==
            ($past(timeout_waiting[ch]) ? $past(timeout_count[ch]) + WD_W'(1) : '0)
        );
        p_j12_expire_on_count: assert property (j12_counted_expire[ch] |=> timeout_failed);
        p_j12_wait_matches_port: assert property (timeout_waiting[ch] == j12_wait[ch]);
        p_j12_count_exact: assert property (timeout_count[ch] == elapsed[ch]);
        p_j12_channel_must_expire: assert property (j12_expire[ch] |=> timeout_failed);
        c_j12_channel_expiry: cover property (j12_expire[ch] && $onehot(j12_expire));
      end

      p_j12_sticky_failed: assert property (timeout_failed |=> timeout_failed);
      p_j12_no_expiry_without_count: assert property (
        (!timeout_failed && (j12_counted_expire == '0)) |=> !timeout_failed
      );
      p_j12_no_idle_timeout: assert property (
        (!timeout_failed && (r_owed == '0) && !timeout_b_owed &&
         !nl_axi_arvalid && !nl_axi_awvalid && !nl_axi_wvalid) |=> !timeout_failed
      );
      p_j12_five_ch_no_premature_fail: assert property (
        (!timeout_failed && (j12_expire == '0)) |=> !timeout_failed
      );
      p_j12_held_ar_release_and_freeze: assert property (
        (timeout_failed && held_ar && nl_axi_arready) |=> (!held_ar && !nl_axi_arvalid)
      );
      p_j12_ar_frozen_on_fail: assert property (
        (timeout_failed && !nl_axi_arvalid) |=> !nl_axi_arvalid
      );
      p_j12_owed_frozen_on_fail: assert property (
        timeout_failed |=> ($stable(r_owed) && (!POOLED || ($stable(r_id_pool_cnt) && $stable(w_id_pool_cnt))))
      );
      p_j12_preserve_h_on_fail: assert property (
        ($rose(timeout_failed) && ($past(buf_used) != 2'd0)) |->
          ((buf_used != 2'd0) || $past(up_rrsp_hs))
      );
      p_j12_h_occupancy: assert property (
        $rose(timeout_failed) |->
          buf_used == ($past(buf_used) + 2'($past(h_push)) - 2'($past(h_pop)))
      );
      // Only a native pop can retire a buffered word on the expiry edge.
      p_j12_preserve_h0_data: assert property (
        ($rose(timeout_failed) && ($past(buf_used) != 2'd0) &&
         (($past(buf_used) == 2'd2) || ($past(buf_deq) == 1'b0)) &&
         !($past(h_pop) && ($past(buf_deq) == 1'b0))) |->
          ((buf0_data == $past(buf0_data)) && (buf0_code == $past(buf0_code)))
      );
      p_j12_preserve_h1_data: assert property (
        ($rose(timeout_failed) && ($past(buf_used) != 2'd0) &&
         (($past(buf_used) == 2'd2) || ($past(buf_deq) == 1'b1)) &&
         !($past(h_pop) && ($past(buf_deq) == 1'b1))) |->
          ((buf1_data == $past(buf1_data)) && (buf1_code == $past(buf1_code)))
      );
      c_j12_timeout_triggers: cover property ($rose(timeout_failed));
      c_j12_timeout_with_buffered_r: cover property ($rose(timeout_failed) && (buf_used != 2'd0));
      c_j12_held_ar_on_fail: cover property ($rose(timeout_failed) && held_ar);
      if (POOLED && !ENV_LEGAL_TARGET) begin : g_j12_pooled_unowned_wd
        c_j12_unowned_r_no_reset: cover property (
          !timeout_failed && (elapsed[4] >= WD_W'(2)) && nl_axi_rvalid && !j12_r_owned
        );
      end
    end
  endgenerate

endmodule
