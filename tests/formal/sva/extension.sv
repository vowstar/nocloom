module fragment_stall #(
  parameter integer WIDTH = 2
)(
  input wire clk,
  input wire rst_n,
  input wire valid,
  input wire ready,
  input wire [WIDTH-1:0] markers
);
  markers_held: assert property (@(posedge clk) disable iff (!rst_n)
    valid && !ready |=> valid && $stable(markers));
  stalled_tail_sent: cover property (@(posedge clk) disable iff (!rst_n)
    (valid && !ready && markers[0]) ##1 (valid && ready && markers[0]));
endmodule

module selector_probe #(
  parameter logic [47:0] BASE = 48'h0,
  parameter logic [79:0] MEMBERS = 80'h0
)(
  input wire clk_a,
  input wire clk_b,
  input wire rst_a,
  input wire rst_b,
  input wire [7:0] optional_field,
  input wire [2:0] pick
);
  params: assert property (@(posedge clk_a) disable iff (!rst_a)
    BASE == 48'h0100_0000_0000 && MEMBERS == 80'h1000_0000_0000_0000_0001 &&
    optional_field == 0);
  picked_a: cover property (@(posedge clk_a) disable iff (!rst_a) pick == 3'd2);
  picked_b: cover property (@(posedge clk_b) disable iff (!rst_b) pick == 3'd5);
endmodule
