`timescale 1ns/1ps
module tb;
PORTS
  DUT dut (.*);
  always #5 clk_main = !clk_main;
  localparam BEATS = 2;
  localparam [31:0] A = 32'h100, B = 32'h200;

  // Two words and one monitor per target ID. A monitor keeps the address of
  // its read. The read address, the read data and the write address can wait
  // while the other channels run. Write data can arrive before its address.
  reg [31:0] word [0:1];
  reg [1:0] monitor;
  reg [31:0] monitor_address [0:1];
  integer ar_hold, ar_wait, r_hold, r_wait, aw_hold, aw_wait;
  integer target_reads, target_writes, read_left;
  reg read_pending, write_first;
  reg [31:0] write_value;
  // Write addresses and write beats that the target has taken.
  reg address_id [0:7], address_lock [0:7], beat_last [0:63];
  reg [31:0] address_value [0:7], beat_value [0:63];
  integer address_in, address_out, beat_in, beat_out, alone;
  always @(posedge clk_main) if (reset_n) begin
    if (nl_t_t0_bvalid && nl_t_t0_bready) nl_t_t0_bvalid <= 0;
    if (nl_t_t0_rvalid && nl_t_t0_rready) begin
      if (read_left == 0) nl_t_t0_rvalid <= 0;
      else begin
        read_left = read_left - 1;
        nl_t_t0_rlast <= read_left == 0;
      end
    end
    if (read_pending) begin
      if (r_wait == 0) begin
        read_pending = 0;
        nl_t_t0_rvalid <= 1;
      end else r_wait = r_wait - 1;
    end
    if (nl_t_t0_arvalid && nl_t_t0_arready) begin
      if (nl_t_t0_arlock) begin
        monitor[nl_t_t0_arid] = 1;
        monitor_address[nl_t_t0_arid] = nl_t_t0_araddr;
      end
      target_reads = target_reads + 1;
      ar_wait = ar_hold;
      r_wait = r_hold;
      read_pending = 1;
      read_left = nl_t_t0_arlen;
      nl_t_t0_arready <= 0;
      nl_t_t0_rid <= nl_t_t0_arid;
      nl_t_t0_rresp <= nl_t_t0_arlock;
      nl_t_t0_rlast <= nl_t_t0_arlen == 0;
      nl_t_t0_rdata <= {4{word[nl_t_t0_araddr[9]]}};
    end else if (nl_t_t0_arvalid && !nl_t_t0_rvalid && !read_pending) begin
      if (ar_wait == 0) nl_t_t0_arready <= 1;
      else ar_wait = ar_wait - 1;
    end
    if (nl_t_t0_awvalid && nl_t_t0_awready) begin
      address_id[address_in % 8] = nl_t_t0_awid;
      address_lock[address_in % 8] = nl_t_t0_awlock;
      address_value[address_in % 8] = nl_t_t0_awaddr;
      address_in = address_in + 1;
      aw_wait = aw_hold;
      nl_t_t0_awready <= aw_hold == 0;
    end else if (!nl_t_t0_awready) begin
      if (aw_wait == 0) nl_t_t0_awready <= 1;
      else if (nl_t_t0_awvalid) aw_wait = aw_wait - 1;
    end
    if (nl_t_t0_wvalid && nl_t_t0_wready) begin
      beat_value[beat_in % 64] = nl_t_t0_wdata[31:0];
      beat_last[beat_in % 64] = nl_t_t0_wlast;
      beat_in = beat_in + 1;
    end
    // A write address gets its data in a bounded time.
    if (address_in != address_out && beat_in == beat_out) begin
      alone = alone + 1;
      if (alone > 400) $fatal(1, "ASSERT_FAIL write address without its data");
    end else alone = 0;
    // One beat a cycle joins the oldest address. The last beat needs the
    // response channel.
    if (address_in != address_out && beat_in != beat_out &&
        !(beat_last[beat_out % 64] && nl_t_t0_bvalid)) begin : join_beat
      reg id, lock;
      reg [31:0] address;
      id = address_id[address_out % 8];
      lock = address_lock[address_out % 8];
      address = address_value[address_out % 8];
      if (write_first) write_value = beat_value[beat_out % 64];
      write_first = 0;
      if (beat_last[beat_out % 64]) begin
        write_first = 1;
        address_out = address_out + 1;
        nl_t_t0_bid <= id;
        nl_t_t0_bresp <= 0;
        if (!lock || (monitor[id] && monitor_address[id] === address)) begin
          word[address[9]] = write_value;
          if (monitor[0] && monitor_address[0] === address) monitor[0] = 0;
          if (monitor[1] && monitor_address[1] === address) monitor[1] = 0;
          if (lock) nl_t_t0_bresp <= 1;
          target_writes = target_writes + 1;
        end
        nl_t_t0_bvalid <= 1;
      end
      beat_out = beat_out + 1;
    end
  end
// SOURCE
  reg address_taken_SRC, read_taken_SRC;

  task automatic read_SRC(input [31:0] address, output integer value);
    integer beat;
    @(negedge clk_main);
    nl_i_SRC_araddr = address;
    nl_i_SRC_arvalid = 1;
    do @(posedge clk_main); while (!nl_i_SRC_arready);
    read_taken_SRC = 1;
    @(negedge clk_main);
    nl_i_SRC_arvalid = 0;
    for (beat = 0; beat < BEATS; beat = beat + 1) begin
      do @(posedge clk_main); while (!nl_i_SRC_rvalid);
      if (nl_i_SRC_rresp !== 1 || nl_i_SRC_rlast !== (beat == BEATS - 1) || nl_i_SRC_rid !== 0)
        $fatal(1, "ASSERT_FAIL exclusive read");
      if (beat == 0) value = nl_i_SRC_rdata;
    end
  endtask

  // The write address goes first. early beats follow at once. The other
  // beats wait until the initiator has sent a later read, or for 16 cycles
  // where the network holds that read back.
  task automatic write_SRC(input exclusive, input [31:0] address, input integer value,
                           input integer early, input held, output integer status);
    integer beat, waited;
    @(negedge clk_main);
    nl_i_SRC_awlock = exclusive;
    nl_i_SRC_awaddr = address;
    nl_i_SRC_awvalid = 1;
    read_taken_SRC = 0;
    fork
      begin
        do @(posedge clk_main); while (!nl_i_SRC_awready);
        address_taken_SRC = 1;
        @(negedge clk_main);
        nl_i_SRC_awvalid = 0;
      end
      for (beat = 0; beat < BEATS; beat = beat + 1) begin
        if (held && beat == early) begin
          waited = 0;
          while (!read_taken_SRC && waited < 16) begin
            @(posedge clk_main);
            waited = waited + 1;
          end
          repeat (4) @(posedge clk_main);
        end
        @(negedge clk_main);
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
    if ((status !== 0 && status !== 1) || nl_i_SRC_bid !== 0)
      $fatal(1, "ASSERT_FAIL write response");
  endtask
// SOURCE

  // s0 reads A. s1 changes A and takes the shared target ID with a read of A.
  // s0 then starts its exclusive write of A, sends an exclusive read of B and
  // completes the write data last. The reservation of s0 is gone, and the one
  // that s1 left at the target is no reservation of s0.
  task automatic late_data(input integer early);
    integer old, other, unused, status;
    read_s0(A, old);
    write_s1(0, A, old + 1, 0, 0, status);
    if (status !== 0) $fatal(1, "ASSERT_FAIL ordinary write");
    read_s1(A, other);
    ar_hold = 24;
    ar_wait = 24;
    address_taken_s0 = 0;
    fork
      write_s0(1, A, old + 1, early, 1, status);
      begin
        wait (address_taken_s0);
        read_s0(B, unused);
      end
    join
    ar_hold = 0;
    ar_wait = 0;
    if (status !== 0 || word[0] !== other)
      $fatal(1, "ASSERT_FAIL write used the reservation of another owner, early beats %0d", early);
    // The port still serves complete sequences of both initiators.
    read_s1(A, other);
    write_s1(1, A, other + 1, 0, 0, status);
    if (status !== 1) $fatal(1, "ASSERT_FAIL sequence of s1");
    read_s0(A, other);
    write_s0(1, A, other + 1, 0, 0, status);
    if (status !== 1 || word[0] !== other + 1) $fatal(1, "ASSERT_FAIL sequence of s0");
  endtask

  // s1 holds the address stage of the port: the target delays the address
  // of its ordinary write of B. The exclusive read of s0 is in a slot when
  // the first beat of its exclusive write enters, and its answer ends before
  // the write address can follow. The write has one result for its data and
  // its address.
  task automatic held_address(input integer answer, input integer hold);
    integer old, other, unused, status, held;
    read_s0(A, old);
    write_s1(0, A, old + 1, 0, 0, status);
    if (status !== 0) $fatal(1, "ASSERT_FAIL ordinary write");
    read_s1(A, other);
    aw_hold = hold;
    aw_wait = hold;
    nl_t_t0_awready = 0;
    r_hold = answer;
    address_taken_s0 = 0;
    fork
      write_s1(0, B, 5, 0, 0, held);
      begin
        repeat (3) @(posedge clk_main);
        fork
          write_s0(1, A, old + 1, 0, 1, status);
          begin
            wait (address_taken_s0);
            read_s0(B, unused);
          end
        join
      end
    join
    aw_hold = 0;
    aw_wait = 0;
    r_hold = 0;
    if (held !== 0 || word[1] !== 5) $fatal(1, "ASSERT_FAIL held write");
    if (status !== 0 || word[0] !== other)
      $fatal(1, "ASSERT_FAIL write without a reservation, answer delay %0d, address held %0d",
             answer, hold);
    if (address_in != address_out || beat_in != beat_out)
      $fatal(1, "ASSERT_FAIL write address and data do not pair, answer delay %0d, address held %0d",
             answer, hold);
    read_s1(A, other);
    write_s1(1, A, other + 1, 0, 0, status);
    if (status !== 1) $fatal(1, "ASSERT_FAIL sequence of s1");
    read_s0(A, other);
    write_s0(1, A, other + 1, 0, 0, status);
    if (status !== 1 || word[0] !== other + 1) $fatal(1, "ASSERT_FAIL sequence of s0");
  endtask
  integer early_beats, answer_delay, address_hold;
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
    monitor = 0;
    ar_hold = 0;
    ar_wait = 0;
    target_reads = 0;
    target_writes = 0;
    r_hold = 0;
    r_wait = 0;
    aw_hold = 0;
    aw_wait = 0;
    read_pending = 0;
    write_first = 1;
    address_in = 0;
    address_out = 0;
    beat_in = 0;
    beat_out = 0;
    alone = 0;
    read_left = 0;
    address_taken_s0 = 0;
    address_taken_s1 = 0;
    read_taken_s0 = 0;
    read_taken_s1 = 0;
    repeat (5) @(negedge clk_main);
    reset_n = 1;
    for (early_beats = 0; early_beats < BEATS; early_beats = early_beats + 1)
      late_data(early_beats);
    for (address_hold = 12; address_hold <= 40; address_hold = address_hold + 14)
      for (answer_delay = 0; answer_delay < 36; answer_delay = answer_delay + 2)
        held_address(answer_delay, address_hold);
    $display("NOCLOOM_PASS exclusive read order, %0d reads and %0d writes at the target",
             target_reads, target_writes);
    $finish;
  end
  initial #400000 $fatal(1, "ASSERT_FAIL progress");
endmodule
