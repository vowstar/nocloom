// Engine-neutral IEEE 1800 SystemVerilog assertions for striped address regions.
//
// Bind or instantiate this monitor alongside a generated NocLoom AXI4 striped
// network to check unbounded safety and reachability properties on one symbolic
// AXI ID (`track_id`) and one symbolic read beat index (`track_beat`):
//   1. No emitted cut packet crosses a G-byte stripe boundary.
//   2. Cut packets cover every burst beat in exact AXI4 address order.
//   3. Switching stripe members waits until earlier unanswered packets on the
//      same burst or same AXI ID have completed.
//   4. Each write burst produces one B response with merged error status.
//   5. Read responses preserve exact beat count, RLAST and beat data/resp order.
//   6. Exclusive requests crossing a stripe boundary never reach any member
//      target and return SLVERR.
//   7. Initiator tracker, packetizer group and switch destination decoders
//      agree with each other and with the region member formula.

module stripe_properties #(
  parameter int unsigned ADDR_W          = 32,
  parameter int unsigned DATA_W          = 64,
  parameter int unsigned ID_W            = 4,
  parameter int unsigned LEN_W           = 8,
  parameter int unsigned DEST_W          = 4,
  parameter int unsigned GROUP_W         = 4,
  parameter int unsigned MAX_OUTSTANDING = 4,
  parameter logic [ADDR_W-1:0] REGION_BASE = '0,
  parameter logic [ADDR_W:0]   REGION_SIZE = (({{(ADDR_W){1'b0}}, 1'b1}) << 16),
  parameter int unsigned STRIPE_BYTES    = 64,
  parameter int unsigned MEMBERS         = 4,
  parameter logic [MEMBERS*DEST_W-1:0]  MEMBER_DESTS  = '0,
  parameter logic [MEMBERS*GROUP_W-1:0] MEMBER_GROUPS = '0
) (
  input logic                        clk,
  input logic                        reset_n,

  // Symbolic selectors (held constant by the formal environment after reset).
  input logic [ID_W-1:0]             track_id,
  input logic [LEN_W-1:0]            track_beat,

  // Initiator AXI4 port observations.
  input logic                        i_awvalid,
  input logic                        i_awready,
  input logic [ID_W-1:0]             i_awid,
  input logic [ADDR_W-1:0]           i_awaddr,
  input logic [LEN_W-1:0]            i_awlen,
  input logic [2:0]                  i_awsize,
  input logic [1:0]                  i_awburst,
  input logic                        i_awlock,

  input logic                        i_bvalid,
  input logic                        i_bready,
  input logic [ID_W-1:0]             i_bid,
  input logic [1:0]                  i_bresp,

  input logic                        i_arvalid,
  input logic                        i_arready,
  input logic [ID_W-1:0]             i_arid,
  input logic [ADDR_W-1:0]           i_araddr,
  input logic [LEN_W-1:0]            i_arlen,
  input logic [2:0]                  i_arsize,
  input logic [1:0]                  i_arburst,
  input logic                        i_arlock,

  input logic                        i_rvalid,
  input logic                        i_rready,
  input logic [ID_W-1:0]             i_rid,
  input logic [DATA_W-1:0]           i_rdata,
  input logic [1:0]                  i_rresp,
  input logic                        i_rlast,

  // Packetizer downstream cut-packet observations (before switch routing).
  input logic                        p_wreq_valid,
  input logic                        p_wreq_ready,
  input logic [ID_W-1:0]             p_wreq_id,
  input logic [ADDR_W-1:0]           p_wreq_addr,
  input logic [LEN_W-1:0]            p_wreq_len,
  input logic [2:0]                  p_wreq_size,
  input logic [1:0]                  p_wreq_burst,
  input logic                        p_wreq_first,
  input logic                        p_wreq_last,

  input logic                        p_wrsp_valid,
  input logic                        p_wrsp_ready,
  input logic [ID_W-1:0]             p_wrsp_id,
  input logic [1:0]                  p_wrsp_resp,

  input logic                        p_rreq_valid,
  input logic                        p_rreq_ready,
  input logic [ID_W-1:0]             p_rreq_id,
  input logic [ADDR_W-1:0]           p_rreq_addr,
  input logic [LEN_W-1:0]            p_rreq_len,
  input logic [2:0]                  p_rreq_size,
  input logic [1:0]                  p_rreq_burst,

  input logic                        p_rrsp_valid,
  input logic                        p_rrsp_ready,
  input logic [ID_W-1:0]             p_rrsp_id,
  input logic [DATA_W-1:0]           p_rrsp_data,
  input logic [1:0]                  p_rrsp_resp,
  input logic                        p_rrsp_last,

  // Member target request fire masks and IDs for exclusive zero-leak checks.
  input logic [MEMBERS-1:0]          t_aw_fire,
  input logic [MEMBERS*ID_W-1:0]     t_aw_id,
  input logic [MEMBERS-1:0]          t_ar_fire,
  input logic [MEMBERS*ID_W-1:0]     t_ar_id,

  // Combinational decode taps: initiator tracker, packetizer group and switch.
  input logic                        dec_w_valid,
  input logic [ADDR_W-1:0]           dec_w_addr,
  input logic [DEST_W-1:0]           dec_w_tracker_dest,
  input logic [DEST_W-1:0]           dec_w_switch_dest,
  input logic [GROUP_W-1:0]          dec_w_packetizer_group,

  input logic                        dec_r_valid,
  input logic [ADDR_W-1:0]           dec_r_addr,
  input logic [DEST_W-1:0]           dec_r_tracker_dest,
  input logic [DEST_W-1:0]           dec_r_switch_dest,
  input logic [GROUP_W-1:0]          dec_r_packetizer_group
);

  localparam int unsigned G_BITS      = (STRIPE_BYTES > 1) ? $clog2(STRIPE_BYTES) : 1;
  localparam int unsigned K_BITS      = (MEMBERS > 1) ? $clog2(MEMBERS) : 1;
  localparam int unsigned STRIPE_W    = ADDR_W - G_BITS;
  localparam int unsigned SLOT_W      = (MAX_OUTSTANDING > 1) ? $clog2(MAX_OUTSTANDING) : 1;
  localparam int unsigned SLOT_CNT_W  = $clog2(MAX_OUTSTANDING + 1);
  localparam int unsigned BEAT_W      = LEN_W + 1;
  localparam int unsigned PKT_CNT_W   = LEN_W + 2;
  localparam logic [1:0]  BURST_FIXED = 2'b00;
  localparam logic [1:0]  BURST_INCR  = 2'b01;
  localparam logic [1:0]  BURST_WRAP  = 2'b10;
  localparam logic [1:0]  RESP_SLVERR = 2'b10;
  localparam logic [1:0]  RESP_DECERR = 2'b11;

  function automatic logic in_region(input logic [ADDR_W-1:0] addr);
    logic [ADDR_W:0] ext_addr;
    logic [ADDR_W:0] ext_base;
    logic [ADDR_W:0] ext_end;
    ext_addr = {1'b0, addr};
    ext_base = {1'b0, REGION_BASE};
    ext_end  = ext_base + REGION_SIZE;
    return (ext_addr >= ext_base) && (ext_addr < ext_end);
  endfunction

  function automatic logic [K_BITS-1:0] member_of(input logic [ADDR_W-1:0] addr);
    logic [ADDR_W-1:0] rel;
    rel = addr - REGION_BASE;
    return rel[G_BITS + K_BITS - 1 : G_BITS];
  endfunction

  function automatic logic [STRIPE_W-1:0] stripe_of(input logic [ADDR_W-1:0] addr);
    return addr[ADDR_W-1 : G_BITS];
  endfunction

  // Constant table lookups: a loop over members keeps every part-select offset a constant.
  function automatic logic [DEST_W-1:0] expected_dest(input logic [K_BITS-1:0] mem);
    logic [DEST_W-1:0] r;
    r = '0;
    for (int unsigned m = 0; m < MEMBERS; m++)
      if (int'(mem) == m) r = MEMBER_DESTS[m * DEST_W +: DEST_W];
    return r;
  endfunction

  function automatic logic [GROUP_W-1:0] expected_group(input logic [K_BITS-1:0] mem);
    logic [GROUP_W-1:0] r;
    r = '0;
    for (int unsigned m = 0; m < MEMBERS; m++)
      if (int'(mem) == m) r = MEMBER_GROUPS[m * GROUP_W +: GROUP_W];
    return r;
  endfunction

  function automatic logic [SLOT_W-1:0] wrap_slot(input int unsigned idx);
    int unsigned r;
    r = idx % MAX_OUTSTANDING;
    return r[SLOT_W-1:0];
  endfunction

  function automatic logic crosses_stripe(
    input logic [ADDR_W-1:0] addr,
    input logic [LEN_W-1:0]  len,
    input logic [2:0]        size,
    input logic [1:0]        burst
  );
    logic [ADDR_W:0] beat_bytes;
    logic [ADDR_W:0] aligned_start;
    logic [ADDR_W:0] span_bytes;
    logic [ADDR_W:0] end_byte;
    beat_bytes    = ({{ADDR_W{1'b0}}, 1'b1}) << size;
    aligned_start = {1'b0, addr} & ~(beat_bytes - {{ADDR_W{1'b0}}, 1'b1});
    span_bytes    = ({{(ADDR_W+1-BEAT_W){1'b0}}, ({1'b0, len} + {{LEN_W{1'b0}}, 1'b1})}) << size;
    end_byte      = aligned_start + span_bytes - {{ADDR_W{1'b0}}, 1'b1};
    if (burst == BURST_FIXED) begin
      return 1'b0;
    end else if (burst == BURST_WRAP) begin
      return (span_bytes > {{(ADDR_W+1-32){1'b0}}, STRIPE_BYTES});
    end else if (burst == BURST_INCR) begin
      return (end_byte[ADDR_W:G_BITS] != {1'b0, addr[ADDR_W-1:G_BITS]});
    end else begin
      return 1'b0;
    end
  endfunction

  function automatic logic [ADDR_W-1:0] beat_addr(
    input logic [ADDR_W-1:0] start_addr,
    input logic [BEAT_W-1:0] beat_idx,
    input logic [LEN_W-1:0]  len,
    input logic [2:0]        size,
    input logic [1:0]        burst
  );
    logic [ADDR_W-1:0] beat_bytes;
    logic [ADDR_W-1:0] aligned_start;
    logic [ADDR_W-1:0] wrap_bytes;
    logic [ADDR_W-1:0] wrap_mask;
    logic [ADDR_W-1:0] wrap_base;
    logic [ADDR_W-1:0] offset_bytes;
    if ((burst == BURST_FIXED) || (beat_idx == '0)) begin
      return start_addr;
    end
    beat_bytes    = ({{(ADDR_W-1){1'b0}}, 1'b1}) << size;
    aligned_start = start_addr & ~(beat_bytes - {{(ADDR_W-1){1'b0}}, 1'b1});
    offset_bytes  = ({{(ADDR_W-BEAT_W){1'b0}}, beat_idx}) << size;
    if (burst == BURST_WRAP) begin
      wrap_bytes = ({{(ADDR_W-BEAT_W){1'b0}}, ({1'b0, len} + {{LEN_W{1'b0}}, 1'b1})}) << size;
      wrap_mask  = wrap_bytes - {{(ADDR_W-1){1'b0}}, 1'b1};
      wrap_base  = aligned_start & ~wrap_mask;
      return wrap_base | ((aligned_start + offset_bytes) & wrap_mask);
    end else begin
      return aligned_start + offset_bytes;
    end
  endfunction

  // Handshake qualifiers.
  wire i_aw_fire   = i_awvalid && i_awready;
  wire i_b_fire    = i_bvalid && i_bready;
  wire i_ar_fire   = i_arvalid && i_arready;
  wire i_r_fire    = i_rvalid && i_rready;
  wire p_wreq_fire = p_wreq_valid && p_wreq_ready;
  wire p_wrsp_fire = p_wrsp_valid && p_wrsp_ready;
  wire p_rreq_fire = p_rreq_valid && p_rreq_ready;
  wire p_rrsp_fire = p_rrsp_valid && p_rrsp_ready;

  // Symbolic selectors remain constant after reset.
  property p_stable_selectors;
    @(posedge clk) disable iff (!reset_n)
    $stable(track_id) && $stable(track_beat);
  endproperty
  assume_stable_selectors: assume property (p_stable_selectors);

  // =========================================================================
  // 1. Packetizer active write-packet stripe tracking (any ID).
  // =========================================================================
  logic                w_pkt_active;
  logic                w_pkt_in_region;
  logic [STRIPE_W-1:0] w_pkt_stripe;

  always_ff @(posedge clk) begin
    if (!reset_n) begin
      w_pkt_active    <= 1'b0;
      w_pkt_in_region <= 1'b0;
      w_pkt_stripe    <= '0;
    end else if (p_wreq_fire) begin
      if (p_wreq_first) begin
        w_pkt_active    <= !p_wreq_last;
        w_pkt_in_region <= in_region(p_wreq_addr);
        w_pkt_stripe    <= stripe_of(p_wreq_addr);
      end else if (p_wreq_last) begin
        w_pkt_active <= 1'b0;
      end
    end
  end

  property p_w_pkt_no_cross_head;
    @(posedge clk) disable iff (!reset_n)
    (p_wreq_fire && p_wreq_first && in_region(p_wreq_addr))
      |-> !crosses_stripe(p_wreq_addr, p_wreq_len, p_wreq_size, p_wreq_burst);
  endproperty
  a_w_pkt_no_cross_head: assert property (p_w_pkt_no_cross_head);

  property p_w_pkt_no_cross_beat;
    @(posedge clk) disable iff (!reset_n)
    (p_wreq_fire && !p_wreq_first && w_pkt_in_region)
      |-> (w_pkt_active && (stripe_of(p_wreq_addr) == w_pkt_stripe));
  endproperty
  a_w_pkt_no_cross_beat: assert property (p_w_pkt_no_cross_beat);

  property p_r_pkt_no_cross;
    @(posedge clk) disable iff (!reset_n)
    (p_rreq_fire && in_region(p_rreq_addr))
      |-> !crosses_stripe(p_rreq_addr, p_rreq_len, p_rreq_size, p_rreq_burst);
  endproperty
  a_r_pkt_no_cross: assert property (p_r_pkt_no_cross);

  // =========================================================================
  // 2-4 & 6 (Write): Symbolic `track_id` burst queue, ordering, serialization,
  // merged B response and cross-boundary exclusive zero-leak checks.
  // =========================================================================
  logic [ADDR_W-1:0]    wq_addr       [0:MAX_OUTSTANDING-1];
  logic [LEN_W-1:0]     wq_len        [0:MAX_OUTSTANDING-1];
  logic [2:0]           wq_size       [0:MAX_OUTSTANDING-1];
  logic [1:0]           wq_burst      [0:MAX_OUTSTANDING-1];
  logic                 wq_in_reg     [0:MAX_OUTSTANDING-1];
  logic                 wq_cross_excl [0:MAX_OUTSTANDING-1];
  logic [BEAT_W-1:0]    wq_beats_sent [0:MAX_OUTSTANDING-1];
  logic                 wq_all_sent   [0:MAX_OUTSTANDING-1];
  logic                 wq_rsp_done   [0:MAX_OUTSTANDING-1];
  logic [PKT_CNT_W-1:0] wq_pkts_out   [0:MAX_OUTSTANDING-1];
  logic                 wq_saw_slverr [0:MAX_OUTSTANDING-1];
  logic                 wq_saw_decerr [0:MAX_OUTSTANDING-1];

  logic [SLOT_W-1:0]     wq_enq_ptr;
  logic [SLOT_W-1:0]     wq_deq_ptr;
  logic [SLOT_CNT_W-1:0] wq_count;
  logic [PKT_CNT_W-1:0]  w_id_reg_inflight;
  logic [K_BITS-1:0]     w_id_last_member;

  wire w_aw_trk   = i_aw_fire && (i_awid == track_id);
  wire w_pkt_trk  = p_wreq_fire && (p_wreq_id == track_id);
  wire w_wrsp_trk = p_wrsp_fire && (p_wrsp_id == track_id);
  wire w_b_trk    = i_b_fire && (i_bid == track_id);

  wire [SLOT_W-1:0] wq_enq_next = wrap_slot(int'(wq_enq_ptr) + 1);
  wire [SLOT_W-1:0] wq_deq_next = wrap_slot(int'(wq_deq_ptr) + 1);

  wire w_cur_is_cross_excl =
    i_awlock && in_region(i_awaddr) && crosses_stripe(i_awaddr, i_awlen, i_awsize, i_awburst);

  // Locate the oldest active write slot still emitting packets / awaiting B responses.
  logic              wq_has_pkt_slot;
  logic [SLOT_W-1:0] wq_pkt_idx;
  logic              wq_has_rsp_slot;
  logic [SLOT_W-1:0] wq_rsp_idx;

  always_comb begin
    logic [SLOT_W-1:0] sidx;
    sidx            = '0;
    wq_has_pkt_slot = 1'b0;
    wq_pkt_idx      = wq_deq_ptr;
    wq_has_rsp_slot = 1'b0;
    wq_rsp_idx      = wq_deq_ptr;
    for (int unsigned k = 0; k < MAX_OUTSTANDING; k++) begin
      if (k < int'(wq_count)) begin
        sidx = wrap_slot(int'(wq_deq_ptr) + k);
        if (!wq_has_pkt_slot && !wq_all_sent[sidx]) begin
          wq_has_pkt_slot = 1'b1;
          wq_pkt_idx      = sidx;
        end
        if (!wq_has_rsp_slot && !wq_rsp_done[sidx]) begin
          wq_has_rsp_slot = 1'b1;
          wq_rsp_idx      = sidx;
        end
      end
    end
  end

  logic t_aw_hit_track_id;
  always_comb begin
    t_aw_hit_track_id = 1'b0;
    for (int m = 0; m < MEMBERS; m++) begin
      if (t_aw_fire[m] && (t_aw_id[m * ID_W +: ID_W] == track_id)) begin
        t_aw_hit_track_id = 1'b1;
      end
    end
  end

  wire w_pkt_completes_burst =
    w_pkt_trk && wq_has_pkt_slot &&
    (wq_beats_sent[wq_pkt_idx] == {1'b0, wq_len[wq_pkt_idx]});

  wire w_rsp_finishes_slot =
    w_wrsp_trk && wq_has_rsp_slot &&
    (wq_all_sent[wq_rsp_idx] || (w_pkt_completes_burst && (wq_pkt_idx == wq_rsp_idx))) &&
    (wq_pkts_out[wq_rsp_idx] == {{(PKT_CNT_W-1){1'b0}}, 1'b1}) &&
    !(w_pkt_trk && p_wreq_last && wq_has_pkt_slot && (wq_pkt_idx == wq_rsp_idx));

  always_ff @(posedge clk) begin
    if (!reset_n) begin
      wq_enq_ptr        <= '0;
      wq_deq_ptr        <= '0;
      wq_count          <= '0;
      w_id_reg_inflight <= '0;
      w_id_last_member  <= '0;
      for (int s = 0; s < MAX_OUTSTANDING; s++) begin
        wq_addr[s]       <= '0;
        wq_len[s]        <= '0;
        wq_size[s]       <= '0;
        wq_burst[s]      <= '0;
        wq_in_reg[s]     <= 1'b0;
        wq_cross_excl[s] <= 1'b0;
        wq_beats_sent[s] <= '0;
        wq_all_sent[s]   <= 1'b0;
        wq_rsp_done[s]   <= 1'b0;
        wq_pkts_out[s]   <= '0;
        wq_saw_slverr[s] <= 1'b0;
        wq_saw_decerr[s] <= 1'b0;
      end
    end else begin
      if (w_aw_trk) begin
        wq_addr[wq_enq_ptr]       <= i_awaddr;
        wq_len[wq_enq_ptr]        <= i_awlen;
        wq_size[wq_enq_ptr]       <= i_awsize;
        wq_burst[wq_enq_ptr]      <= i_awburst;
        wq_in_reg[wq_enq_ptr]     <= in_region(i_awaddr);
        wq_cross_excl[wq_enq_ptr] <= w_cur_is_cross_excl;
        wq_beats_sent[wq_enq_ptr] <= '0;
        wq_all_sent[wq_enq_ptr]   <= w_cur_is_cross_excl;
        wq_rsp_done[wq_enq_ptr]   <= w_cur_is_cross_excl;
        wq_pkts_out[wq_enq_ptr]   <= '0;
        wq_saw_slverr[wq_enq_ptr] <= 1'b0;
        wq_saw_decerr[wq_enq_ptr] <= 1'b0;
        wq_enq_ptr                <= wq_enq_next;
      end

      if (w_pkt_trk && wq_has_pkt_slot) begin
        wq_beats_sent[wq_pkt_idx] <= wq_beats_sent[wq_pkt_idx] + {{(BEAT_W-1){1'b0}}, 1'b1};
        if (p_wreq_last) begin
          if (!(w_wrsp_trk && wq_has_rsp_slot && (wq_rsp_idx == wq_pkt_idx))) begin
            wq_pkts_out[wq_pkt_idx] <= wq_pkts_out[wq_pkt_idx] + {{(PKT_CNT_W-1){1'b0}}, 1'b1};
          end
        end
        if (p_wreq_first && in_region(p_wreq_addr)) begin
          w_id_last_member <= member_of(p_wreq_addr);
        end
        if (w_pkt_completes_burst) begin
          wq_all_sent[wq_pkt_idx] <= 1'b1;
        end
      end

      if (w_wrsp_trk && wq_has_rsp_slot) begin
        if (p_wrsp_resp == RESP_SLVERR) begin
          wq_saw_slverr[wq_rsp_idx] <= 1'b1;
        end
        if (p_wrsp_resp == RESP_DECERR) begin
          wq_saw_decerr[wq_rsp_idx] <= 1'b1;
        end
        if (!(w_pkt_trk && p_wreq_last && wq_has_pkt_slot && (wq_pkt_idx == wq_rsp_idx))) begin
          wq_pkts_out[wq_rsp_idx] <= wq_pkts_out[wq_rsp_idx] - {{(PKT_CNT_W-1){1'b0}}, 1'b1};
        end
        if (w_rsp_finishes_slot) begin
          wq_rsp_done[wq_rsp_idx] <= 1'b1;
        end
      end

      // Track unanswered in-region packets on `track_id` for cross-member serialization.
      unique case ({(w_pkt_trk && p_wreq_last && wq_has_pkt_slot && wq_in_reg[wq_pkt_idx]),
                    (w_wrsp_trk && wq_has_rsp_slot && wq_in_reg[wq_rsp_idx])})
        2'b10:   w_id_reg_inflight <= w_id_reg_inflight + {{(PKT_CNT_W-1){1'b0}}, 1'b1};
        2'b01:   w_id_reg_inflight <= w_id_reg_inflight - {{(PKT_CNT_W-1){1'b0}}, 1'b1};
        default: ;
      endcase

      if (w_b_trk) begin
        wq_deq_ptr <= wq_deq_next;
      end

      unique case ({w_aw_trk, w_b_trk})
        2'b10:   wq_count <= wq_count + {{(SLOT_CNT_W-1){1'b0}}, 1'b1};
        2'b01:   wq_count <= wq_count - {{(SLOT_CNT_W-1){1'b0}}, 1'b1};
        default: ;
      endcase
    end
  end

  wire [ADDR_W-1:0] w_exp_beat_addr = beat_addr(
    wq_addr[wq_pkt_idx], wq_beats_sent[wq_pkt_idx],
    wq_len[wq_pkt_idx], wq_size[wq_pkt_idx], wq_burst[wq_pkt_idx]
  );

  // Write property 2: cut packet beats follow exact AXI4 address order.
  property p_w_pkt_addr_order;
    @(posedge clk) disable iff (!reset_n)
    (w_pkt_trk && wq_has_pkt_slot && wq_in_reg[wq_pkt_idx])
      |-> (p_wreq_addr == w_exp_beat_addr);
  endproperty
  a_w_pkt_addr_order: assert property (p_w_pkt_addr_order);

  // Write property 3: intra-burst and same-ID cross-burst member change requires
  // zero unanswered earlier in-region packets on `track_id`.
  property p_w_serialize_member_change;
    @(posedge clk) disable iff (!reset_n)
    (w_pkt_trk && p_wreq_first && in_region(p_wreq_addr) && (w_id_reg_inflight != '0))
      |-> (member_of(p_wreq_addr) == w_id_last_member);
  endproperty
  a_w_serialize_member_change: assert property (p_w_serialize_member_change);

  // Write property 4: one B per write burst, only after all cut packets answer,
  // with merged error status.
  wire w_b_final_rsp = w_wrsp_trk && wq_has_rsp_slot && (wq_rsp_idx == wq_deq_ptr);
  wire w_b_has_slverr = wq_saw_slverr[wq_deq_ptr] || (w_b_final_rsp && (p_wrsp_resp == RESP_SLVERR));
  wire w_b_has_decerr = wq_saw_decerr[wq_deq_ptr] || (w_b_final_rsp && (p_wrsp_resp == RESP_DECERR));
  wire w_b_merged_err = w_b_has_slverr || w_b_has_decerr;

  property p_w_one_b_after_all_answered;
    @(posedge clk) disable iff (!reset_n)
    w_b_trk |-> (
      (wq_count != '0) &&
      wq_all_sent[wq_deq_ptr] &&
      (wq_pkts_out[wq_deq_ptr] == (w_b_final_rsp ? {{(PKT_CNT_W-1){1'b0}}, 1'b1} : '0))
    );
  endproperty
  a_w_one_b_after_all_answered: assert property (p_w_one_b_after_all_answered);

  property p_w_b_merged_error;
    @(posedge clk) disable iff (!reset_n)
    (w_b_trk && (wq_count != '0) && wq_in_reg[wq_deq_ptr] && !wq_cross_excl[wq_deq_ptr])
      |-> (i_bresp[1] == w_b_merged_err);
  endproperty
  a_w_b_merged_error: assert property (p_w_b_merged_error);

  // Write property 6: cross-boundary exclusive never reaches any member target
  // and completes with SLVERR.
  property p_w_cross_excl_no_leak;
    @(posedge clk) disable iff (!reset_n)
    ((wq_count == {{(SLOT_CNT_W-1){1'b0}}, 1'b1}) && wq_cross_excl[wq_deq_ptr])
      |-> (!w_pkt_trk && !t_aw_hit_track_id);
  endproperty
  a_w_cross_excl_no_leak: assert property (p_w_cross_excl_no_leak);

  property p_w_cross_excl_slverr;
    @(posedge clk) disable iff (!reset_n)
    (w_b_trk && (wq_count != '0) && wq_cross_excl[wq_deq_ptr])
      |-> (i_bresp == RESP_SLVERR);
  endproperty
  a_w_cross_excl_slverr: assert property (p_w_cross_excl_slverr);

  // =========================================================================
  // 2-3, 5 & 6 (Read): Symbolic `track_id` read queue, packet address order,
  // member-change serialization, RLAST/data integrity and cross-excl zero-leak.
  // =========================================================================
  logic [ADDR_W-1:0]  rq_addr        [0:MAX_OUTSTANDING-1];
  logic [LEN_W-1:0]   rq_len         [0:MAX_OUTSTANDING-1];
  logic [2:0]         rq_size        [0:MAX_OUTSTANDING-1];
  logic [1:0]         rq_burst       [0:MAX_OUTSTANDING-1];
  logic               rq_in_reg      [0:MAX_OUTSTANDING-1];
  logic               rq_cross_excl  [0:MAX_OUTSTANDING-1];
  logic               rq_req_done    [0:MAX_OUTSTANDING-1];
  logic               rq_down_done   [0:MAX_OUTSTANDING-1];
  logic [BEAT_W-1:0]  rq_req_beats   [0:MAX_OUTSTANDING-1];
  logic [BEAT_W-1:0]  rq_down_beats  [0:MAX_OUTSTANDING-1];
  logic [BEAT_W-1:0]  rq_up_beats    [0:MAX_OUTSTANDING-1];
  logic               rq_exp_valid   [0:MAX_OUTSTANDING-1];
  logic [DATA_W-1:0]  rq_exp_data    [0:MAX_OUTSTANDING-1];
  logic [1:0]         rq_exp_resp    [0:MAX_OUTSTANDING-1];

  logic [SLOT_W-1:0]     rq_enq_ptr;
  logic [SLOT_W-1:0]     rq_deq_ptr;
  logic [SLOT_CNT_W-1:0] rq_count;
  logic [PKT_CNT_W-1:0]  r_id_reg_inflight;
  logic [K_BITS-1:0]     r_id_last_member;

  wire r_ar_trk   = i_ar_fire && (i_arid == track_id);
  wire r_pkt_trk  = p_rreq_fire && (p_rreq_id == track_id);
  wire r_rrsp_trk = p_rrsp_fire && (p_rrsp_id == track_id);
  wire r_r_trk    = i_r_fire && (i_rid == track_id);

  wire [SLOT_W-1:0] rq_enq_next = wrap_slot(int'(rq_enq_ptr) + 1);
  wire [SLOT_W-1:0] rq_deq_next = wrap_slot(int'(rq_deq_ptr) + 1);

  wire r_cur_is_cross_excl =
    i_arlock && in_region(i_araddr) && crosses_stripe(i_araddr, i_arlen, i_arsize, i_arburst);

  logic              rq_has_pkt_slot;
  logic [SLOT_W-1:0] rq_pkt_idx;
  logic              rq_has_down_slot;
  logic [SLOT_W-1:0] rq_down_idx;

  always_comb begin
    logic [SLOT_W-1:0] sidx;
    sidx             = '0;
    rq_has_pkt_slot  = 1'b0;
    rq_pkt_idx       = rq_deq_ptr;
    rq_has_down_slot = 1'b0;
    rq_down_idx      = rq_deq_ptr;
    for (int unsigned k = 0; k < MAX_OUTSTANDING; k++) begin
      if (k < int'(rq_count)) begin
        sidx = wrap_slot(int'(rq_deq_ptr) + k);
        if (!rq_has_pkt_slot && !rq_req_done[sidx]) begin
          rq_has_pkt_slot = 1'b1;
          rq_pkt_idx      = sidx;
        end
        if (!rq_has_down_slot && !rq_down_done[sidx]) begin
          rq_has_down_slot = 1'b1;
          rq_down_idx      = sidx;
        end
      end
    end
  end

  logic t_ar_hit_track_id;
  always_comb begin
    t_ar_hit_track_id = 1'b0;
    for (int m = 0; m < MEMBERS; m++) begin
      if (t_ar_fire[m] && (t_ar_id[m * ID_W +: ID_W] == track_id)) begin
        t_ar_hit_track_id = 1'b1;
      end
    end
  end

  wire [BEAT_W-1:0] r_pkt_next_beats =
    rq_req_beats[rq_pkt_idx] + {1'b0, p_rreq_len} + {{(BEAT_W-1){1'b0}}, 1'b1};
  wire [BEAT_W-1:0] r_pkt_total_beats =
    {1'b0, rq_len[rq_pkt_idx]} + {{(BEAT_W-1){1'b0}}, 1'b1};
  wire r_down_last_of_burst =
    r_rrsp_trk && rq_has_down_slot && (rq_down_beats[rq_down_idx] == {1'b0, rq_len[rq_down_idx]});
  wire r_up_last_of_burst =
    r_r_trk && (rq_up_beats[rq_deq_ptr] == {1'b0, rq_len[rq_deq_ptr]});

  always_ff @(posedge clk) begin
    if (!reset_n) begin
      rq_enq_ptr        <= '0;
      rq_deq_ptr        <= '0;
      rq_count          <= '0;
      r_id_reg_inflight <= '0;
      r_id_last_member  <= '0;
      for (int s = 0; s < MAX_OUTSTANDING; s++) begin
        rq_addr[s]       <= '0;
        rq_len[s]        <= '0;
        rq_size[s]       <= '0;
        rq_burst[s]      <= '0;
        rq_in_reg[s]     <= 1'b0;
        rq_cross_excl[s] <= 1'b0;
        rq_req_done[s]   <= 1'b0;
        rq_down_done[s]  <= 1'b0;
        rq_req_beats[s]  <= '0;
        rq_down_beats[s] <= '0;
        rq_up_beats[s]   <= '0;
        rq_exp_valid[s]  <= 1'b0;
        rq_exp_data[s]   <= '0;
        rq_exp_resp[s]   <= '0;
      end
    end else begin
      if (r_ar_trk) begin
        rq_addr[rq_enq_ptr]       <= i_araddr;
        rq_len[rq_enq_ptr]        <= i_arlen;
        rq_size[rq_enq_ptr]       <= i_arsize;
        rq_burst[rq_enq_ptr]      <= i_arburst;
        rq_in_reg[rq_enq_ptr]     <= in_region(i_araddr);
        rq_cross_excl[rq_enq_ptr] <= r_cur_is_cross_excl;
        rq_req_done[rq_enq_ptr]   <= r_cur_is_cross_excl;
        rq_down_done[rq_enq_ptr]  <= r_cur_is_cross_excl;
        rq_req_beats[rq_enq_ptr]  <= '0;
        rq_down_beats[rq_enq_ptr] <= '0;
        rq_up_beats[rq_enq_ptr]   <= '0;
        rq_exp_valid[rq_enq_ptr]  <= 1'b0;
        rq_exp_data[rq_enq_ptr]   <= '0;
        rq_exp_resp[rq_enq_ptr]   <= '0;
        rq_enq_ptr                <= rq_enq_next;
      end

      if (r_pkt_trk && rq_has_pkt_slot) begin
        rq_req_beats[rq_pkt_idx] <= r_pkt_next_beats;
        if (in_region(p_rreq_addr)) begin
          r_id_last_member <= member_of(p_rreq_addr);
        end
        if (r_pkt_next_beats == r_pkt_total_beats) begin
          rq_req_done[rq_pkt_idx] <= 1'b1;
        end
      end

      if (r_rrsp_trk && rq_has_down_slot) begin
        if (rq_down_beats[rq_down_idx] == {1'b0, track_beat}) begin
          rq_exp_valid[rq_down_idx] <= 1'b1;
          rq_exp_data[rq_down_idx]  <= p_rrsp_data;
          rq_exp_resp[rq_down_idx]  <= p_rrsp_resp;
        end
        rq_down_beats[rq_down_idx] <= rq_down_beats[rq_down_idx] + {{(BEAT_W-1){1'b0}}, 1'b1};
        if (r_down_last_of_burst) begin
          rq_down_done[rq_down_idx] <= 1'b1;
        end
      end

      unique case ({(r_pkt_trk && rq_has_pkt_slot && rq_in_reg[rq_pkt_idx]),
                    (r_rrsp_trk && p_rrsp_last && rq_has_down_slot && rq_in_reg[rq_down_idx])})
        2'b10:   r_id_reg_inflight <= r_id_reg_inflight + {{(PKT_CNT_W-1){1'b0}}, 1'b1};
        2'b01:   r_id_reg_inflight <= r_id_reg_inflight - {{(PKT_CNT_W-1){1'b0}}, 1'b1};
        default: ;
      endcase

      if (r_r_trk) begin
        rq_up_beats[rq_deq_ptr] <= rq_up_beats[rq_deq_ptr] + {{(BEAT_W-1){1'b0}}, 1'b1};
        if (r_up_last_of_burst) begin
          rq_deq_ptr <= rq_deq_next;
        end
      end

      unique case ({r_ar_trk, r_up_last_of_burst})
        2'b10:   rq_count <= rq_count + {{(SLOT_CNT_W-1){1'b0}}, 1'b1};
        2'b01:   rq_count <= rq_count - {{(SLOT_CNT_W-1){1'b0}}, 1'b1};
        default: ;
      endcase
    end
  end

  wire [ADDR_W-1:0] r_exp_pkt_addr = beat_addr(
    rq_addr[rq_pkt_idx], rq_req_beats[rq_pkt_idx],
    rq_len[rq_pkt_idx], rq_size[rq_pkt_idx], rq_burst[rq_pkt_idx]
  );

  // Read property 2: cut read packets follow exact AXI4 beat address order and
  // never exceed the declared burst beat count.
  property p_r_pkt_addr_order;
    @(posedge clk) disable iff (!reset_n)
    (r_pkt_trk && rq_has_pkt_slot && rq_in_reg[rq_pkt_idx])
      |-> ((p_rreq_addr == r_exp_pkt_addr) && (r_pkt_next_beats <= r_pkt_total_beats));
  endproperty
  a_r_pkt_addr_order: assert property (p_r_pkt_addr_order);

  // Read property 3: intra-burst and same-ID cross-burst member change requires
  // zero unanswered earlier in-region packets on `track_id`.
  property p_r_serialize_member_change;
    @(posedge clk) disable iff (!reset_n)
    (r_pkt_trk && in_region(p_rreq_addr) && (r_id_reg_inflight != '0))
      |-> (member_of(p_rreq_addr) == r_id_last_member);
  endproperty
  a_r_serialize_member_change: assert property (p_r_serialize_member_change);

  // Read property 5: exact beat count, exact RLAST and symbolic beat data/resp order.
  property p_r_rlast_and_count;
    @(posedge clk) disable iff (!reset_n)
    r_r_trk |-> (
      (rq_count != '0) &&
      (rq_up_beats[rq_deq_ptr] <= {1'b0, rq_len[rq_deq_ptr]}) &&
      (i_rlast == (rq_up_beats[rq_deq_ptr] == {1'b0, rq_len[rq_deq_ptr]}))
    );
  endproperty
  a_r_rlast_and_count: assert property (p_r_rlast_and_count);

  wire r_same_cycle_beat =
    r_rrsp_trk && rq_has_down_slot && (rq_down_idx == rq_deq_ptr) &&
    (rq_down_beats[rq_down_idx] == {1'b0, track_beat});

  property p_r_data_and_resp_order;
    @(posedge clk) disable iff (!reset_n)
    (r_r_trk && (rq_count != '0) && rq_in_reg[rq_deq_ptr] && !rq_cross_excl[rq_deq_ptr] &&
     (rq_up_beats[rq_deq_ptr] == {1'b0, track_beat}))
      |-> (
        (rq_exp_valid[rq_deq_ptr] &&
         (i_rdata == rq_exp_data[rq_deq_ptr]) &&
         (i_rresp == rq_exp_resp[rq_deq_ptr])) ||
        (r_same_cycle_beat &&
         (i_rdata == p_rrsp_data) &&
         (i_rresp == p_rrsp_resp))
      );
  endproperty
  a_r_data_and_resp_order: assert property (p_r_data_and_resp_order);

  // Read property 6: cross-boundary exclusive never reaches any member target
  // and returns SLVERR on every beat.
  property p_r_cross_excl_no_leak;
    @(posedge clk) disable iff (!reset_n)
    ((rq_count == {{(SLOT_CNT_W-1){1'b0}}, 1'b1}) && rq_cross_excl[rq_deq_ptr])
      |-> (!r_pkt_trk && !t_ar_hit_track_id);
  endproperty
  a_r_cross_excl_no_leak: assert property (p_r_cross_excl_no_leak);

  property p_r_cross_excl_slverr;
    @(posedge clk) disable iff (!reset_n)
    (r_r_trk && (rq_count != '0) && rq_cross_excl[rq_deq_ptr])
      |-> (i_rresp == RESP_SLVERR);
  endproperty
  a_r_cross_excl_slverr: assert property (p_r_cross_excl_slverr);

  // =========================================================================
  // 7. Consistency across initiator tracker, packetizer group and switch decode.
  // =========================================================================
  property p_dec_w_tracker_eq_switch;
    @(posedge clk) disable iff (!reset_n)
    (dec_w_valid && in_region(dec_w_addr))
      |-> (dec_w_tracker_dest == dec_w_switch_dest);
  endproperty
  a_dec_w_tracker_eq_switch: assert property (p_dec_w_tracker_eq_switch);

  property p_dec_w_switch_eq_formula;
    @(posedge clk) disable iff (!reset_n)
    (dec_w_valid && in_region(dec_w_addr))
      |-> (dec_w_switch_dest == expected_dest(member_of(dec_w_addr)));
  endproperty
  a_dec_w_switch_eq_formula: assert property (p_dec_w_switch_eq_formula);

  property p_dec_w_packetizer_eq_formula;
    @(posedge clk) disable iff (!reset_n)
    (dec_w_valid && in_region(dec_w_addr))
      |-> (dec_w_packetizer_group == expected_group(member_of(dec_w_addr)));
  endproperty
  a_dec_w_packetizer_eq_formula: assert property (p_dec_w_packetizer_eq_formula);

  property p_dec_r_tracker_eq_switch;
    @(posedge clk) disable iff (!reset_n)
    (dec_r_valid && in_region(dec_r_addr))
      |-> (dec_r_tracker_dest == dec_r_switch_dest);
  endproperty
  a_dec_r_tracker_eq_switch: assert property (p_dec_r_tracker_eq_switch);

  property p_dec_r_switch_eq_formula;
    @(posedge clk) disable iff (!reset_n)
    (dec_r_valid && in_region(dec_r_addr))
      |-> (dec_r_switch_dest == expected_dest(member_of(dec_r_addr)));
  endproperty
  a_dec_r_switch_eq_formula: assert property (p_dec_r_switch_eq_formula);

  property p_dec_r_packetizer_eq_formula;
    @(posedge clk) disable iff (!reset_n)
    (dec_r_valid && in_region(dec_r_addr))
      |-> (dec_r_packetizer_group == expected_group(member_of(dec_r_addr)));
  endproperty
  a_dec_r_packetizer_eq_formula: assert property (p_dec_r_packetizer_eq_formula);

  // =========================================================================
  // Cover witnesses (guard against vacuous assumptions).
  // =========================================================================
  c_w_multi_stripe_err: cover property (
    @(posedge clk) disable iff (!reset_n)
    w_b_trk && (wq_count != '0) && wq_in_reg[wq_deq_ptr] && w_b_merged_err
  );
  c_w_same_id_queued: cover property (
    @(posedge clk) disable iff (!reset_n)
    w_pkt_trk && p_wreq_first && in_region(p_wreq_addr) && (wq_count >= 2)
  );
  c_r_multi_stripe_last: cover property (
    @(posedge clk) disable iff (!reset_n)
    r_up_last_of_burst && (rq_count != '0) && rq_in_reg[rq_deq_ptr] && (rq_len[rq_deq_ptr] >= 8)
  );
  c_excl_cross_w: cover property (
    @(posedge clk) disable iff (!reset_n)
    w_b_trk && (wq_count != '0) && wq_cross_excl[wq_deq_ptr]
  );
  c_excl_cross_r: cover property (
    @(posedge clk) disable iff (!reset_n)
    r_up_last_of_burst && (rq_count != '0) && rq_cross_excl[rq_deq_ptr]
  );

endmodule
