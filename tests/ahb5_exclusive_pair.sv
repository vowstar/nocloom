// Each accepted address immediately replaces the previous one. Phase 1
// completes the read while offering the first write. Phase 2 completes
// that write while offering the retry or the final exclusive write.
module pair_driver(input clk, input reset_n, input [3:0] mode,
                   input [7:0] page_offset, output passed);
  localparam MATCH = 0, PROT = 1, BURST = 2, SECURITY = 3, OVERLAP = 4,
             OTHER = 5, DISJOINT = 6, PARTIAL = 7, POSTED = 8, INCR = 9,
             SIZE = 10, ADDRESS = 11, REPLACE = 12;
  reg [2:0] phase;
  reg [7:0] base;
  reg [2:0] writes;
  reg failed;
  wire ready, error, exokay, select, write;
  wire [1:0] trans;
  wire ordinary = mode == OVERLAP || mode == DISJOINT || mode == PARTIAL || mode == POSTED;
  wire cleared = ordinary && mode != DISJOINT;
  wire direct = mode == MATCH || mode == INCR;
  wire first_write = phase == 1;
  wire active = reset_n && phase < (direct ? 2 : 3);
  wire byte_pair = mode == OVERLAP || mode == DISJOINT;
  wire [7:0] block_index = first_write && mode == DISJOINT ? base ^ 8'd1 : base;
  wire [3:0] offset = byte_pair ? 3 :
                      first_write && mode == PARTIAL ? 1 :
                      first_write && mode == ADDRESS ? 4 : 0;
  wire [2:0] size = byte_pair || (first_write && (mode == PARTIAL || mode == SIZE)) ? 0 : 2;
  wire [6:0] prot = first_write && (mode == PROT || mode == REPLACE) ? 7'h19 :
                    first_write && mode == POSTED ? 7'h3d : 7'h39;

  nocloom_ahb_pair dut(
    .clk_main(clk), .reset_n(reset_n), .test(1'b0),
    .nl_i_a_hsel(active), .nl_i_a_htrans(active ? 2'b10 : 2'b00),
    .nl_i_a_haddr({20'b0, block_index, offset}), .nl_i_a_hsize(size),
    .nl_i_a_hburst(mode == INCR || (first_write && mode == BURST) ? 3'b001 : 3'b000),
    .nl_i_a_hprot(prot), .nl_i_a_hnonsec(!(first_write && mode == SECURITY)),
    .nl_i_a_hmaster(first_write && mode == OTHER ? 4'd13 : 4'd7),
    .nl_i_a_hmastlock(1'b0), .nl_i_a_hwrite(phase != 0 && !(first_write && mode == REPLACE)),
    .nl_i_a_hexcl(!(first_write && ordinary)), .nl_i_a_hwdata(32'h12345678),
    .nl_i_a_hready(ready), .nl_i_a_hreadyout(ready), .nl_i_a_hresp(error),
    .nl_i_a_hexokay(exokay), .nl_t_b_hreadyout(1'b1), .nl_t_b_hresp(1'b0),
    .nl_t_b_hrdata(32'h89abcdef), .nl_t_b_hsel(select), .nl_t_b_htrans(trans),
    .nl_t_b_hwrite(write));

  wire done = phase == (direct ? 3 : 4);
  wire expected = phase == 1 || (phase == 2 && (direct || mode == REPLACE)) ||
                  (phase == 3 && !cleared && mode != REPLACE);
  assign passed = done && !failed &&
                  writes == (mode == REPLACE ? 0 : mode == DISJOINT ? 2 : 1);
  always @(posedge clk) begin
    if (!reset_n) begin
      phase <= 0;
      base <= page_offset;
      writes <= 0;
      failed <= 0;
    end else begin
      if (select && trans[1] && write)
        writes <= writes + 1;
      if (error || (exokay && !ready))
        failed <= 1;
      if (ready && !done) begin
        if (exokay != expected)
          failed <= 1;
        phase <= phase + 1;
      end
    end
  end
endmodule

`ifdef FORMAL
module pair_check(input clk, input reset_n, input [1:0] choice,
                  input [7:0] page_offset, output passed);
  // One arbitrary choice of HPROT, HBURST, HNONSEC or the intervening write.
  reg [3:0] mode;
  always @(posedge clk)
    if (!reset_n) mode <= 4'd1 + choice;
  pair_driver driver(clk, reset_n, mode, page_offset, passed);
endmodule
`else
module tb;
  reg clk = 0, reset_n = 0;
  reg [3:0] mode;
  integer failures = 0;
  wire passed;
  pair_driver driver(clk, reset_n, mode, 8'h08, passed);
  always #5 clk = ~clk;
  initial begin
    for (mode = 0; mode <= 12; mode = mode + 1) begin
      reset_n = 0;
      repeat (3) @(negedge clk);
      reset_n = 1;
      repeat (64) @(negedge clk);
      if (passed !== 1'b1) begin
        $display("PAIR_FAIL case=%0d phase=%0d writes=%0d", mode, driver.phase, driver.writes);
        failures = failures + 1;
      end else
        $display("PAIR_OK case=%0d writes=%0d", mode, driver.writes);
    end
    if (failures != 0) $fatal(1, "AHB5 reservation failures");
    $display("NOCLOOM_PASS ahb5 pairs");
    $finish;
  end
endmodule
`endif
