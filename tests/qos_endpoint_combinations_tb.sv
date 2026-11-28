`timescale 1ns/1ps
module tb;
localparam WIDTH = @WIDTH@;
localparam MODE = @MODE@;
localparam MARKER = @MARKER@;
localparam WORDS = WIDTH / 32;
localparam TARGETS = MODE == 0 ? 1 : 2;
localparam BEATS = 16;

reg clk = 0, clk_b = 0, reset_n = 0;
wire [2:0] source_clk = {clk_b, clk, clk};
reg test_mode;
always #5 clk = ~clk;
always #9 clk_b = ~clk_b;

reg [31:0] i_araddr[3], i_awaddr[3], i_wdata[3];
reg [7:0] i_arlen[3], i_awlen[3];
reg [1:0] i_arid[3], i_awid[3];
reg [2:0] i_arvalid = 0, i_awvalid = 0, i_wvalid = 0, i_wlast = 0;
reg [2:0] i_bready = 0, i_rready = 0;
wire [2:0] i_arready, i_awready, i_wready, i_bvalid, i_rvalid, i_rlast;
wire [1:0] i_bid[3], i_rid[3], i_bresp[3], i_rresp[3];
wire [31:0] i_rdata[3];

wire [31:0] t_awaddr[2], t_araddr[2];
wire [7:0] t_awlen[2], t_arlen[2];
wire [2:0] t_awsize[2], t_arsize[2];
wire [1:0] t_awburst[2], t_arburst[2];
wire [3:0] t_awcache[2], t_arcache[2], t_awqos[2], t_arqos[2];
wire [2:0] t_awprot[2], t_arprot[2];
wire t_awlock[2], t_arlock[2];
wire [3:0] t_awid[2], t_arid[2];
wire [WIDTH-1:0] t_wdata[2];
wire [WIDTH/8-1:0] t_wstrb[2];
wire [1:0] t_awvalid, t_arvalid, t_wvalid, t_wlast, t_bready, t_rready;
reg t_awready[2], t_arready[2], t_wready[2];
reg [1:0] t_bvalid = 0, t_rvalid = 0, t_rlast = 0;
reg [3:0] t_bid[2], t_rid[2];
reg [WIDTH-1:0] t_rdata[2];
wire [1:0] t_bresp[2], t_rresp[2];
reg hold_write = 1;
reg release_read = 0;
nocloom_qos_inherited_level_cdc dut(
 @PORTS@);

function automatic [31:0] data_word(input integer addr);
  data_word = 32'ha5000000 | (addr & 'hffff);
endfunction

integer main_cycle = 0, dest_cycle = 0;
always @(posedge clk) main_cycle <= main_cycle + 1;
always @(posedge clk_b) dest_cycle <= dest_cycle + 1;

task automatic source_edge(input int s);
  if (s == 2) @(posedge clk_b);
  else @(posedge clk);
endtask

task automatic send_write(input int s, address, beats, input bit refused);
  int start, beat;
  @(negedge source_clk[s]);
  i_awaddr[s] = address; i_awlen[s] = beats - 1; i_awid[s] = 2'd1;
  i_awvalid[s] = 1;
  do source_edge(s); while (!i_awready[s]);
  start = main_cycle;
  @(negedge source_clk[s]); i_awvalid[s] = 0;
  for (beat = 0; beat < beats; beat++) begin
    i_wdata[s] = data_word(address + 4*beat);
    i_wvalid[s] = 1; i_wlast[s] = (beat == beats - 1);
    do source_edge(s); while (!i_wready[s]);
    @(negedge source_clk[s]); i_wvalid[s] = 0;
  end
  repeat (4) @(negedge source_clk[s]);
  i_bready[s] = 1;
  do source_edge(s); while (!i_bvalid[s]);
  if (i_bid[s] !== 2'd1 || (refused ? i_bresp[s][1] !== 1 : i_bresp[s] !== 0))
    $fatal(1, "ASSERT_FAIL:QOS_SOURCE_B");
  $display("CYCLES W %0d %h %0d", s, address, main_cycle-start);
  @(negedge source_clk[s]); i_bready[s] = 0;
endtask

task automatic send_read(input int s, address, beats, input bit refused);
  int start, beat;
  @(negedge source_clk[s]);
  i_araddr[s] = address; i_arlen[s] = beats - 1; i_arid[s] = 2'd2;
  i_arvalid[s] = 1;
  do source_edge(s); while (!i_arready[s]);
  start = main_cycle;
  @(negedge source_clk[s]); i_arvalid[s] = 0;
  for (beat = 0; beat < beats; beat++) begin
    repeat (2) @(negedge source_clk[s]);
    while (i_rvalid[s] !== 1) @(negedge source_clk[s]);
    if (i_rid[s] !== 2'd2 || i_rlast[s] !== (beat == beats-1) ||
        i_rdata[s] !== (refused ? 32'd0 : data_word(address + 4*beat)) ||
        (refused ? i_rresp[s][1] !== 1 : i_rresp[s] !== 0))
      $fatal(1, "ASSERT_FAIL:QOS_SOURCE_R source=%0d addr=%h beat=%0d id=%h last=%b data=%h resp=%h",
             s, address, beat, i_rid[s], i_rlast[s], i_rdata[s], i_rresp[s]);
    i_rready[s] = 1;
    source_edge(s);
    @(negedge source_clk[s]); i_rready[s] = 0;
  end
  $display("CYCLES R %0d %h %0d", s, address, main_cycle-start);
endtask

int aw_count[2], ar_count[2], w_count[2];
generate for (genvar g = 0; g < TARGETS; g++) begin : target
  int write_addr, write_len, read_addr, read_len;
  int write_beat, read_beat;
  bit write_open, read_open, b_taken, r_taken, write_end;
  reg [3:0] write_id, read_id;
  assign t_bresp[g] = 0;
  assign t_rresp[g] = 0;

  initial begin
    aw_count[g] = 0;
    ar_count[g] = 0;
    w_count[g] = 0;
  end

  always @(posedge clk_b) if (reset_n) begin
    if (t_awvalid[g] && t_awready[g]) begin
      write_open <= 1;
      write_addr <= t_awaddr[g]; write_len <= t_awlen[g];
      write_beat <= 0;
      write_id <= t_awid[g];
      aw_count[g] <= aw_count[g]+1;
      if (t_awqos[g] !== 4'd1) $fatal(1, "ASSERT_FAIL:QOS_TARGET_AW");
      if (g == 0 && (t_awaddr[g] !== 'h100 || t_awlen[g] !== BEATS/WORDS-1 ||
                     t_awsize[g] !== $clog2(WIDTH/8)))
        $fatal(1, "ASSERT_FAIL:QOS_TARGET_AW_SHAPE");
    end
    b_taken <= t_bvalid[g] && t_bready[g];
    r_taken <= t_rvalid[g] && t_rready[g];
    write_end <= 0;
    if (t_wvalid[g] && t_wready[g]) begin
      for (int lane = 0; lane < WORDS; lane++)
        if (t_wdata[g][32*lane+:32] !== data_word(write_addr + 4*(WORDS*write_beat+lane)))
          $fatal(1, "ASSERT_FAIL:QOS_TARGET_W_DATA");
      if (t_wstrb[g] !== {WIDTH/8{1'b1}} || t_wlast[g] !== (write_beat == write_len))
        $fatal(1, "ASSERT_FAIL:QOS_TARGET_W_SHAPE");
      w_count[g] <= w_count[g]+1;
      write_beat <= write_beat+1;
      if (t_wlast[g]) begin write_end <= 1; write_open <= 0; end
    end
    if (t_arvalid[g] && t_arready[g]) begin
      read_open <= 1;
      read_addr <= t_araddr[g]; read_len <= t_arlen[g];
      read_beat <= 0;
      read_id <= t_arid[g];
      ar_count[g] <= ar_count[g]+1;
      if (t_arqos[g] !== (t_araddr[g] == 'h600 ? 4'd2 :
                          MARKER && t_araddr[g] == 'h400 ? 4'd1 : 4'd7))
        $fatal(1, "ASSERT_FAIL:QOS_TARGET_AR");
      if (g == 0 && (t_arlen[g] !== 4/WORDS-1 || t_arsize[g] !== $clog2(WIDTH/8)))
        $fatal(1, "ASSERT_FAIL:QOS_TARGET_AR_SHAPE");
    end
    if (t_rvalid[g] && t_rready[g]) begin
      if (t_rlast[g]) read_open <= 0;
      else read_beat <= read_beat + 1;
    end
  end

  always @(negedge clk_b) begin
    t_awready[g] = reset_n && !write_open;
    t_wready[g] = reset_n && write_open && !hold_write && dest_cycle % 3 != 0;
    t_arready[g] = reset_n && !read_open && dest_cycle % 3 != 0;
    if (b_taken) t_bvalid[g] = 0;
    if (write_end) begin
      t_bvalid[g] = 1;
      t_bid[g] = write_id;
    end
    if (r_taken) t_rvalid[g] = 0;
    if (read_open && release_read && !t_rvalid[g]) begin
      t_rvalid[g] = 1;
      t_rid[g] = read_id;
      t_rlast[g] = read_beat == read_len;
      for (int lane = 0; lane < WORDS; lane++)
        t_rdata[g][32*lane+:32] = data_word(read_addr + 4*(WORDS*read_beat+lane));
    end
  end
end endgenerate

wire [2:0] queued = @COUNT@;
wire [6:0] stalled_inherited_level = @FORWARD@;
initial begin
  test_mode = $test$plusargs("ungated");
  #1 reset_n = 1;
  #1 reset_n = 0;
  repeat (8) @(negedge clk_b);
  reset_n = 1;
  repeat (12) @(negedge clk_b);
  if (MARKER) begin
    release_read = 1;
    send_read(1, 'h800, 4, 0);
    release_read = 0;
  end
  fork
    send_write(0, 'h100, BEATS, 0);
    begin
      wait (aw_count[0] == 1 && queued == 2);
      if (stalled_inherited_level[6] !== 0) $fatal(1, "ASSERT_FAIL:QOS_INHERITED_LEVEL_SETUP");
      fork
        send_read(1, 'h400, 4, 0);
        send_read(2, 'h600, 4, 0);
        begin
          repeat (24) @(negedge clk_b);
          if (MARKER) begin
            if (stalled_inherited_level[6] !== 0) $fatal(1, "ASSERT_FAIL:QOS_BUDGET_SETUP");
            repeat (160) @(negedge clk_b);
          end
          if (queued !== 2 || stalled_inherited_level[6] !== 1 || w_count[0] != 0)
            $fatal(1, "ASSERT_FAIL:QOS_WAITING_INHERITED_LEVEL");
          hold_write = 0;
          repeat (10) @(negedge clk_b);
          release_read = 1;
        end
      join
    end
  join
  if (aw_count[0] != 1 || ar_count[0] != 2 + MARKER || w_count[0] != BEATS/WORDS)
    $fatal(1, "ASSERT_FAIL:QOS_TARGET_COUNT");
  if (MODE != 0) begin
    send_write(0, 'h10200, 1, MODE == 1);
    send_read(1, 'h10400, 1, MODE == 2);
    if (aw_count[1] != (MODE == 2) || ar_count[1] != (MODE == 1))
      $fatal(1, "ASSERT_FAIL:QOS_ONE_DIRECTION_TARGET");
  end
  $display("CHECK_PASS qos_endpoint_combinations");
  $finish;
end
initial begin
  #20000;
  $fatal(1, "ASSERT_FAIL:QOS_TIMEOUT");
end
endmodule
