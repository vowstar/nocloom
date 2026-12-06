// Engine-neutral IEEE 1800 SystemVerilog assertions for 64-byte and 128-byte
// half-rate link pipes and 4-input switch outputs.

module nocloom_wide_half_pipe_sva #(
  parameter int WORD_BYTES = 128,
  parameter int USER_BITS  = 1
) (
  input logic clk,
  input logic reset_n,
  input logic [$clog2(WORD_BYTES / 4)-1:0] trk_slice,
  input logic [1:0] trk_byte,
  input logic in_valid,
  input logic in_ready,
  input logic in_last,
  input logic [7:0] in_header,
  input logic [WORD_BYTES*8-1:0]         in_data,
  input logic [WORD_BYTES-1:0]           in_be,
  input logic [WORD_BYTES*USER_BITS-1:0] in_user,
  input logic out_valid,
  input logic out_ready,
  input logic out_last,
  input logic [7:0] out_header,
  input logic [WORD_BYTES*8-1:0]         out_data,
  input logic [WORD_BYTES-1:0]           out_be,
  input logic [WORD_BYTES*USER_BITS-1:0] out_user
);
  localparam int SLICE_W = $clog2(WORD_BYTES / 4);
  wire [SLICE_W+1:0] byte_idx = {trk_slice, trk_byte};
  wire [7:0] in_b  = in_data[({byte_idx, 3'd0}) +: 8];
  wire [7:0] out_b = out_data[({byte_idx, 3'd0}) +: 8];
  wire       in_be_b  = in_be[byte_idx];
  wire       out_be_b = out_be[byte_idx];
  wire [USER_BITS-1:0] in_u_b  = in_user[byte_idx * USER_BITS +: USER_BITS];
  wire [USER_BITS-1:0] out_u_b = out_user[byte_idx * USER_BITS +: USER_BITS];

  logic occ;
  logic [7:0] s_byte, s_hdr;
  logic s_be, s_last;
  logic [USER_BITS-1:0] s_usr;

  always_ff @(posedge clk) begin
    if (!reset_n) begin
      occ <= 1'b0;
      s_byte <= 8'd0;
      s_hdr <= 8'd0;
      s_be <= 1'b0;
      s_last <= 1'b0;
      s_usr <= '0;
    end else if (in_valid && in_ready) begin
      occ <= 1'b1;
      s_byte <= in_b;
      s_hdr <= in_header;
      s_be <= in_be_b;
      s_last <= in_last;
      s_usr <= in_u_b;
    end else if (out_valid && out_ready) begin
      occ <= 1'b0;
    end
  end

  assume_const_trk: assume property (@(posedge clk) disable iff (!reset_n)
    $stable(trk_slice) && $stable(trk_byte));
  assume_in_hold: assume property (@(posedge clk) disable iff (!reset_n)
    (in_valid && !in_ready) |=> (in_valid && $stable(in_last) && $stable(in_header) &&
      $stable(in_b) && $stable(in_be_b) && $stable(in_u_b)));

  assert_reset_safety: assert property (@(posedge clk) !reset_n |-> !out_valid);
  assert_occ_matches: assert property (@(posedge clk) disable iff (!reset_n) out_valid == occ);
  assert_byte_conservation: assert property (@(posedge clk) disable iff (!reset_n)
    out_valid |-> (out_b == s_byte && out_be_b == s_be && out_u_b == s_usr &&
                   out_last == s_last && out_header == s_hdr));
  assert_stall_stable: assert property (@(posedge clk) disable iff (!reset_n)
    (out_valid && !out_ready) |=> (out_valid && $stable(out_last) && $stable(out_header) &&
      $stable(out_b) && $stable(out_be_b) && $stable(out_u_b)));
endmodule

module nocloom_wide_switch_output_sva #(
  parameter int WORD_BYTES = 128,
  parameter int INPUTS     = 4
) (
  input logic clk,
  input logic reset_n,
  input logic [$clog2(WORD_BYTES / 4)-1:0] trk_slice,
  input logic [1:0] trk_byte,
  input logic [INPUTS-1:0]              arb_grant,
  input logic                           sink_valid,
  input logic                           sink_ready,
  input logic [INPUTS*WORD_BYTES*8-1:0] slice_data,
  input logic [INPUTS*WORD_BYTES-1:0]   slice_be,
  input logic                           out_valid,
  input logic                           out_ready,
  input logic                           out_last,
  input logic [WORD_BYTES*8-1:0]        out_data,
  input logic [WORD_BYTES-1:0]          out_be
);
  localparam int SLICE_W = $clog2(WORD_BYTES / 4);
  wire [SLICE_W+1:0] byte_idx = {trk_slice, trk_byte};
  wire [7:0] out_b = out_data[({byte_idx, 3'd0}) +: 8];
  wire       out_be_b = out_be[byte_idx];

  logic [7:0] mux_b;
  logic       mux_be;
  always_comb begin
    mux_b = 8'd0;
    mux_be = 1'b0;
    for (int i = 0; i < INPUTS; i++) begin
      if (arb_grant[i]) begin
        mux_b = slice_data[(i * WORD_BYTES + int'(byte_idx)) * 8 +: 8];
        mux_be = slice_be[i * WORD_BYTES + int'(byte_idx)];
      end
    end
  end

  logic [7:0] exp_b;
  logic       exp_be;
  always_ff @(posedge clk) begin
    if (!reset_n) begin
      exp_b <= 8'd0;
      exp_be <= 1'b0;
    end else if (sink_valid && sink_ready) begin
      exp_b <= mux_b;
      exp_be <= mux_be;
    end
  end

  assume_const_trk: assume property (@(posedge clk) disable iff (!reset_n)
    $stable(trk_slice) && $stable(trk_byte));

  assert_reset_safety: assert property (@(posedge clk) !reset_n |-> !out_valid);
  assert_grant_onehot0: assert property (@(posedge clk) disable iff (!reset_n)
    $onehot0(arb_grant));
  assert_byte_provenance: assert property (@(posedge clk) disable iff (!reset_n)
    out_valid |-> (out_b == exp_b && out_be_b == exp_be));
  assert_stall_stable: assert property (@(posedge clk) disable iff (!reset_n)
    (out_valid && !out_ready) |=> (out_valid && $stable(out_last) &&
      $stable(out_b) && $stable(out_be_b)));
endmodule
