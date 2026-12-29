`timescale 1ns/1ps

module tb;
PORTS
  DUT dut (.*);
  always #5 clk_main = !clk_main;

  localparam BEATS = 2;
  localparam [31:0] A = 32'h100, B = 32'h200;

  // Two words. The write address can wait while the write data runs, so
  // write data can arrive before its address. A write changes its word only
  // with every strobe of the access set, and no write sets a part of them.
  reg [31:0] word [0:1];
  integer aw_hold, aw_wait, target_writes, read_left, strobes;
  reg write_first;
  reg [31:0] write_value;
  reg [31:0] address_value [0:7], beat_value [0:63];
  reg address_id [0:7], beat_last [0:63];
  integer beat_strobes [0:63];
  integer address_in, address_out, beat_in, beat_out, lane;

  always @(posedge clk_main) if (reset_n) begin
    if (nl_t_t0_bvalid && nl_t_t0_bready) nl_t_t0_bvalid <= 0;
    if (nl_t_t0_rvalid && nl_t_t0_rready) begin
      if (read_left == 0) nl_t_t0_rvalid <= 0;
      else begin
        read_left = read_left - 1;
        nl_t_t0_rlast <= read_left == 0;
      end
    end
    if (nl_t_t0_arvalid && nl_t_t0_arready) begin
      read_left = nl_t_t0_arlen;
      nl_t_t0_arready <= 0;
      nl_t_t0_rvalid <= 1;
      nl_t_t0_rid <= nl_t_t0_arid;
      nl_t_t0_rresp <= 0;
      nl_t_t0_rlast <= nl_t_t0_arlen == 0;
      nl_t_t0_rdata <= {4{word[nl_t_t0_araddr[9]]}};
    end else if (nl_t_t0_arvalid && !nl_t_t0_rvalid) nl_t_t0_arready <= 1;
    if (nl_t_t0_awvalid && nl_t_t0_awready) begin
      address_id[address_in % 8] = nl_t_t0_awid;
      address_value[address_in % 8] = nl_t_t0_awaddr;
      address_in = address_in + 1;
      aw_wait = aw_hold;
      nl_t_t0_awready <= aw_hold == 0;
    end else if (!nl_t_t0_awready) begin
      if (aw_wait == 0) nl_t_t0_awready <= 1;
      else if (nl_t_t0_awvalid) aw_wait = aw_wait - 1;
    end
    if (nl_t_t0_wvalid && nl_t_t0_wready) begin
      beat_strobes[beat_in % 64] = 0;
      beat_value[beat_in % 64] = 0;
      for (lane = 4 * WORDS - 1; lane >= 0; lane = lane - 1)
        if (nl_t_t0_wstrb[lane]) begin
          beat_strobes[beat_in % 64] = beat_strobes[beat_in % 64] + 1;
          beat_value[beat_in % 64] = nl_t_t0_wdata[32*(lane/4) +: 32];
        end
      beat_last[beat_in % 64] = nl_t_t0_wlast;
      beat_in = beat_in + 1;
    end
    // One beat a cycle joins the oldest address. The last beat needs the
    // response channel.
    if (address_in != address_out && beat_in != beat_out &&
        !(beat_last[beat_out % 64] && nl_t_t0_bvalid)) begin
      if (write_first) begin
        write_value = beat_value[beat_out % 64];
        strobes = 0;
      end
      write_first = 0;
      strobes = strobes + beat_strobes[beat_out % 64];
      if (beat_last[beat_out % 64]) begin
        if (strobes != 0 && strobes != 4 * BEATS)
          $fatal(1, "ASSERT_FAIL write with a part of its data, %0d strobes", strobes);
        if (strobes != 0) begin
          word[address_value[address_out % 8][9]] = write_value;
          target_writes = target_writes + 1;
        end
        write_first = 1;
        nl_t_t0_bid <= address_id[address_out % 8];
        address_out = address_out + 1;
        nl_t_t0_bresp <= 0;
        nl_t_t0_bvalid <= 1;
      end
      beat_out = beat_out + 1;
    end
  end

// SOURCE
  task automatic read_SRC(input [31:0] address, output integer value, output integer status);
    integer beat;
    @(negedge clk_main);
    nl_i_SRC_araddr = address;
    nl_i_SRC_arvalid = 1;
    do @(posedge clk_main); while (!nl_i_SRC_arready);
    @(negedge clk_main);
    nl_i_SRC_arvalid = 0;
    for (beat = 0; beat < BEATS; beat = beat + 1) begin
      do @(posedge clk_main); while (!nl_i_SRC_rvalid);
      if (nl_i_SRC_rresp[1] !== 0 || nl_i_SRC_rlast !== (beat == BEATS - 1))
        $fatal(1, "ASSERT_FAIL read");
      if (beat == 0) begin
        value = nl_i_SRC_rdata;
        status = nl_i_SRC_rresp;
      end
    end
  endtask

  task automatic write_SRC(input exclusive, input [31:0] address, input integer value,
                           output integer status);
    integer beat;
    @(negedge clk_main);
    nl_i_SRC_awlock = exclusive;
    nl_i_SRC_awaddr = address;
    nl_i_SRC_awvalid = 1;
    fork
      begin
        do @(posedge clk_main); while (!nl_i_SRC_awready);
        @(negedge clk_main);
        nl_i_SRC_awvalid = 0;
      end
      for (beat = 0; beat < BEATS; beat = beat + 1) begin
        nl_i_SRC_wdata = beat ? 0 : value;
        nl_i_SRC_wlast = beat == BEATS - 1;
        nl_i_SRC_wvalid = 1;
        do @(posedge clk_main); while (!nl_i_SRC_wready);
        @(negedge clk_main);
        nl_i_SRC_wvalid = 0;
      end
    join
    do @(posedge clk_main); while (!nl_i_SRC_bvalid);
    status = nl_i_SRC_bresp;
    if (status !== 0 && status !== 1) $fatal(1, "ASSERT_FAIL write response");
  endtask
// SOURCE

  // The target delays the address of an ordinary write of s1 to B, so that
  // write holds the address stage of the port and the first beat of the next
  // write enters before its address.
  task automatic hold_address(input integer hold);
    begin
      aw_hold = hold;
      aw_wait = hold;
      nl_t_t0_awready = 0;
    end
  endtask

  task automatic release_address(input integer held, input integer value);
    begin
      aw_hold = 0;
      aw_wait = 0;
      if (held !== 0 || word[1] !== value) $fatal(1, "ASSERT_FAIL held write");
      if (address_in != address_out || beat_in != beat_out)
        $fatal(1, "ASSERT_FAIL write address and data do not pair");
    end
  endtask

  // s0 holds the only reservation and starts its exclusive write of A. An
  // exclusive read of s1 takes the entry before the write address can follow.
  // The write has one result: EXOKAY with the new value, or OKAY and no change.
  task automatic taken_entry(input integer delay, input integer hold);
    integer old, other, status, held, read_status, late;
    read_s0(A, old, read_status);
    if (read_status !== 1) $fatal(1, "ASSERT_FAIL exclusive read of s0");
    hold_address(hold);
    fork
      write_s1(0, B, 40 + delay, held);
      begin
        repeat (3) @(posedge clk_main);
        write_s0(1, A, old + 1, status);
      end
      begin
        repeat (3 + delay) @(posedge clk_main);
        read_s1(A, other, read_status);
      end
    join
    release_address(held, 40 + delay);
    if (word[0] !== (status ? old + 1 : old))
      $fatal(1, "ASSERT_FAIL response %0d and memory disagree, entry taken after %0d cycles, address held %0d",
             status, delay, hold);
    // A read of s1 before the write of s0 changed A is no reservation of the new value.
    write_s1(1, A, old + 100, late);
    if (status === 1 && other === old && late !== 0)
      $fatal(1, "ASSERT_FAIL exclusive write after a change, delay %0d", delay);
    if (word[0] !== (late ? old + 100 : status ? old + 1 : old))
      $fatal(1, "ASSERT_FAIL response %0d and memory disagree after the entry was taken", late);
  endtask

  // s0 has no reservation and starts an exclusive write of A. Its own
  // exclusive read of A takes the entry before the write address can follow.
  task automatic new_entry(input integer delay, input integer hold);
    integer old, other, status, held, read_status, late;
    read_s1(A, old, read_status);
    if (read_status !== 1) $fatal(1, "ASSERT_FAIL exclusive read of s1");
    hold_address(hold);
    fork
      write_s1(0, B, 80 + delay, held);
      begin
        repeat (3) @(posedge clk_main);
        write_s0(1, A, old + 1, status);
      end
      begin
        repeat (3 + delay) @(posedge clk_main);
        read_s0(A, other, read_status);
      end
    join
    release_address(held, 80 + delay);
    if (word[0] !== (status ? old + 1 : old))
      $fatal(1, "ASSERT_FAIL response %0d and memory disagree, entry made after %0d cycles, address held %0d",
             status, delay, hold);
    write_s0(1, A, old + 200, late);
    if (status === 1 && other === old && late !== 0)
      $fatal(1, "ASSERT_FAIL exclusive write after a change, delay %0d", delay);
    if (word[0] !== (late ? old + 200 : status ? old + 1 : old))
      $fatal(1, "ASSERT_FAIL response %0d and memory disagree after the entry was made", late);
  endtask

  integer delay, address_hold;
  initial begin
INIT
    nl_i_s0_rready = 1;
    nl_i_s1_rready = 1;
    nl_i_s0_bready = 1;
    nl_i_s1_bready = 1;
    nl_i_s0_arlock = 1;
    nl_i_s1_arlock = 1;
    nl_i_s0_arlen = BEATS - 1;
    nl_i_s1_arlen = BEATS - 1;
    nl_i_s0_awlen = BEATS - 1;
    nl_i_s1_awlen = BEATS - 1;
    nl_i_s0_arsize = 2;
    nl_i_s1_arsize = 2;
    nl_i_s0_awsize = 2;
    nl_i_s1_awsize = 2;
    nl_i_s0_arburst = 1;
    nl_i_s1_arburst = 1;
    nl_i_s0_awburst = 1;
    nl_i_s1_awburst = 1;
    nl_i_s0_wstrb = 15;
    nl_i_s1_wstrb = 15;
    nl_t_t0_awready = 1;
    nl_t_t0_wready = 1;
    word[0] = 7;
    word[1] = 9;
    aw_hold = 0;
    aw_wait = 0;
    target_writes = 0;
    read_left = 0;
    write_first = 1;
    address_in = 0;
    address_out = 0;
    beat_in = 0;
    beat_out = 0;
    repeat (5) @(negedge clk_main);
    reset_n = 1;
    for (address_hold = 3; address_hold <= 39; address_hold = address_hold + 12)
      for (delay = 0; delay < 24; delay = delay + 2) begin
        taken_entry(delay, address_hold);
        new_entry(delay, address_hold);
      end
    $display("NOCLOOM_PASS exclusive first beat, %0d writes at the target", target_writes);
    $finish;
  end

  initial #400000 $fatal(1, "ASSERT_FAIL progress");
endmodule
