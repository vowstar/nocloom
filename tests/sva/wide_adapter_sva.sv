// Engine-neutral IEEE 1800 SystemVerilog assertions for 64-byte and 128-byte
// burst width adapters (request 2:1 serializer/deserializer, response 2:1
// serializer, and single-stage response assembler up to 32:1).
//
// Symbolic tracked coordinates (trk_slice, trk_byte) are primary inputs
// assumed constant after reset so any IEEE 1800 SVA engine checks all byte
// positions without vendor-specific attributes.

module nocloom_wide_req_serializer_sva #(
  parameter int WIDE_BYTES   = 128,
  parameter int NARROW_BYTES = 64,
  parameter int USER_BITS    = 1
) (
  input logic clk,
  input logic reset_n,
  input logic [$clog2(WIDE_BYTES / 4)-1:0] trk_slice,
  input logic [1:0] trk_byte,
  input logic        w_valid,
  input logic        w_ready,
  input logic        w_first,
  input logic        w_last,
  input logic        w_error,
  input logic [31:0] w_address,
  input logic [2:0]  w_size,
  input logic [$clog2(WIDE_BYTES)-1:0] w_extent,
  input logic        w_ends,
  input logic        w_wrap_end,
  input logic [WIDE_BYTES*8-1:0]          w_data,
  input logic [WIDE_BYTES-1:0]            w_be,
  input logic [WIDE_BYTES*USER_BITS-1:0]  w_user,
  input logic        n_valid,
  input logic        n_ready,
  input logic        n_first,
  input logic        n_last,
  input logic        n_error,
  input logic [31:0] n_address,
  input logic [$clog2(NARROW_BYTES)-1:0] n_extent,
  input logic        n_ends,
  input logic        n_wrap_end,
  input logic [NARROW_BYTES*8-1:0]         n_data,
  input logic [NARROW_BYTES-1:0]           n_be,
  input logic [NARROW_BYTES*USER_BITS-1:0] n_user
);
  localparam int K = $clog2(NARROW_BYTES);
  localparam int LW = WIDE_BYTES / 4;
  localparam int LN = NARROW_BYTES / 4;
  localparam int SLICE_W = $clog2(LW);
  localparam int SLOT_W  = $clog2(LN);

  wire trk_hi = trk_slice[SLICE_W-1];
  wire [SLOT_W-1:0] trk_slot = trk_slice[SLOT_W-1:0];
  wire [SLICE_W+1:0] w_byte_idx = {trk_slice, trk_byte};
  wire [SLOT_W+1:0]  n_byte_idx = {trk_slot, trk_byte};
  wire [K+1:0] size_mask = ({{(K+1){1'b0}}, 1'b1} << w_size) - {{(K+1){1'b0}}, 1'b1};
  wire [K:0] first_last = w_address[K:0] | size_mask[K:0];
  wire [K:0] reach = first_last ^ w_extent;
  wire low_used = !w_address[K];
  wire high_used = w_address[K] || reach[K];
  wire split = low_used && high_used;

  logic seen_low;
  always_ff @(posedge clk) begin
    if (!reset_n)
      seen_low <= 1'b0;
    else if (n_valid && n_ready)
      seen_low <= !w_ready;
  end

  wire group = seen_low || !low_used;
  wire second = split && group;
  wire [31:0] exp_naddr = second ? {w_address[31:K+1], 1'b1, {K{1'b0}}} : w_address;
  wire [K-1:0] exp_nreach = (split && !group) ? {K{1'b1}} : reach[K-1:0];
  wire [K-1:0] exp_nfirst = exp_naddr[K-1:0] | size_mask[K-1:0];
  wire [K-1:0] exp_next = exp_nfirst ^ exp_nreach;
  wire exp_nends = &exp_nreach;
  wire exp_nwe = w_wrap_end && !(split && !group);

  wire [7:0] w_byte = w_data[({w_byte_idx, 3'd0}) +: 8];
  wire [7:0] n_byte = n_data[({n_byte_idx, 3'd0}) +: 8];
  wire       w_be_b = w_be[w_byte_idx];
  wire       n_be_b = n_be[n_byte_idx];
  wire [USER_BITS-1:0] w_usr_b = w_user[w_byte_idx * USER_BITS +: USER_BITS];
  wire [USER_BITS-1:0] n_usr_b = n_user[n_byte_idx * USER_BITS +: USER_BITS];

  wire size_ok = (K + 1 >= 7) ? 1'b1 : ({1'b0, w_size} <= 4'(K + 1));

  assume_const_trk: assume property (@(posedge clk) disable iff (!reset_n)
    $stable(trk_slice) && $stable(trk_byte));
  assume_wide_legal: assume property (@(posedge clk) disable iff (!reset_n)
    w_valid |-> (size_ok && reach >= w_address[K:0]));
  assume_wide_hold: assume property (@(posedge clk) disable iff (!reset_n)
    (w_valid && !w_ready) |=> (w_valid && $stable(w_first) && $stable(w_last) &&
      $stable(w_error) && $stable(w_address) && $stable(w_size) && $stable(w_extent) &&
      $stable(w_wrap_end) && $stable(w_byte) && $stable(w_be_b) && $stable(w_usr_b)));

  assert_reset_safety: assert property (@(posedge clk) !reset_n |-> !n_valid);
  assert_byte_conservation: assert property (@(posedge clk) disable iff (!reset_n)
    (n_valid && n_ready && (group == trk_hi)) |->
      (n_byte == w_byte && n_be_b == w_be_b && n_usr_b == w_usr_b));
  assert_packet_boundary: assert property (@(posedge clk) disable iff (!reset_n)
    (n_valid && n_ready) |->
      (n_last == (w_last && (group == high_used)) && n_first == (w_first && !seen_low)));
  assert_narrow_meta: assert property (@(posedge clk) disable iff (!reset_n)
    (n_valid && n_ready) |->
      (n_address == exp_naddr && n_extent == exp_next &&
       n_ends == exp_nends && n_wrap_end == exp_nwe && n_error == w_error));
  assert_split_completion: assert property (@(posedge clk) disable iff (!reset_n)
    (w_valid && w_ready && split) |-> seen_low);
  assert_stall_stable: assert property (@(posedge clk) disable iff (!reset_n)
    (n_valid && !n_ready) |=> (n_valid && $stable(n_first) && $stable(n_last) &&
      $stable(n_error) && $stable(n_address) && $stable(n_extent) && $stable(n_ends) &&
      $stable(n_wrap_end) && $stable(n_byte) && $stable(n_be_b) && $stable(n_usr_b)));
endmodule

module nocloom_wide_req_deserializer_sva #(
  parameter int WIDE_BYTES   = 128,
  parameter int NARROW_BYTES = 64,
  parameter int USER_BITS    = 1
) (
  input logic clk,
  input logic reset_n,
  input logic [$clog2(WIDE_BYTES / 4)-1:0] trk_slice,
  input logic [1:0] trk_byte,
  input logic        n_valid,
  input logic        n_ready,
  input logic        n_first,
  input logic        n_last,
  input logic        n_error,
  input logic [31:0] n_address,
  input logic [$clog2(NARROW_BYTES)-1:0] n_extent,
  input logic [NARROW_BYTES*8-1:0]         n_data,
  input logic [NARROW_BYTES-1:0]           n_be,
  input logic [NARROW_BYTES*USER_BITS-1:0] n_user,
  input logic        w_valid,
  input logic        w_ready,
  input logic        w_first,
  input logic        w_last,
  input logic        w_error,
  input logic [31:0] w_address,
  input logic [$clog2(WIDE_BYTES)-1:0] w_extent,
  input logic [WIDE_BYTES*8-1:0]         w_data,
  input logic [WIDE_BYTES-1:0]           w_be,
  input logic [WIDE_BYTES*USER_BITS-1:0] w_user
);
  localparam int K = $clog2(NARROW_BYTES);
  localparam int LW = WIDE_BYTES / 4;
  localparam int LN = NARROW_BYTES / 4;
  localparam int SLICE_W = $clog2(LW);
  localparam int SLOT_W  = $clog2(LN);

  wire trk_hi = trk_slice[SLICE_W-1];
  wire [SLOT_W-1:0] trk_slot = trk_slice[SLOT_W-1:0];
  wire [SLICE_W+1:0] w_byte_idx = {trk_slice, trk_byte};
  wire [SLOT_W+1:0]  n_byte_idx = {trk_slot, trk_byte};

  wire [7:0] n_byte = n_data[({n_byte_idx, 3'd0}) +: 8];
  wire [7:0] w_byte = w_data[({w_byte_idx, 3'd0}) +: 8];
  wire       n_be_b = n_be[n_byte_idx];
  wire       w_be_b = w_be[w_byte_idx];
  wire [USER_BITS-1:0] n_usr_b = n_user[n_byte_idx * USER_BITS +: USER_BITS];
  wire [USER_BITS-1:0] w_usr_b = w_user[w_byte_idx * USER_BITS +: USER_BITS];

  logic stored, first_s, be_s, err_s;
  logic [7:0] byte_s;
  logic [USER_BITS-1:0] usr_s;

  wire low_accept = n_valid && n_ready && !w_valid;
  wire wide_accept = w_valid && w_ready;
  always_ff @(posedge clk) begin
    if (!reset_n) begin
      stored <= 1'b0;
      first_s <= 1'b0;
      be_s <= 1'b0;
      err_s <= 1'b0;
      byte_s <= 8'd0;
      usr_s <= '0;
    end else if (low_accept) begin
      stored <= 1'b1;
      first_s <= n_first;
      be_s <= n_be_b;
      err_s <= n_error;
      byte_s <= n_byte;
      usr_s <= n_usr_b;
    end else if (wide_accept) begin
      stored <= 1'b0;
    end
  end

  wire in_low = !n_address[K];
  wire [7:0] exp_byte = trk_hi ? ((stored || !in_low) ? n_byte : 8'd0)
                               : (stored ? byte_s : (in_low ? n_byte : 8'd0));
  wire exp_be = trk_hi ? ((stored || !in_low) ? n_be_b : 1'b0)
                       : (stored ? be_s : (in_low ? n_be_b : 1'b0));
  wire [USER_BITS-1:0] exp_usr = trk_hi ? ((stored || !in_low) ? n_usr_b : '0)
                                        : (stored ? usr_s : (in_low ? n_usr_b : '0));

  assume_const_trk: assume property (@(posedge clk) disable iff (!reset_n)
    $stable(trk_slice) && $stable(trk_byte));
  assume_second_hi: assume property (@(posedge clk) disable iff (!reset_n)
    (n_valid && stored) |-> n_address[K]);
  assume_narrow_hold: assume property (@(posedge clk) disable iff (!reset_n)
    (n_valid && !n_ready) |=> (n_valid && $stable(n_first) && $stable(n_last) &&
      $stable(n_error) && $stable(n_address) && $stable(n_extent) &&
      $stable(n_byte) && $stable(n_be_b) && $stable(n_usr_b)));

  assert_reset_safety: assert property (@(posedge clk) !reset_n |-> !w_valid);
  assert_byte_conservation: assert property (@(posedge clk) disable iff (!reset_n)
    (w_valid && w_ready) |-> (w_byte == exp_byte && w_be_b == exp_be && w_usr_b == exp_usr));
  assert_packet_boundary: assert property (@(posedge clk) disable iff (!reset_n)
    (w_valid && w_ready) |->
      (w_last == n_last && w_first == (stored ? first_s : n_first) &&
       w_error == (stored ? (err_s || n_error) : n_error)));
  assert_low_store_not_last: assert property (@(posedge clk) disable iff (!reset_n)
    low_accept |-> !n_last);
  assert_stall_stable: assert property (@(posedge clk) disable iff (!reset_n)
    (w_valid && !w_ready) |=> (w_valid && $stable(w_first) && $stable(w_last) &&
      $stable(w_error) && $stable(w_address) && $stable(w_extent) &&
      $stable(w_byte) && $stable(w_be_b) && $stable(w_usr_b)));
endmodule

module nocloom_wide_rsp_serializer_sva #(
  parameter int WIDE_BYTES   = 128,
  parameter int NARROW_BYTES = 64,
  parameter int USER_BITS    = 1
) (
  input logic clk,
  input logic reset_n,
  input logic [$clog2(WIDE_BYTES / 4)-1:0] trk_slice,
  input logic [1:0] trk_byte,
  input logic        w_valid,
  input logic        w_ready,
  input logic        w_first,
  input logic        w_last,
  input logic        w_cut,
  input logic        w_error,
  input logic [1:0]  w_result,
  input logic [31:0] w_address,
  input logic [$clog2(WIDE_BYTES)-1:0] w_reach,
  input logic        w_wrap_end,
  input logic [WIDE_BYTES*8-1:0]         w_data,
  input logic [WIDE_BYTES*USER_BITS-1:0] w_user,
  input logic        n_valid,
  input logic        n_ready,
  input logic        n_first,
  input logic        n_last,
  input logic        n_cut,
  input logic        n_error,
  input logic [1:0]  n_result,
  input logic [31:0] n_address,
  input logic [$clog2(NARROW_BYTES)-1:0] n_reach,
  input logic        n_wrap_end,
  input logic [NARROW_BYTES*8-1:0]         n_data,
  input logic [NARROW_BYTES*USER_BITS-1:0] n_user
);
  localparam int K = $clog2(NARROW_BYTES);
  localparam int LW = WIDE_BYTES / 4;
  localparam int LN = NARROW_BYTES / 4;
  localparam int SLICE_W = $clog2(LW);
  localparam int SLOT_W  = $clog2(LN);

  wire trk_hi = trk_slice[SLICE_W-1];
  wire [SLOT_W-1:0] trk_slot = trk_slice[SLOT_W-1:0];
  wire [SLICE_W+1:0] w_byte_idx = {trk_slice, trk_byte};
  wire [SLOT_W+1:0]  n_byte_idx = {trk_slot, trk_byte};
  wire low_used = !w_address[K];
  wire high_used = w_address[K] || w_reach[K];
  wire split = low_used && high_used;

  logic seen_low;
  always_ff @(posedge clk) begin
    if (!reset_n)
      seen_low <= 1'b0;
    else if (n_valid && n_ready)
      seen_low <= !w_ready;
  end

  wire group = seen_low || !low_used;
  wire [31:0] exp_naddr = (split && group) ? {w_address[31:K+1], 1'b1, {K{1'b0}}} : w_address;
  wire [K-1:0] exp_nreach = (split && !group) ? {K{1'b1}} : w_reach[K-1:0];
  wire exp_nwe = w_wrap_end && !(split && !group);

  wire [7:0] w_byte = w_data[({w_byte_idx, 3'd0}) +: 8];
  wire [7:0] n_byte = n_data[({n_byte_idx, 3'd0}) +: 8];
  wire [USER_BITS-1:0] w_usr_b = w_user[w_byte_idx * USER_BITS +: USER_BITS];
  wire [USER_BITS-1:0] n_usr_b = n_user[n_byte_idx * USER_BITS +: USER_BITS];

  assume_const_trk: assume property (@(posedge clk) disable iff (!reset_n)
    $stable(trk_slice) && $stable(trk_byte));
  assume_wide_legal: assume property (@(posedge clk) disable iff (!reset_n)
    w_valid |-> (w_reach >= w_address[K:0]));
  assume_wide_hold: assume property (@(posedge clk) disable iff (!reset_n)
    (w_valid && !w_ready) |=> (w_valid && $stable(w_first) && $stable(w_last) &&
      $stable(w_cut) && $stable(w_error) && $stable(w_result) && $stable(w_address) &&
      $stable(w_reach) && $stable(w_wrap_end) && $stable(w_byte) && $stable(w_usr_b)));

  assert_reset_safety: assert property (@(posedge clk) !reset_n |-> !n_valid);
  assert_byte_conservation: assert property (@(posedge clk) disable iff (!reset_n)
    (n_valid && n_ready && (group == trk_hi)) |-> (n_byte == w_byte && n_usr_b == w_usr_b));
  assert_packet_boundary: assert property (@(posedge clk) disable iff (!reset_n)
    (n_valid && n_ready) |->
      (n_last == (w_last && (group == high_used)) &&
       n_cut == (w_cut && (group == high_used)) &&
       n_first == (w_first && !seen_low)));
  assert_narrow_meta: assert property (@(posedge clk) disable iff (!reset_n)
    (n_valid && n_ready) |->
      (n_address == exp_naddr && n_reach == exp_nreach && n_wrap_end == exp_nwe &&
       n_result == w_result && n_error == w_error));
  assert_split_completion: assert property (@(posedge clk) disable iff (!reset_n)
    (w_valid && w_ready && split) |-> seen_low);
  assert_stall_stable: assert property (@(posedge clk) disable iff (!reset_n)
    (n_valid && !n_ready) |=> (n_valid && $stable(n_first) && $stable(n_last) &&
      $stable(n_cut) && $stable(n_error) && $stable(n_result) && $stable(n_address) &&
      $stable(n_reach) && $stable(n_wrap_end) && $stable(n_byte) && $stable(n_usr_b)));
endmodule

module nocloom_wide_rsp_assembler_sva #(
  parameter int WIDE_BYTES   = 128,
  parameter int NARROW_BYTES = 4,
  parameter int USER_BITS    = 1
) (
  input logic clk,
  input logic reset_n,
  input logic [$clog2(WIDE_BYTES / 4)-1:0] trk_slice,
  input logic [1:0] trk_byte,
  input logic        n_valid,
  input logic        n_ready,
  input logic        n_first,
  input logic        n_last,
  input logic        n_cut,
  input logic        n_error,
  input logic [1:0]  n_result,
  input logic [31:0] n_address,
  input logic [$clog2(NARROW_BYTES)-1:0] n_reach,
  input logic        n_wrap_end,
  input logic [NARROW_BYTES*8-1:0]         n_data,
  input logic [NARROW_BYTES*USER_BITS-1:0] n_user,
  input logic        w_valid,
  input logic        w_ready,
  input logic        w_first,
  input logic        w_last,
  input logic        w_cut,
  input logic        w_error,
  input logic [1:0]  w_result,
  input logic [31:0] w_address,
  input logic [$clog2(WIDE_BYTES)-1:0] w_reach,
  input logic        w_wrap_end,
  input logic [WIDE_BYTES*8-1:0]         w_data,
  input logic [WIDE_BYTES*USER_BITS-1:0] w_user
);
  localparam int GROUPS  = WIDE_BYTES / NARROW_BYTES;
  localparam int N_BITS  = $clog2(NARROW_BYTES);
  localparam int J_BITS  = $clog2(GROUPS);
  localparam int LW      = WIDE_BYTES / 4;
  localparam int LN      = NARROW_BYTES / 4;
  localparam int SLICE_W = $clog2(LW);

  wire [SLICE_W+1:0] w_byte_idx = {trk_slice, trk_byte};
  wire [J_BITS-1:0]  trk_grp    = w_byte_idx[N_BITS+J_BITS-1:N_BITS];
  wire [N_BITS-1:0]  n_byte_idx = w_byte_idx[N_BITS-1:0];
  wire [J_BITS-1:0] pos = n_address[N_BITS+J_BITS-1 : N_BITS];
  wire [7:0] n_byte = n_data[({n_byte_idx, 3'd0}) +: 8];
  wire [7:0] w_byte = w_data[({w_byte_idx, 3'd0}) +: 8];
  wire [USER_BITS-1:0] n_usr_b = n_user[n_byte_idx * USER_BITS +: USER_BITS];
  wire [USER_BITS-1:0] w_usr_b = w_user[w_byte_idx * USER_BITS +: USER_BITS];

  logic have_s, first_s, err_s;
  logic [1:0] res_s;
  logic [N_BITS+J_BITS-1:0] start_s;
  logic [J_BITS-1:0] last_pos;
  logic [7:0] byte_s;
  logic [USER_BITS-1:0] usr_s;

  wire differs = have_s && ((res_s != n_result) || (err_s != n_error));
  wire ends = n_last || n_cut || n_wrap_end || (&pos);
  wire store = n_valid && n_ready && !ends;
  wire leave = w_valid && w_ready;

  always_ff @(posedge clk) begin
    if (!reset_n) begin
      have_s <= 1'b0;
      first_s <= 1'b0;
      err_s <= 1'b0;
      res_s <= 2'd0;
      start_s <= '0;
      last_pos <= '0;
      byte_s <= 8'd0;
      usr_s <= '0;
    end else if (store) begin
      if (!have_s) begin
        first_s <= n_first;
        start_s <= n_address[N_BITS+J_BITS-1:0];
      end
      have_s <= 1'b1;
      last_pos <= pos;
      res_s <= n_result;
      err_s <= n_error;
      if (pos == trk_grp) begin
        byte_s <= n_byte;
        usr_s <= n_usr_b;
      end
    end else if (leave) begin
      have_s <= 1'b0;
    end
  end

  wire [J_BITS-1:0] first_grp = start_s[N_BITS+J_BITS-1:N_BITS];
  wire exp_err = differs ? err_s : n_error;
  wire [1:0] exp_res = differs ? res_s : n_result;
  wire exp_failed = exp_err || (exp_res != 2'd0);
  wire take_cur = !differs && (pos == trk_grp);
  wire take_saved = have_s && (trk_grp >= first_grp) && (trk_grp < pos);
  wire [7:0] raw_byte = take_cur ? n_byte : (take_saved ? byte_s : 8'd0);
  wire [USER_BITS-1:0] raw_usr = take_cur ? n_usr_b : (take_saved ? usr_s : '0);
  wire [7:0] exp_byte = exp_failed ? 8'd0 : raw_byte;
  wire [J_BITS-1:0] below = pos - J_BITS'(1);
  wire [N_BITS+J_BITS-1:0] exp_reach = differs ? {below, {N_BITS{1'b1}}} : {pos, n_reach};
  wire [31:0] exp_addr = have_s ? {n_address[31:N_BITS+J_BITS], start_s} : n_address;

  assume_const_trk: assume property (@(posedge clk) disable iff (!reset_n)
    $stable(trk_slice) && $stable(trk_byte));
  assume_pos_step: assume property (@(posedge clk) disable iff (!reset_n)
    (n_valid && have_s) |-> (pos == (last_pos + J_BITS'(1))));
  assume_narrow_hold: assume property (@(posedge clk) disable iff (!reset_n)
    (n_valid && !n_ready) |=> (n_valid && $stable(n_first) && $stable(n_last) &&
      $stable(n_cut) && $stable(n_error) && $stable(n_result) && $stable(n_address) &&
      $stable(n_reach) && $stable(n_wrap_end) && $stable(n_byte) && $stable(n_usr_b)));

  assert_reset_safety: assert property (@(posedge clk) !reset_n |-> !w_valid);
  assert_byte_conservation: assert property (@(posedge clk) disable iff (!reset_n)
    (w_valid && w_ready) |-> (w_byte == exp_byte && w_usr_b == raw_usr));
  assert_meta_and_flush: assert property (@(posedge clk) disable iff (!reset_n)
    (w_valid && w_ready) |->
      (w_first == (have_s ? first_s : n_first) && w_last == (n_last && !differs) &&
       w_cut == (n_cut && !differs) && w_wrap_end == (n_wrap_end || differs) &&
       w_address == exp_addr && w_reach == exp_reach &&
       w_result == exp_res && w_error == exp_err));
  assert_stall_stable: assert property (@(posedge clk) disable iff (!reset_n)
    (w_valid && !w_ready) |=> (w_valid && $stable(w_first) && $stable(w_last) &&
      $stable(w_cut) && $stable(w_error) && $stable(w_result) && $stable(w_address) &&
      $stable(w_reach) && $stable(w_wrap_end) && $stable(w_byte) && $stable(w_usr_b)));
endmodule
