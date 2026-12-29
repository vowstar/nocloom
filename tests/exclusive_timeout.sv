`timescale 1ns/1ps
module tb;
PORTS
  DUT dut (.*);
  always #5 clk_main = !clk_main;

  localparam TARGET = USE_TARGET, SHARED = SHARED_ID;
  localparam OKAY = 2'b00, EXOKAY = 2'b01, SLVERR = 2'b10;
  localparam [31:0] ADDRESS = 'h80, ORIGINAL = 'h1234, UPDATE = 'hbeef;
  integer beats, good, received, other, replies;
  reg [1:0] expected_b;
  reg [31:0] memory, read_id;
  reg allow_write, held_aw;

  always @(posedge clk_main) begin
    if (reset_n) begin
      if (nl_t_t0_wvalid && nl_t_t0_wready) begin
        for (integer lane = 0; lane < 4; lane = lane + 1)
          if (nl_t_t0_wstrb[lane])
            memory[8*lane +: 8] = nl_t_t0_wdata[8*lane +: 8];
      end
      if (!allow_write && (nl_t_t0_awvalid || nl_t_t0_wvalid))
        $fatal(1, "ASSERT_FAIL new write reached target after timeout");
      if (held_aw && (nl_t_t0_awvalid !== 1 || nl_t_t0_awaddr !== ADDRESS ||
                      nl_t_t0_awid !== read_id || nl_t_t0_awlock !== TARGET))
        $fatal(1, "ASSERT_FAIL offered write address changed");
      if (nl_i_s0_rvalid && nl_i_s0_rready) begin
        if (received >= beats || nl_i_s0_rid !== 1 ||
            nl_i_s0_rlast !== (received == beats - 1) ||
            nl_i_s0_rresp !== (received < good ? EXOKAY : SLVERR) ||
            nl_i_s0_rdata !== (received < good ? ORIGINAL : 0))
          $fatal(1, "ASSERT_FAIL read beat %0d response %0d", received, nl_i_s0_rresp);
        received = received + 1;
      end
      if (nl_i_s1_rvalid && nl_i_s1_rready) begin
        if (other != 0 || nl_i_s1_rid !== 1 || nl_i_s1_rlast !== 1 ||
            nl_i_s1_rresp !== SLVERR)
          $fatal(1, "ASSERT_FAIL second owner's read");
        other = other + 1;
      end
      if (nl_i_s0_bvalid && nl_i_s0_bready) begin
        if (replies != 0 || nl_i_s0_bid !== 1 || nl_i_s0_bresp !== expected_b ||
            nl_t_t0_timed_out !== 1)
          $fatal(1, "ASSERT_FAIL write response %0d expected %0d", nl_i_s0_bresp, expected_b);
        replies = replies + 1;
      end
    end
  end

  task automatic start_read(input integer count, input integer successful);
    begin
      @(negedge clk_main);
      reset_n = 0;
      held_aw = 0;
      allow_write = 0;
      memory = ORIGINAL;
      received = 0;
      other = 0;
      replies = 0;
      expected_b = SLVERR;
      beats = count;
      good = successful;
      nl_t_t0_arready = 0;
      nl_t_t0_awready = 0;
      nl_t_t0_wready = 0;
      nl_i_s0_arlen = count - 1;
      nl_i_s0_awlen = count - 1;
      repeat (6) @(negedge clk_main);
      reset_n = 1;
      repeat (6) @(negedge clk_main);
      nl_i_s0_arvalid = 1;
      do @(posedge clk_main); while (!nl_i_s0_arready);
      @(negedge clk_main);
      nl_i_s0_arvalid = 0;
      while (!nl_t_t0_arvalid) @(negedge clk_main);
      if (nl_t_t0_timed_out !== 0 || nl_t_t0_araddr !== ADDRESS ||
          nl_t_t0_arlen !== count - 1 || nl_t_t0_arlock !== TARGET)
        $fatal(1, "ASSERT_FAIL target read address");
      read_id = nl_t_t0_arid;
    end
  endtask

  task automatic take_address;
    begin
      nl_t_t0_arready = 1;
      @(posedge clk_main);
      if (nl_t_t0_arvalid !== 1 || nl_t_t0_arid !== read_id ||
          nl_t_t0_araddr !== ADDRESS || nl_t_t0_arlock !== TARGET ||
          nl_t_t0_arlen !== beats - 1)
        $fatal(1, "ASSERT_FAIL pending read address changed");
      @(negedge clk_main);
      nl_t_t0_arready = 0;
    end
  endtask

  task automatic answer(input integer first, input integer limit);
    integer i;
    begin
      for (i = first; i < limit; i = i + 1) begin
        nl_t_t0_rid = read_id;
        nl_t_t0_rdata = memory;
        nl_t_t0_rresp = TARGET ? EXOKAY : OKAY;
        nl_t_t0_rlast = i == beats - 1;
        nl_t_t0_rvalid = 1;
        do @(posedge clk_main); while (!nl_t_t0_rready);
        @(negedge clk_main);
        nl_t_t0_rvalid = 0;
      end
    end
  endtask

  task automatic write_request;
    integer i;
    begin
      fork
        begin
          nl_i_s0_awvalid = 1;
          do @(posedge clk_main); while (!nl_i_s0_awready);
          @(negedge clk_main);
          nl_i_s0_awvalid = 0;
        end
        begin
          for (i = 0; i < beats; i = i + 1) begin
            nl_i_s0_wvalid = 1;
            nl_i_s0_wlast = i == beats - 1;
            do @(posedge clk_main); while (!nl_i_s0_wready);
            @(negedge clk_main);
            nl_i_s0_wvalid = 0;
          end
        end
      join
    end
  endtask

  task automatic after_timeout(input bit late_address, input bit replace_owner);
    begin
      if (!late_address) take_address();
      answer(0, good);
      while (received != beats) @(negedge clk_main);
      if (replace_owner) begin
        nl_i_s1_arvalid = 1;
        do @(posedge clk_main); while (!nl_i_s1_arready);
        @(negedge clk_main);
        nl_i_s1_arvalid = 0;
        while (!nl_t_t0_arvalid) @(negedge clk_main);
        if (TARGET && ((nl_t_t0_arid == read_id) !== SHARED))
          $fatal(1, "ASSERT_FAIL owner ID mapping");
        read_id = nl_t_t0_arid;
        take_address();
        while (other != 1) @(negedge clk_main);
      end
      if (SHARED && (good < beats || replace_owner)) expected_b = OKAY;
      if (nl_t_t0_timed_out !== 1) $fatal(1, "ASSERT_FAIL missing timeout");
      nl_t_t0_awready = 1;
      nl_t_t0_wready = 1;
      write_request();
      while (!replies) @(negedge clk_main);
      if (late_address) take_address();
      answer(replace_owner ? 0 : good, beats);
      repeat (40) @(negedge clk_main);
      if (memory !== ORIGINAL) $fatal(1, "ASSERT_FAIL unexpected update");
    end
  endtask

  task automatic ordinary_read_timeout;
    begin
      start_read(1, 1);
      take_address();
      answer(0, 1);
      while (received != beats) @(negedge clk_main);
      nl_i_s1_arlock = 0;
      nl_i_s1_arvalid = 1;
      do @(posedge clk_main); while (!nl_i_s1_arready);
      @(negedge clk_main);
      nl_i_s1_arvalid = 0;
      while (!nl_t_t0_arvalid) @(negedge clk_main);
      if (nl_t_t0_arlock !== 0) $fatal(1, "ASSERT_FAIL ordinary read lock");
      read_id = nl_t_t0_arid;
      nl_t_t0_arready = 1;
      @(posedge clk_main);
      @(negedge clk_main);
      nl_t_t0_arready = 0;
      nl_i_s1_arlock = 1;
      while (other != 1) @(negedge clk_main);
      if (nl_t_t0_timed_out !== 1) $fatal(1, "ASSERT_FAIL missing ordinary timeout");
      nl_t_t0_awready = 1;
      nl_t_t0_wready = 1;
      write_request();
      while (!replies) @(negedge clk_main);
      answer(0, 1);
      repeat (40) @(negedge clk_main);
      if (memory !== ORIGINAL) $fatal(1, "ASSERT_FAIL unexpected ordinary update");
    end
  endtask

  task automatic offered_write;
    begin
      start_read(1, 1);
      take_address();
      answer(0, 1);
      while (!received) @(negedge clk_main);
      allow_write = 1;
      fork
        write_request();
        begin
          while (!nl_t_t0_awvalid) @(negedge clk_main);
          if (nl_t_t0_timed_out !== 0) $fatal(1, "ASSERT_FAIL late offer");
          held_aw = 1;
          while (!replies) @(negedge clk_main);
          nl_t_t0_awready = 1;
          @(negedge clk_main);
          held_aw = 0;
          nl_t_t0_awready = 0;
          nl_t_t0_wready = 1;
          do @(posedge clk_main); while (!nl_t_t0_wvalid);
          if (nl_t_t0_wstrb !== 4'hf || nl_t_t0_wlast !== 1)
            $fatal(1, "ASSERT_FAIL invalid late data");
          @(negedge clk_main);
          nl_t_t0_wready = 0;
          nl_t_t0_bid = read_id;
          nl_t_t0_bresp = TARGET ? EXOKAY : OKAY;
          nl_t_t0_bvalid = 1;
          do @(posedge clk_main); while (!nl_t_t0_bready);
          @(negedge clk_main);
          nl_t_t0_bvalid = 0;
        end
      join
      repeat (40) @(negedge clk_main);
      if (memory !== UPDATE) $fatal(1, "ASSERT_FAIL missing late update");
    end
  endtask

  initial begin
INIT
    nl_i_s0_araddr = ADDRESS;
    nl_i_s1_araddr = ADDRESS;
    nl_i_s0_awaddr = ADDRESS;
    nl_i_s0_arid = 1;
    nl_i_s1_arid = 1;
    nl_i_s0_awid = 1;
    nl_i_s0_arlock = 1;
    nl_i_s1_arlock = 1;
    nl_i_s0_awlock = 1;
    nl_i_s0_arsize = 2;
    nl_i_s1_arsize = 2;
    nl_i_s0_awsize = 2;
    nl_i_s0_arburst = 1;
    nl_i_s1_arburst = 1;
    nl_i_s0_awburst = 1;
    nl_i_s0_arcache = 2;
    nl_i_s1_arcache = 2;
    nl_i_s0_awcache = 2;
    nl_i_s0_rready = 1;
    nl_i_s1_rready = 1;
    nl_i_s0_bready = 1;
    nl_i_s0_wdata = UPDATE;
    nl_i_s0_wstrb = 'hf;

    start_read(1, 0);
    after_timeout(0, 0);
    start_read(1, 0);
    after_timeout(1, 0);
    start_read(4, 2);
    after_timeout(0, 0);
    start_read(1, 1);
    after_timeout(0, 1);
    ordinary_read_timeout();
    offered_write();
    $display("NOCLOOM_PASS exclusive timeout");
    $finish;
  end
  initial #100000 $fatal(1, "ASSERT_FAIL timeout waiting for handshake");
endmodule
