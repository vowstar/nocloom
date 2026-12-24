`timescale 1ns/1ps
module tb;
PORTS
  DUT dut (.*);
  always #5 clk_main = !clk_main;
  localparam EXPIRY = EXPIRES;

  integer word_value, successes, writes, reads, collisions;
  integer w_delay, b_delay, mode, directed;
  reg [1:0] monitor;
  reg active, id, locked, early_success;
  reg [15:0] noise;

  // A single word with a monitor per target ID. A write has a separate
  // address, commit and response phase. Reads can proceed in every phase.
  always @(posedge clk_main) if (reset_n) begin
    noise <= {noise[14:0], noise[15] ^ noise[13] ^ noise[12] ^ noise[10]};
    if (nl_t_t0_bvalid && nl_t_t0_bready) begin
      nl_t_t0_bvalid <= 0;
      nl_t_t0_awready <= 1;
      active = 0;
    end
    if (nl_t_t0_rvalid && nl_t_t0_rready) begin
      nl_t_t0_rvalid <= 0;
      nl_t_t0_arready <= 1;
    end
    if (nl_t_t0_awvalid && nl_t_t0_awready) begin
      active = 1;
      id = nl_t_t0_awid;
      locked = nl_t_t0_awlock;
      early_success = monitor[id];
      nl_t_t0_awready <= 0;
      w_delay = directed ? 48 : 1 + noise[2:0];
    end
    if (w_delay > 0) begin
      w_delay = w_delay - 1;
      if (!w_delay) nl_t_t0_wready <= 1;
    end
    if (nl_t_t0_wvalid && nl_t_t0_wready) begin
      if (!active || !nl_t_t0_wlast || nl_t_t0_wstrb !== 15)
        $fatal(1, "ASSERT_FAIL write framing");
      nl_t_t0_wready <= 0;
      nl_t_t0_bid <= id;
      nl_t_t0_bresp <= 0;
      if (!locked || (mode ? early_success : monitor[id])) begin
        if (nl_t_t0_wdata !== word_value + 1)
          $fatal(1, "ASSERT_FAIL lost update");
        word_value = word_value + 1;
        monitor = 0;
        if (locked) nl_t_t0_bresp <= 1;
      end
      writes = writes + 1;
      b_delay = directed ? 16 : 1 + noise[5:3];
    end
    if (b_delay > 0) begin
      b_delay = b_delay - 1;
      if (!b_delay) nl_t_t0_bvalid <= 1;
    end
    if (nl_t_t0_arvalid && nl_t_t0_arready) begin
      if (!nl_t_t0_arlock) $fatal(1, "ASSERT_FAIL missing lock");
      if (active && locked && nl_t_t0_arid == id)
        collisions = collisions + 1;
      reads = reads + 1;
      monitor[nl_t_t0_arid] = 1;
      nl_t_t0_arready <= 0;
      nl_t_t0_rvalid <= 1;
      nl_t_t0_rid <= nl_t_t0_arid;
      nl_t_t0_rresp <= 1;
      nl_t_t0_rlast <= 1;
      nl_t_t0_rdata <= word_value;
    end
  end

  // An address stays unchanged until its ready, also after the target failed.
  reg aw_waiting, ar_waiting, aw_lock, ar_lock;
  always @(posedge clk_main) begin
    if (reset_n && aw_waiting && (!nl_t_t0_awvalid || nl_t_t0_awlock !== aw_lock))
      $fatal(1, "ASSERT_FAIL waiting write address changed");
    if (reset_n && ar_waiting && (!nl_t_t0_arvalid || nl_t_t0_arlock !== ar_lock))
      $fatal(1, "ASSERT_FAIL waiting read address changed");
    aw_waiting <= reset_n && nl_t_t0_awvalid && !nl_t_t0_awready;
    ar_waiting <= reset_n && nl_t_t0_arvalid && !nl_t_t0_arready;
    aw_lock <= nl_t_t0_awlock;
    ar_lock <= nl_t_t0_arlock;
  end

// SOURCE
  // One read and one write that a failed target cannot answer.
  task automatic refused_SRC(input exclusive_write);
    @(negedge clk_main);
    nl_i_SRC_arlock = !exclusive_write;
    nl_i_SRC_awlock = exclusive_write;
    nl_i_SRC_arvalid = 1;
    nl_i_SRC_awvalid = 1;
    nl_i_SRC_wvalid = 1;
    fork
      begin
        do @(posedge clk_main); while (!nl_i_SRC_arready);
        @(negedge clk_main);
        nl_i_SRC_arvalid = 0;
      end
      begin
        do @(posedge clk_main); while (!nl_i_SRC_awready);
        @(negedge clk_main);
        nl_i_SRC_awvalid = 0;
      end
      begin
        do @(posedge clk_main); while (!nl_i_SRC_wready);
        @(negedge clk_main);
        nl_i_SRC_wvalid = 0;
      end
      begin
        do @(posedge clk_main); while (!nl_i_SRC_rvalid);
        if (nl_i_SRC_rresp !== 2) $fatal(1, "ASSERT_FAIL failed read");
      end
      begin
        do @(posedge clk_main); while (!nl_i_SRC_bvalid);
        if (nl_i_SRC_bresp !== 2) $fatal(1, "ASSERT_FAIL failed write");
      end
    join
  endtask

  task automatic read_SRC(input owner, output integer value);
    @(negedge clk_main);
    nl_i_SRC_aruser = owner;
    nl_i_SRC_arvalid = 1;
    do @(posedge clk_main); while (!nl_i_SRC_arready);
    @(negedge clk_main);
    nl_i_SRC_arvalid = 0;
    do @(posedge clk_main); while (!nl_i_SRC_rvalid);
    if (nl_i_SRC_rresp !== 1 || !nl_i_SRC_rlast || nl_i_SRC_rid !== 0)
      $fatal(1, "ASSERT_FAIL exclusive read");
    value = nl_i_SRC_rdata;
  endtask

  task automatic write_SRC(input exclusive, input owner, input integer value,
                           output integer status);
    @(negedge clk_main);
    nl_i_SRC_awlock = exclusive;
    nl_i_SRC_awuser = owner;
    nl_i_SRC_wdata = value;
    nl_i_SRC_awvalid = 1;
    nl_i_SRC_wvalid = 1;
    fork
      begin
        do @(posedge clk_main); while (!nl_i_SRC_awready);
        @(negedge clk_main);
        nl_i_SRC_awvalid = 0;
      end
      begin
        do @(posedge clk_main); while (!nl_i_SRC_wready);
        @(negedge clk_main);
        nl_i_SRC_wvalid = 0;
      end
    join
    do @(posedge clk_main); while (!nl_i_SRC_bvalid);
    status = nl_i_SRC_bresp;
    if ((status !== 0 && status !== 1) || nl_i_SRC_bid !== 0)
      $fatal(1, "ASSERT_FAIL write response");
    successes = successes + status;
  endtask

  task automatic count_SRC(input integer seed);
    integer value, status, i;
    reg owner;
    for (i = 0; i < 100; i = i + 1) begin
      repeat ($random(seed) & 3) @(posedge clk_main);
      owner = $random(seed) & 1;
      read_SRC(owner, value);
      repeat ($random(seed) & 7) @(posedge clk_main);
      write_SRC(1, owner, value + 1, status);
    end
  endtask
// SOURCE

  integer before_write, other, response;
  initial begin
INIT
    nl_i_s0_rready = 1;
    nl_i_s1_rready = 1;
    nl_i_s0_bready = 1;
    nl_i_s1_bready = 1;
    nl_i_s0_arlock = 1;
    nl_i_s1_arlock = 1;
    nl_i_s0_arsize = 2;
    nl_i_s1_arsize = 2;
    nl_i_s0_awsize = 2;
    nl_i_s1_awsize = 2;
    nl_i_s0_arburst = 1;
    nl_i_s1_arburst = 1;
    nl_i_s0_awburst = 1;
    nl_i_s1_awburst = 1;
    nl_i_s0_arcache = 2;
    nl_i_s1_arcache = 2;
    nl_i_s0_awcache = 2;
    nl_i_s1_awcache = 2;
    nl_i_s0_wstrb = 15;
    nl_i_s1_wstrb = 15;
    nl_i_s0_wlast = 1;
    nl_i_s1_wlast = 1;
    nl_t_t0_arready = 1;
    nl_t_t0_awready = 1;
    if (EXPIRY) begin
      // After one exclusive read the target accepts no address. Later requests
      // carry the other lock value.
      nl_t_t0_awready = 0;
      word_value = 0;
      reads = 0;
      monitor = 0;
      active = 0;
      w_delay = 0;
      b_delay = 0;
      directed = 1;
      noise = 16'h5a19;
      repeat (5) @(negedge clk_main);
      reset_n = 1;
      read_s0(0, before_write);
      @(negedge clk_main);
      nl_t_t0_arready = 0;
      refused_s0(1);
      refused_s1(0);
      repeat (20) @(negedge clk_main);
      if (!aw_waiting || !ar_waiting || !aw_lock || ar_lock)
        $fatal(1, "ASSERT_FAIL no address waits");
      $display("addresses stable after the target failed");
    end else for (mode = 0; mode < 2; mode = mode + 1) begin
      @(negedge clk_main);
      reset_n = 0;
      repeat (5) @(negedge clk_main);
      word_value = 0;
      successes = 0;
      writes = 0;
      reads = 0;
      collisions = 0;
      monitor = 0;
      active = 0;
      w_delay = 0;
      b_delay = 0;
      noise = 16'h5a19;
      directed = 1;
      reset_n = 1;
      // A second reader takes the shared ID before the first owner writes.
      // Its read sets the monitor again after the ordinary update.
      read_s0(0, before_write);
      write_s1(0, 0, before_write + 1, response);
      if (response !== 0) $fatal(1, "ASSERT_FAIL ordinary write");
      read_s1(0, other);
      write_s0(1, 0, before_write + 1, response);
      if (response !== 0 || writes != 1 || word_value != other)
        $fatal(1, "ASSERT_FAIL displaced reader wrote");
      write_s1(1, 0, other + 1, response);
      if (response !== 1 || writes != 2 || word_value != 2)
        $fatal(1, "ASSERT_FAIL current reader failed");
      $display("displaced reader refused, mode %0d", mode);
      read_s0(0, before_write);
      write_s1(0, 0, before_write + 1, response);
      if (response !== 0) $fatal(1, "ASSERT_FAIL ordinary write");
      fork
        write_s0(1, 0, before_write + 1, response);
        begin
          wait (active && locked);
          read_s1(0, other);
        end
      join
      if (response !== 0 || other !== 3 || collisions || writes != 4)
        $fatal(1, "ASSERT_FAIL target ID reused before B");
      // While its write waits, the initiator reads through the other target ID.
      // The first target ID still waits for B.
      read_s0(0, before_write);
      fork
        write_s0(1, 0, before_write + 1, response);
        begin
          wait (active && locked);
          read_s0(1, other);
          read_s1(0, other);
        end
      join
      if (response !== 1 || other !== before_write + 1 || collisions || writes != 5)
        $fatal(1, "ASSERT_FAIL target ID reused after another read");
      directed = 0;
      fork
        count_s0(177);
        count_s1(2539);
      join
      if (collisions || reads != 207 || successes < 2 || word_value != successes + 2)
        $fatal(1, "ASSERT_FAIL counter");
    end
    $display("NOCLOOM_PASS exclusive commit order");
    $finish;
  end
  initial #2000000 $fatal(1, "ASSERT_FAIL progress");
endmodule
