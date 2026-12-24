`timescale 1ns/1ps
module tb;
PORTS
  DUT dut (.*);
  always #5 clk_main = !clk_main;

  integer word_value, successes, commits, writes, stamp;
  integer w_delay, b_delay;
  reg [(1 << ID_WIDTH)-1:0] monitor;
  reg active, locked;
  reg [ID_WIDTH-1:0] id;
  reg [15:0] noise;

  // One word with a monitor per target ID. The monitor decides at the commit of the write.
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
      nl_t_t0_awready <= 0;
      w_delay = 1 + noise[2:0];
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
      if (!locked || monitor[id]) begin
        if (locked) begin
          if (nl_t_t0_wdata !== word_value + 1)
            $fatal(1, "ASSERT_FAIL lost update");
          commits = commits + 1;
          nl_t_t0_bresp <= 1;
        end
        word_value = nl_t_t0_wdata;
        monitor = 0;
      end
      writes = writes + 1;
      b_delay = 1 + noise[5:3];
    end
    if (b_delay > 0) begin
      b_delay = b_delay - 1;
      if (!b_delay) nl_t_t0_bvalid <= 1;
    end
    if (nl_t_t0_arvalid && nl_t_t0_arready) begin
      if (!nl_t_t0_arlock) $fatal(1, "ASSERT_FAIL missing lock");
      monitor[nl_t_t0_arid] = 1;
      nl_t_t0_arready <= 0;
      nl_t_t0_rvalid <= 1;
      nl_t_t0_rid <= nl_t_t0_arid;
      nl_t_t0_rresp <= 1;
      nl_t_t0_rlast <= 1;
      nl_t_t0_rdata <= word_value;
    end
  end

// SECTION
  // An owner of this port is the HMASTER value, which HAUSER repeats.
  task automatic access_SRC(input write, input exclusive, input [6:0] owner,
                            inout integer value, output integer status);
    @(negedge clk_main);
    nl_i_SRC_hsel = 1;
    nl_i_SRC_htrans = 2;
    nl_i_SRC_hsize = 2;
    nl_i_SRC_hprot = 3;
    nl_i_SRC_hwrite = write;
    nl_i_SRC_hmaster = owner;
    nl_i_SRC_hauser = owner;
    nl_i_SRC_hexcl = exclusive;
    do @(posedge clk_main); while (!nl_i_SRC_hreadyout);
    @(negedge clk_main);
    nl_i_SRC_hsel = 0;
    nl_i_SRC_htrans = 0;
    nl_i_SRC_hexcl = 0;
    nl_i_SRC_hwdata = value;
    do @(posedge clk_main); while (!nl_i_SRC_hreadyout);
    if (nl_i_SRC_hresp !== 0) $fatal(1, "ASSERT_FAIL error response");
    if (!write) value = nl_i_SRC_hrdata;
    status = nl_i_SRC_hexokay;
  endtask

// SECTION
  // An owner of this port is the AxID with the AxUSER value.
  task automatic access_SRC(input write, input exclusive, input [6:0] owner,
                            inout integer value, output integer status);
    @(negedge clk_main);
    nl_i_SRC_arid = owner[1:0];
    nl_i_SRC_awid = owner[1:0];
    nl_i_SRC_aruser = owner >> 2;
    nl_i_SRC_awuser = owner >> 2;
    nl_i_SRC_arsize = 2;
    nl_i_SRC_awsize = 2;
    nl_i_SRC_arburst = 1;
    nl_i_SRC_awburst = 1;
    nl_i_SRC_arcache = 2;
    nl_i_SRC_awcache = 2;
    nl_i_SRC_arlock = exclusive;
    nl_i_SRC_awlock = exclusive;
    nl_i_SRC_wdata = value;
    nl_i_SRC_wstrb = 15;
    nl_i_SRC_wlast = 1;
    nl_i_SRC_rready = 1;
    nl_i_SRC_bready = 1;
    nl_i_SRC_arvalid = !write;
    nl_i_SRC_awvalid = write;
    nl_i_SRC_wvalid = write;
    if (!write) begin
      do @(posedge clk_main); while (!nl_i_SRC_arready);
      @(negedge clk_main);
      nl_i_SRC_arvalid = 0;
      do @(posedge clk_main); while (!nl_i_SRC_rvalid);
      if (nl_i_SRC_rid !== owner[1:0]) $fatal(1, "ASSERT_FAIL read ID");
      value = nl_i_SRC_rdata;
      status = nl_i_SRC_rresp;
    end else begin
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
      if (nl_i_SRC_bid !== owner[1:0]) $fatal(1, "ASSERT_FAIL write ID");
      status = nl_i_SRC_bresp;
    end
    if (status !== 0 && status !== 1) $fatal(1, "ASSERT_FAIL error response");
  endtask

// SECTION
  task automatic reserve_SRC(input [6:0] owner, output integer value);
    integer status;
    access_SRC(0, 1, owner, value, status);
    if (status !== 1) $fatal(1, "ASSERT_FAIL exclusive read");
  endtask

  task automatic plain_SRC(input [6:0] owner);
    integer value, status;
    stamp = stamp + 1;
    value = stamp << 12;
    access_SRC(1, 0, owner, value, status);
    if (status !== 0) $fatal(1, "ASSERT_FAIL ordinary write");
  endtask

  task automatic update_SRC(input [6:0] owner, input integer value, output integer status);
    integer next;
    next = value + 1;
    access_SRC(1, 1, owner, next, status);
    successes = successes + status;
  endtask

  integer all_SRC [0:127];
  integer held_SRC [0:127];

  // Two owners of one port that differ only in the changing flag.
  task automatic directed_SRC(input [6:0] a, input [6:0] b);
    integer first, second, status, i;
    // Another owner writes and reads the word again. The first pair is stale.
    reserve_SRC(a, first);
    plain_SRC(b);
    reserve_SRC(b, second);
    update_SRC(a, first, status);
    if (status !== 0) $fatal(1, "ASSERT_FAIL stale owner succeeded");
    update_SRC(b, second, status);
    if (status !== 1) $fatal(1, "ASSERT_FAIL current owner refused");
    // A read of another owner alone leaves the first reservation in place.
    reserve_SRC(a, first);
    reserve_SRC(b, second);
    update_SRC(a, first, status);
    if (status !== 1) $fatal(1, "ASSERT_FAIL owner lost its reservation");
    update_SRC(b, second, status);
    if (status !== 0) $fatal(1, "ASSERT_FAIL second owner succeeded");
    // Every owner holds a reservation, so the table of a checked port has no
    // free entry where all flag values exist. One write ends all of them,
    // also the oldest one.
    for (i = 0; i < OWNERS; i = i + 1) begin
      reserve_SRC(i, first);
      all_SRC[i] = first;
    end
    plain_SRC(b);
    first = word_value;
    for (i = 0; i < OWNERS; i = i + 1) begin
      update_SRC(i, all_SRC[i], status);
      if (status !== 0 || word_value !== first)
        $fatal(1, "ASSERT_FAIL reservation survived a write");
    end
    // The same after a read by the other owner only.
    reserve_SRC(a, first);
    plain_SRC(b);
    reserve_SRC(b, second);
    update_SRC(b, second, status);
    if (status !== 1) $fatal(1, "ASSERT_FAIL current owner refused");
    update_SRC(a, first, status);
    if (status !== 0) $fatal(1, "ASSERT_FAIL oldest reservation survived");
  endtask

  // Owners interleave their pairs at random and sometimes write without a pair.
  task automatic race_SRC(input integer seed);
    reg [127:0] holds;
    integer i, value, status;
    reg [6:0] owner;
    holds = 0;
    for (i = 0; i < 300; i = i + 1) begin
      repeat ($random(seed) & 3) @(posedge clk_main);
      // At most eight owners, so that pairs often complete.
      owner = $random(seed) & (OWNERS > 4 ? 7 : OWNERS - 1);
      if (owner[2]) owner = (OWNERS - 1) & {5'h17, owner[1:0]};
      if (($random(seed) & 7) == 0) plain_SRC(owner);
      else if (holds[owner]) begin
        update_SRC(owner, held_SRC[owner], status);
        holds[owner] = 0;
      end else begin
        reserve_SRC(owner, value);
        held_SRC[owner] = value;
        holds[owner] = 1;
      end
    end
  endtask

// SECTION
  initial begin
INIT
    nl_t_t0_arready = 1;
    nl_t_t0_awready = 1;
    word_value = 0;
    successes = 0;
    commits = 0;
    writes = 0;
    stamp = 0;
    w_delay = 0;
    b_delay = 0;
    monitor = 0;
    active = 0;
    locked = 0;
    noise = 16'h5a19;
    repeat (5) @(negedge clk_main);
    reset_n = 1;
    repeat (5) @(negedge clk_main);
    DIRECTED
    fork
      RACES
    join
    if (successes != commits) $fatal(1, "ASSERT_FAIL success reports");
    if (successes < 12) $fatal(1, "ASSERT_FAIL too few successes");
    $display("NOCLOOM_PASS exclusive owners, %0d successes, %0d writes", successes, writes);
    $finish;
  end
  initial #2000000 $fatal(1, "ASSERT_FAIL progress");
endmodule
