// Engine-neutral IEEE 1800 SystemVerilog assertions for production link parity
// launch and check logic at 64-byte (16 payload parity bits) and 128-byte
// (32 payload parity bits) transport words.
//
// Bind to the generated launch_parity / check_parity boundary on a wide link:
// 1. Clean transmission: launched header_parity and payload_parity match odd
//    parity over header bits and each 32-bit slice; check_parity reports zero
//    error without false alarms.
// 2. Single-bit fault detection: flipping any single header bit, payload bit,
//    or parity bit while valid causes check_parity to report the error.
// 3. Header error blocking: a header parity mismatch gates forwarded valid low.

module nocloom_wide_link_parity_sva #(
  parameter int HEADER_BITS     = 64,
  parameter int WORD_BYTES      = 128,
  parameter int SLICE_DATA_BITS = 36
) (
  input logic clk,
  input logic reset_n,
  // Launched link bundle before optional fault injection
  input logic                                     tx_valid,
  input logic [HEADER_BITS-1:0]                   tx_header,
  input logic [(WORD_BYTES/4)*SLICE_DATA_BITS-1:0] tx_payload,
  input logic                                     tx_header_parity,
  input logic [(WORD_BYTES/4)-1:0]                tx_payload_parity,
  // Received link bundle at check_parity
  input logic                                     rx_valid,
  input logic [HEADER_BITS-1:0]                   rx_header,
  input logic [(WORD_BYTES/4)*SLICE_DATA_BITS-1:0] rx_payload,
  input logic                                     rx_header_parity,
  input logic [(WORD_BYTES/4)-1:0]                rx_payload_parity,
  // check_parity outputs
  input logic                                     chk_out_valid,
  input logic                                     chk_hdr_err,
  input logic                                     chk_pay_err,
  input logic [$clog2(WORD_BYTES/4)-1:0]          trk_slice
);
  localparam int SLICES = WORD_BYTES / 4;

  wire exp_tx_hp = ~(^tx_header);
  wire exp_rx_hp = ~(^rx_header);
  wire [SLICE_DATA_BITS-1:0] tx_s = tx_payload[trk_slice * SLICE_DATA_BITS +: SLICE_DATA_BITS];
  wire [SLICE_DATA_BITS-1:0] rx_s = rx_payload[trk_slice * SLICE_DATA_BITS +: SLICE_DATA_BITS];
  wire exp_tx_sp = ~(^tx_s);
  wire exp_rx_sp = ~(^rx_s);

  logic [SLICES-1:0] rx_pay_mismatch;
  always_comb begin
    for (int i = 0; i < SLICES; i++) begin
      rx_pay_mismatch[i] = rx_payload_parity[i] ^ (~(^rx_payload[i * SLICE_DATA_BITS +: SLICE_DATA_BITS]));
    end
  end
  wire rx_hdr_mismatch = rx_header_parity ^ exp_rx_hp;
  wire rx_any_pay_mismatch = |rx_pay_mismatch;

  assume_const_slice: assume property (@(posedge clk) disable iff (!reset_n) $stable(trk_slice));

  // Launcher produces odd parity on header and every 32-bit data slice.
  assert_launch_header_odd: assert property (@(posedge clk) disable iff (!reset_n)
    tx_valid |-> (tx_header_parity == exp_tx_hp));
  assert_launch_payload_odd: assert property (@(posedge clk) disable iff (!reset_n)
    tx_valid |-> (tx_payload_parity[trk_slice] == exp_tx_sp));

  // Checker reports header and payload parity errors iff valid and mismatched.
  assert_check_header_exact: assert property (@(posedge clk) disable iff (!reset_n)
    chk_hdr_err == (rx_valid && rx_hdr_mismatch));
  assert_check_payload_exact: assert property (@(posedge clk) disable iff (!reset_n)
    chk_pay_err == (rx_valid && rx_any_pay_mismatch));
  assert_check_slice_detect: assert property (@(posedge clk) disable iff (!reset_n)
    (rx_valid && (rx_payload_parity[trk_slice] != exp_rx_sp)) |-> chk_pay_err);
  assert_header_blocks_valid: assert property (@(posedge clk) disable iff (!reset_n)
    chk_hdr_err |-> !chk_out_valid);
  assert_clean_no_false_alarm: assert property (@(posedge clk) disable iff (!reset_n)
    (rx_valid && !rx_hdr_mismatch && !rx_any_pay_mismatch) |-> (!chk_hdr_err && !chk_pay_err));
endmodule
