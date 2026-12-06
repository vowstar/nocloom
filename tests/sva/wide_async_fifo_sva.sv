// Engine-neutral IEEE 1800 SystemVerilog assertions for wide asynchronous FIFO
// crossings (592-bit and 1184-bit payloads, depths 2, 3, 4 and 10).
//
// Tracks two independent symbolic bit indices (bit_a, bit_b) with completely
// unconstrained input streams through a dual-bit shadow FIFO, checking FIFO
// order and bit independence without aliasing, plus Gray single-bit steps,
// no overflow/underflow, output qualification, stall stability and reset cancel.

module nocloom_wide_async_fifo_sva #(
  parameter int PAYLOAD_BITS = 1184,
  parameter int DEPTH        = 4,
  parameter int COUNT_BITS   = 3
) (
  input logic                           tick,
  input logic                           step_w,
  input logic                           step_r,
  input logic                           rst_w_n,
  input logic                           rst_r_n,
  input logic [$clog2(PAYLOAD_BITS)-1:0] bit_a,
  input logic [$clog2(PAYLOAD_BITS)-1:0] bit_b,
  input logic                           in_valid,
  input logic                           in_ready,
  input logic [PAYLOAD_BITS-1:0]        in_data,
  input logic                           out_valid,
  input logic                           out_ready,
  input logic [PAYLOAD_BITS-1:0]        out_data,
  input logic [COUNT_BITS-1:0]          write_gray,
  input logic [COUNT_BITS-1:0]          read_gray,
  input logic                           fifo_read
);
  localparam int IDX_W  = (DEPTH > 1) ? $clog2(DEPTH) : 1;
  localparam int OCC_W  = COUNT_BITS + 1;
  localparam int Q_CAP  = DEPTH + 2;
  localparam int Q_W    = $clog2(Q_CAP);

  wire rst_any = rst_w_n || rst_r_n;
  wire wr_fire = step_w && in_valid && in_ready;
  wire rd_fire = step_r && fifo_read;
  wire out_fire = step_r && out_valid && out_ready;

  wire in_a = in_data[bit_a];
  wire in_b = in_data[bit_b];
  wire out_a = out_data[bit_a];
  wire out_b = out_data[bit_b];

  logic history_valid = 1'b0;
  logic prev_rst_w, prev_rst_r, prev_rst_any;
  logic [COUNT_BITS-1:0] prev_wg, prev_rg;
  logic [OCC_W-1:0] occ_fifo;
  logic [Q_W-1:0] q_wptr, q_rptr, q_count;
  logic [Q_CAP-1:0] q_a, q_b;
  logic stall_arm, stall_a, stall_b;

  always_ff @(posedge tick) begin
    history_valid <= 1'b1;
    prev_rst_w <= rst_w_n;
    prev_rst_r <= rst_r_n;
    prev_rst_any <= rst_any;
    prev_wg <= write_gray;
    prev_rg <= read_gray;
    if (!rst_any) begin
      occ_fifo <= '0;
      q_wptr <= '0;
      q_rptr <= '0;
      q_count <= '0;
      q_a <= '0;
      q_b <= '0;
      stall_arm <= 1'b0;
      stall_a <= 1'b0;
      stall_b <= 1'b0;
    end else begin
      occ_fifo <= occ_fifo + OCC_W'(wr_fire) - OCC_W'(rd_fire);
      if (wr_fire) begin
        q_a[q_wptr] <= in_a;
        q_b[q_wptr] <= in_b;
        q_wptr <= (int'(q_wptr) == Q_CAP - 1) ? '0 : (q_wptr + Q_W'(1));
      end
      if (out_fire) begin
        q_rptr <= (int'(q_rptr) == Q_CAP - 1) ? '0 : (q_rptr + Q_W'(1));
      end
      q_count <= q_count + Q_W'(wr_fire) - Q_W'(out_fire);
      if (!rst_r_n) begin
        stall_arm <= 1'b0;
        stall_a <= 1'b0;
        stall_b <= 1'b0;
      end else if (step_r) begin
        stall_arm <= out_valid && !out_ready;
        stall_a <= out_a;
        stall_b <= out_b;
      end
    end
  end

  wire [COUNT_BITS-1:0] wg_diff = write_gray ^ prev_wg;
  wire [COUNT_BITS-1:0] rg_diff = read_gray ^ prev_rg;

  assume_initial_reset: assume property (@(posedge tick) !history_valid |-> !rst_any);
  assume_const_bits: assume property (@(posedge tick) disable iff (!rst_any)
    $stable(bit_a) && $stable(bit_b));
  assume_valid_bits: assume property (@(posedge tick)
    int'(bit_a) < PAYLOAD_BITS && int'(bit_b) < PAYLOAD_BITS);
  assume_joint_reset: assume property (@(posedge tick)
    history_valid && ((prev_rst_w && !rst_w_n) || (prev_rst_r && !rst_r_n)) |-> !rst_any);
  assume_no_write_in_rst: assume property (@(posedge tick) !rst_w_n |-> !in_valid);

  assert_no_overflow: assert property (@(posedge tick) disable iff (!rst_any)
    int'(occ_fifo) <= DEPTH);
  assert_no_underflow: assert property (@(posedge tick) disable iff (!rst_any)
    rd_fire |-> (occ_fifo != '0));
  assert_gray_one_bit_w: assert property (@(posedge tick) disable iff (!rst_any)
    (history_valid && prev_rst_w && rst_w_n) |-> ((wg_diff & (wg_diff - COUNT_BITS'(1))) == '0));
  assert_gray_one_bit_r: assert property (@(posedge tick) disable iff (!rst_any)
    (history_valid && prev_rst_r && rst_r_n) |-> ((rg_diff & (rg_diff - COUNT_BITS'(1))) == '0));
  assert_reset_cancel: assert property (@(posedge tick) disable iff (!rst_any)
    (history_valid && !prev_rst_any) |-> (write_gray == '0 && read_gray == '0 && !out_valid && occ_fifo == '0));
  assert_dual_bit_order: assert property (@(posedge tick) disable iff (!rst_any)
    out_fire |-> (q_count != '0 && out_a == q_a[q_rptr] && out_b == q_b[q_rptr]));
  assert_output_qualified: assert property (@(posedge tick) disable iff (!rst_any)
    !out_valid |-> (out_a == 1'b0 && out_b == 1'b0));
  assert_stall_stable: assert property (@(posedge tick) disable iff (!rst_any)
    (rst_r_n && stall_arm) |-> (out_valid && out_a == stall_a && out_b == stall_b));
endmodule
