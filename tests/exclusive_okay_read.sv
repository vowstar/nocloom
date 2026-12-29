`timescale 1ns/1ps
module tb;
PORTS
  DUT dut (.*);
  always #5 clk_main = !clk_main;

  localparam SINGLE = SINGLE_INIT;
  localparam MULTI = MULTI_OUT;
  localparam [1:0] OKAY = 2'b00, EXOKAY = 2'b01, SLVERR = 2'b10, DECERR = 2'b11;

  // Target memory (0x100, 0x104, 0x200, 0x204) and symmetric exclusive monitor per target ID.
  reg [31:0] mem [0:3];
  reg [1:0] mon_valid;
  reg [31:0] mon_addr [0:1];
  reg [2:0] mon_size [0:1];
  reg [7:0] mon_len [0:1];
  reg [3:0] mon_cache [0:1];
  reg [2:0] mon_prot [0:1];

  // Read queue of up to 2 outstanding target ARs (supports interleaving and same-ID pairing).
  reg rq_valid [0:1];
  reg rq_id [0:1];
  reg rq_lock [0:1];
  reg [31:0] rq_addr [0:1];
  reg [2:0] rq_size [0:1];
  reg [7:0] rq_len [0:1];
  reg [7:0] rq_sent [0:1];
  reg [3:0] rq_cache [0:1];
  reg [2:0] rq_prot [0:1];
  reg rq_excl_ok [0:1];
  integer rq_count, r_turn, r_gap, r_wait;
  reg hold_until_two, interleave_en, override_en, override_excl_only;
  reg [1:0] ov_resp [0:3];
  reg [1:0] ov_norm_resp [0:3];
  reg r_active;
  integer r_cur_slot;

  // Target write queues (AW and W may arrive in either order).
  reg aw_id [0:7], aw_lock [0:7];
  reg [31:0] aw_addr [0:7];
  reg [2:0] aw_size [0:7];
  reg [7:0] aw_len [0:7];
  reg [3:0] aw_cache [0:7];
  reg [2:0] aw_prot [0:7];
  reg [31:0] w_data [0:31];
  reg w_last [0:31];
  integer aw_in, aw_out, w_in, w_out, aw_hold, aw_wait;
  integer target_reads, target_writes, alone;
  reg [31:0] cur_wdata [0:1];
  integer cur_wbeat;
  reg seen_cache0, seen_prot2;
  reg [1:0] seen_arids;
  reg last_arid;
  integer seen_ar_same_count;

  function automatic [1:0] word_idx(input [31:0] addr);
    word_idx = {addr[9], addr[2]};
  endfunction

  function automatic excl_supported(input [31:0] addr, input [2:0] size, input [7:0] len,
                                    input [3:0] cache, input [2:0] prot);
    excl_supported = (addr < 32'h200) && (size == 3'd2) && (len <= 8'd3) &&
                     (len <= 8'd1 || override_en || hold_until_two) &&
                     (cache == 4'b0010) && (prot[1] == 1'b0);
  endfunction

  function automatic [1:0] beat_rresp(input integer slot, input [7:0] beat);
    if (override_en && (!override_excl_only || rq_lock[slot]))
      beat_rresp = ov_resp[beat[1:0]];
    else if (override_en && !rq_lock[slot])
      beat_rresp = ov_norm_resp[beat[1:0]];
    else
      beat_rresp = (rq_lock[slot] && rq_excl_ok[slot]) ? EXOKAY : OKAY;
  endfunction

  // Write trigger shared by initiator task to hold W beats until R2 completes.
  reg release_w;

  always @(posedge clk_main) if (reset_n) begin
    if (nl_t_t0_bvalid && nl_t_t0_bready) nl_t_t0_bvalid <= 0;

    // R channel completion and next-beat scheduling.
    if (nl_t_t0_rvalid && nl_t_t0_rready) begin
      nl_t_t0_rvalid <= 0;
      r_active = 0;
      if (rq_sent[r_cur_slot] == rq_len[r_cur_slot]) begin
        rq_valid[r_cur_slot] = 0;
        rq_count = rq_count - 1;
        if (rq_valid[0] == 0 && rq_valid[1] == 1) begin
          rq_valid[0] = 1;
          rq_id[0] = rq_id[1];
          rq_lock[0] = rq_lock[1];
          rq_addr[0] = rq_addr[1];
          rq_size[0] = rq_size[1];
          rq_len[0] = rq_len[1];
          rq_sent[0] = rq_sent[1];
          rq_cache[0] = rq_cache[1];
          rq_prot[0] = rq_prot[1];
          rq_excl_ok[0] = rq_excl_ok[1];
          rq_valid[1] = 0;
          r_turn = 0;
        end
      end else begin
        rq_sent[r_cur_slot] = rq_sent[r_cur_slot] + 1;
        if (interleave_en && rq_count == 2)
          r_turn = 1 - r_cur_slot;
        else
          r_turn = 0;
      end
      r_wait = r_gap;
    end

    // Accept AR into rq[0..1].
    if (nl_t_t0_arvalid && nl_t_t0_arready) begin : take_ar
      integer dst;
      reg ok;
      dst = rq_valid[0] ? 1 : 0;
      ok = nl_t_t0_arlock && excl_supported(nl_t_t0_araddr, nl_t_t0_arsize, nl_t_t0_arlen,
                                            nl_t_t0_arcache, nl_t_t0_arprot);
      if (nl_t_t0_arcache == 4'b0000) seen_cache0 = 1;
      if (nl_t_t0_arprot == 3'b010) seen_prot2 = 1;
      seen_arids[nl_t_t0_arid] = 1;
      last_arid = nl_t_t0_arid;
      if (rq_count == 1 && rq_id[0] == nl_t_t0_arid)
        seen_ar_same_count = seen_ar_same_count + 1;
      if (ok && (!override_en || (ov_resp[0] == EXOKAY && ov_resp[1] == EXOKAY &&
                                  ov_resp[2] == EXOKAY && ov_resp[3] == EXOKAY))) begin
        mon_valid[nl_t_t0_arid] = 1;
        mon_addr[nl_t_t0_arid] = nl_t_t0_araddr;
        mon_size[nl_t_t0_arid] = nl_t_t0_arsize;
        mon_len[nl_t_t0_arid] = nl_t_t0_arlen;
        mon_cache[nl_t_t0_arid] = nl_t_t0_arcache;
        mon_prot[nl_t_t0_arid] = nl_t_t0_arprot;
      end
      rq_valid[dst] = 1;
      rq_id[dst] = nl_t_t0_arid;
      rq_lock[dst] = nl_t_t0_arlock;
      rq_addr[dst] = nl_t_t0_araddr;
      rq_size[dst] = nl_t_t0_arsize;
      rq_len[dst] = nl_t_t0_arlen;
      rq_sent[dst] = 0;
      rq_cache[dst] = nl_t_t0_arcache;
      rq_prot[dst] = nl_t_t0_arprot;
      rq_excl_ok[dst] = ok;
      rq_count = rq_count + 1;
      target_reads = target_reads + 1;
      if (rq_count == 2) hold_until_two = 0;
    end
    nl_t_t0_arready <= (rq_count < 2);

    // Launch next R beat if idle, not holding for two ARs, and gap elapsed.
    if (!nl_t_t0_rvalid && !r_active && rq_count > 0 && !hold_until_two) begin
      if (r_wait > 0) begin
        r_wait = r_wait - 1;
      end else begin : send_r
        integer pick;
        pick = (interleave_en && rq_count == 2) ? r_turn : 0;
        if (!rq_valid[pick]) pick = 0;
        r_cur_slot = pick;
        r_active = 1;
        nl_t_t0_rid <= rq_id[pick];
        nl_t_t0_rresp <= beat_rresp(pick, rq_sent[pick]);
        nl_t_t0_rlast <= (rq_sent[pick] == rq_len[pick]);
        nl_t_t0_rdata <= mem[word_idx(rq_addr[pick] + (rq_sent[pick] << rq_size[pick]))];
        nl_t_t0_rvalid <= 1;
      end
    end

    // AW and W acceptance.
    if (nl_t_t0_awvalid && nl_t_t0_awready) begin
      aw_id[aw_in % 8] = nl_t_t0_awid;
      aw_lock[aw_in % 8] = nl_t_t0_awlock;
      aw_addr[aw_in % 8] = nl_t_t0_awaddr;
      aw_size[aw_in % 8] = nl_t_t0_awsize;
      aw_len[aw_in % 8] = nl_t_t0_awlen;
      aw_cache[aw_in % 8] = nl_t_t0_awcache;
      aw_prot[aw_in % 8] = nl_t_t0_awprot;
      aw_in = aw_in + 1;
      aw_wait = aw_hold;
      nl_t_t0_awready <= (aw_hold == 0);
    end else if (!nl_t_t0_awready) begin
      if (aw_wait == 0) nl_t_t0_awready <= 1;
      else if (nl_t_t0_awvalid) aw_wait = aw_wait - 1;
    end

    if (nl_t_t0_wvalid && nl_t_t0_wready) begin
      w_data[w_in % 32] = nl_t_t0_wdata;
      w_last[w_in % 32] = nl_t_t0_wlast;
      w_in = w_in + 1;
    end

    if (aw_in != aw_out && w_in == w_out) begin
      alone = alone + 1;
      if (alone > 400) $fatal(1, "ASSERT_FAIL write address without data");
    end else alone = 0;

    if (aw_in != aw_out && w_in != w_out && !(w_last[w_out % 32] && nl_t_t0_bvalid)) begin : join_w
      reg id, lk, match;
      reg [31:0] ad;
      reg [2:0] sz, pr;
      reg [7:0] ln;
      reg [3:0] ca;
      id = aw_id[aw_out % 8];
      lk = aw_lock[aw_out % 8];
      ad = aw_addr[aw_out % 8];
      sz = aw_size[aw_out % 8];
      ln = aw_len[aw_out % 8];
      ca = aw_cache[aw_out % 8];
      pr = aw_prot[aw_out % 8];
      if (cur_wbeat < 2) cur_wdata[cur_wbeat] = w_data[w_out % 32];
      cur_wbeat = cur_wbeat + 1;
      if (w_last[w_out % 32]) begin
        match = !lk || (mon_valid[id] && mon_addr[id] == ad && mon_size[id] == sz &&
                        mon_len[id] == ln && mon_cache[id] == ca && mon_prot[id] == pr);
        nl_t_t0_bid <= id;
        nl_t_t0_bresp <= (lk && match) ? EXOKAY : OKAY;
        if (match) begin
          mem[word_idx(ad)] = cur_wdata[0];
          if (ln >= 1) mem[word_idx(ad + 4)] = cur_wdata[1];
          if (mon_valid[0] && mon_addr[0] == ad) mon_valid[0] = 0;
          if (mon_valid[1] && mon_addr[1] == ad) mon_valid[1] = 0;
        end
        target_writes = target_writes + 1;
        nl_t_t0_bvalid <= 1;
        aw_out = aw_out + 1;
        cur_wbeat = 0;
      end
      w_out = w_out + 1;
    end
  end

// SOURCE
  reg address_taken_SRC;

  task automatic read_SRC(input [1:0] id, input [31:0] addr, input [2:0] size,
                          input [7:0] len, input [1:0] burst, input [3:0] cache,
                          input [2:0] prot, input lock, input owner,
                          output [1:0] first_resp, output [1:0] last_resp,
                          output [31:0] beat0);
    integer beat;
    @(negedge clk_main);
    nl_i_SRC_arid = id;
    nl_i_SRC_araddr = addr;
    nl_i_SRC_arsize = size;
    nl_i_SRC_arlen = len;
    nl_i_SRC_arburst = burst;
    nl_i_SRC_arcache = cache;
    nl_i_SRC_arprot = prot;
    nl_i_SRC_arlock = lock;
    nl_i_SRC_aruser = owner;
    nl_i_SRC_arvalid = 1;
    do @(posedge clk_main); while (!nl_i_SRC_arready);
    @(negedge clk_main);
    nl_i_SRC_arvalid = 0;
    for (beat = 0; beat <= len; beat = beat + 1) begin
      do @(posedge clk_main); while (!nl_i_SRC_rvalid);
      if (nl_i_SRC_rid !== id || nl_i_SRC_rlast !== (beat == len))
        $fatal(1, "ASSERT_FAIL read framing beat %0d", beat);
      if (beat == 0) begin
        first_resp = nl_i_SRC_rresp;
        beat0 = nl_i_SRC_rdata;
      end
      if (beat == len) last_resp = nl_i_SRC_rresp;
    end
  endtask

  task automatic write_SRC(input [1:0] id, input [31:0] addr, input [2:0] size,
                           input [7:0] len, input [3:0] cache, input [2:0] prot,
                           input lock, input owner, input [31:0] d0, input [31:0] d1,
                           input hold_w, output [1:0] resp);
    integer beat;
    @(negedge clk_main);
    nl_i_SRC_awid = id;
    nl_i_SRC_awaddr = addr;
    nl_i_SRC_awsize = size;
    nl_i_SRC_awlen = len;
    nl_i_SRC_awburst = 2'b01;
    nl_i_SRC_awcache = cache;
    nl_i_SRC_awprot = prot;
    nl_i_SRC_awlock = lock;
    nl_i_SRC_awuser = owner;
    nl_i_SRC_awvalid = 1;
    address_taken_SRC = 0;
    fork
      begin
        do @(posedge clk_main); while (!nl_i_SRC_awready);
        address_taken_SRC = 1;
        @(negedge clk_main);
        nl_i_SRC_awvalid = 0;
      end
      begin
        if (hold_w) wait (release_w);
        for (beat = 0; beat <= len; beat = beat + 1) begin
          @(negedge clk_main);
          nl_i_SRC_wdata = (beat == 0) ? d0 : d1;
          nl_i_SRC_wstrb = 4'hF;
          nl_i_SRC_wlast = (beat == len);
          nl_i_SRC_wvalid = 1;
          do @(posedge clk_main); while (!nl_i_SRC_wready);
          @(negedge clk_main);
          nl_i_SRC_wvalid = 0;
        end
      end
    join
    do @(posedge clk_main); while (!nl_i_SRC_bvalid);
    if (nl_i_SRC_bid !== id) $fatal(1, "ASSERT_FAIL bid mismatch");
    resp = nl_i_SRC_bresp;
  endtask
// SOURCE

  localparam [1:0] ID0 = 2'd0;
  localparam [1:0] ID1 = SINGLE ? 2'd1 : 2'd0;

  // s0 reads 0x100 and s1 replaces its reservation. s0 sends AW of write W0, then read R2, which
  // gets OKAY or an error, then W of W0. W0 must get OKAY and leave the memory unchanged.
  task automatic run_issue153_case(input [31:0] r2_addr, input [2:0] r2_size, input [7:0] r2_len,
                                   input [1:0] r2_burst, input [3:0] r2_cache, input [2:0] r2_prot,
                                   input [1:0] exp_r2_first, input [1:0] exp_r2_last,
                                   input use_ov, input integer tag);
    reg [1:0] rf, rl, bresp;
    reg [31:0] d;
    integer writes_mark;
    override_en = 0;
    mem[0] = 32'h01010101;
    mem[1] = 32'h02020202;
    read_s0(ID0, 32'h100, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd0, 1'b1, 1'b0, rf, rl, d);
    if (rf !== EXOKAY || rl !== EXOKAY) $fatal(1, "ASSERT_FAIL step1 tag %0d", tag);
    read_s1(ID1, 32'h100, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd0, 1'b1, 1'b0, rf, rl, d);
    if (rf !== EXOKAY || rl !== EXOKAY) $fatal(1, "ASSERT_FAIL step2a tag %0d", tag);
    write_s1(ID1, 32'h100, 3'd2, 8'd1, 4'b0010, 3'd0, 1'b1, 1'b0,
             32'h11111111, 32'h22222222, 1'b0, bresp);
    if (bresp !== EXOKAY) $fatal(1, "ASSERT_FAIL step2b tag %0d", tag);
    read_s1(ID1, 32'h100, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd0, 1'b1, 1'b0, rf, rl, d);
    if (rf !== EXOKAY || rl !== EXOKAY) $fatal(1, "ASSERT_FAIL step2c tag %0d", tag);

    writes_mark = target_writes;
    release_w = 0;
    fork
      write_s0(ID0, 32'h100, 3'd2, 8'd1, 4'b0010, 3'd0, 1'b1, 1'b0,
               32'haaaaaaaa, 32'hbbbbbbbb, 1'b1, bresp);
      begin
        wait (address_taken_s0);
        repeat (2) @(posedge clk_main);
        override_en = use_ov;
        read_s0(ID0, r2_addr, r2_size, r2_len, r2_burst, r2_cache, r2_prot, 1'b1, 1'b0, rf, rl, d);
        override_en = 0;
        if (rf !== exp_r2_first || rl !== exp_r2_last)
          $fatal(1, "ASSERT_FAIL r2 resp %0d/%0d expected %0d/%0d tag %0d",
                 rf, rl, exp_r2_first, exp_r2_last, tag);
        repeat (4) @(posedge clk_main);
        release_w = 1;
      end
    join
    if (bresp !== OKAY || target_writes !== writes_mark ||
        mem[0] !== 32'h11111111 || mem[1] !== 32'h22222222)
      $fatal(1, "ASSERT_FAIL issue153 tag %0d bresp=%0d w=%0d/%0d mem=%h/%h",
             tag, bresp, target_writes, writes_mark, mem[0], mem[1]);
  endtask

  // Positive check: fresh exclusive pairs for both owners still succeed.
  task automatic check_positive_pairs;
    reg [1:0] rf, rl, bresp;
    reg [31:0] d;
    read_s1(ID1, 32'h100, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd0, 1'b1, 1'b0, rf, rl, d);
    if (rf !== EXOKAY || rl !== EXOKAY) $fatal(1, "ASSERT_FAIL pos s1 r");
    write_s1(ID1, 32'h100, 3'd2, 8'd1, 4'b0010, 3'd0, 1'b1, 1'b0,
             32'h33333333, 32'h44444444, 1'b0, bresp);
    if (bresp !== EXOKAY || mem[0] !== 32'h33333333 || mem[1] !== 32'h44444444)
      $fatal(1, "ASSERT_FAIL pos s1 w");
    read_s0(ID0, 32'h100, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd0, 1'b1, 1'b0, rf, rl, d);
    if (rf !== EXOKAY || rl !== EXOKAY) $fatal(1, "ASSERT_FAIL pos s0 r");
    write_s0(ID0, 32'h100, 3'd2, 8'd1, 4'b0010, 3'd0, 1'b1, 1'b0,
             32'h55555555, 32'h66666666, 1'b0, bresp);
    if (bresp !== EXOKAY || mem[0] !== 32'h55555555 || mem[1] !== 32'h66666666)
      $fatal(1, "ASSERT_FAIL pos s0 w");
  endtask

  // Interleaved different target IDs and same target ID pairs (MULTI && !SINGLE).
  task automatic check_multi_reads;
    reg [1:0] rf0, rl0, rf1, rl1, bresp;
    reg [31:0] d0, d1;
    reg s0_ord_id, s1_ord_id, diff_owner, same_owner;
    integer writes_mark;

    // Discover the ordinary target IDs used for s0 (id=0) and s1 (id=0).
    read_s0(2'd0, 32'h200, 3'd2, 8'd0, 2'b01, 4'b0010, 3'd0, 1'b0, 1'b0, rf0, rl0, d0);
    s0_ord_id = last_arid;
    read_s1(2'd0, 32'h200, 3'd2, 8'd0, 2'b01, 4'b0010, 3'd0, 1'b0, 1'b0, rf1, rl1, d1);
    s1_ord_id = last_arid;
    diff_owner = ~s1_ord_id;
    same_owner = s0_ord_id;

    // 1. Interleaved different target IDs: s0 excl (4 beats) + s1 ordinary (4 beats).
    // 1a. All EXOKAY on s0, SLVERR beat on s1 ordinary -> s0 entry valid, write succeeds.
    override_en = 1;
    override_excl_only = 1;
    ov_resp[0] = EXOKAY; ov_resp[1] = EXOKAY; ov_resp[2] = EXOKAY; ov_resp[3] = EXOKAY;
    ov_norm_resp[0] = OKAY; ov_norm_resp[1] = SLVERR; ov_norm_resp[2] = OKAY; ov_norm_resp[3] = OKAY;
    hold_until_two = 1;
    interleave_en = 1;
    seen_arids = 2'b00;
    fork
      read_s0(2'd0, 32'h100, 3'd2, 8'd3, 2'b01, 4'b0010, 3'd0, 1'b1, diff_owner, rf0, rl0, d0);
      read_s1(2'd0, 32'h200, 3'd2, 8'd3, 2'b01, 4'b0010, 3'd0, 1'b0, 1'b0, rf1, rl1, d1);
    join
    interleave_en = 0;
    override_en = 0;
    if (seen_arids !== 2'b11 || rf0 !== EXOKAY || rl0 !== EXOKAY)
      $fatal(1, "ASSERT_FAIL interleave_ok ids=%b resp=%0d/%0d", seen_arids, rf0, rl0);
    write_s0(2'd0, 32'h100, 3'd2, 8'd3, 4'b0010, 3'd0, 1'b1, diff_owner,
             32'h77777777, 32'h88888888, 1'b0, bresp);
    if (bresp !== EXOKAY) $fatal(1, "ASSERT_FAIL interleave_ok write %0d", bresp);

    // 1b. s1 holds monitor at 0x100 (len=3); one OKAY beat on s0 excl interleaved with s1
    // ordinary -> s0 entry stays invalid and s0 write cannot steal s1's monitor.
    override_en = 1;
    override_excl_only = 1;
    ov_resp[0] = EXOKAY; ov_resp[1] = EXOKAY; ov_resp[2] = EXOKAY; ov_resp[3] = EXOKAY;
    read_s1(2'd0, 32'h100, 3'd2, 8'd3, 2'b01, 4'b0010, 3'd0, 1'b1, diff_owner, rf1, rl1, d1);
    if (rf1 !== EXOKAY || rl1 !== EXOKAY) $fatal(1, "ASSERT_FAIL interleave_bad setup");
    ov_resp[0] = EXOKAY; ov_resp[1] = EXOKAY; ov_resp[2] = OKAY; ov_resp[3] = EXOKAY;
    ov_norm_resp[0] = OKAY; ov_norm_resp[1] = OKAY; ov_norm_resp[2] = OKAY; ov_norm_resp[3] = OKAY;
    hold_until_two = 1;
    interleave_en = 1;
    fork
      read_s0(2'd0, 32'h100, 3'd2, 8'd3, 2'b01, 4'b0010, 3'd0, 1'b1, diff_owner, rf0, rl0, d0);
      read_s1(2'd0, 32'h200, 3'd2, 8'd3, 2'b01, 4'b0010, 3'd0, 1'b0, 1'b0, rf1, rl1, d1);
    join
    interleave_en = 0;
    override_en = 0;
    writes_mark = target_writes;
    write_s0(2'd0, 32'h100, 3'd2, 8'd3, 4'b0010, 3'd0, 1'b1, diff_owner,
             32'h99999999, 32'h10101010, 1'b0, bresp);
    if (bresp !== OKAY || target_writes !== writes_mark)
      $fatal(1, "ASSERT_FAIL interleave_bad write %0d w=%0d/%0d", bresp, target_writes, writes_mark);

    // 2. Two reads of the SAME target ID: s0 ordinary + s1 exclusive (same_owner).
    // 2a. Ordinary first, then exclusive (EXOKAY) -> s1 write succeeds.
    override_en = 1;
    override_excl_only = 1;
    ov_resp[0] = EXOKAY; ov_resp[1] = EXOKAY; ov_resp[2] = EXOKAY; ov_resp[3] = EXOKAY;
    ov_norm_resp[0] = OKAY; ov_norm_resp[1] = OKAY; ov_norm_resp[2] = OKAY; ov_norm_resp[3] = OKAY;
    hold_until_two = 1;
    seen_ar_same_count = 0;
    fork
      read_s0(2'd0, 32'h200, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd0, 1'b0, 1'b0, rf0, rl0, d0);
      begin
        repeat (1) @(posedge clk_main);
        read_s1(2'd0, 32'h100, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd0, 1'b1, same_owner, rf1, rl1, d1);
      end
    join
    override_en = 0;
    if (seen_ar_same_count < 1 || rf1 !== EXOKAY || rl1 !== EXOKAY)
      $fatal(1, "ASSERT_FAIL same_id_ok count=%0d", seen_ar_same_count);
    write_s1(2'd0, 32'h100, 3'd2, 8'd1, 4'b0010, 3'd0, 1'b1, same_owner,
             32'h12121212, 32'h34343434, 1'b0, bresp);
    if (bresp !== EXOKAY) $fatal(1, "ASSERT_FAIL same_id_ok write %0d", bresp);

    // 2b. s0 holds monitor at 0x100; s1 exclusive (mixed EXOKAY/OKAY) + s0 ordinary on same ID
    // -> s1 entry stays invalid and s1 write cannot steal s0's monitor.
    read_s0(2'd0, 32'h100, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd0, 1'b1, same_owner, rf0, rl0, d0);
    if (rf0 !== EXOKAY || rl0 !== EXOKAY) $fatal(1, "ASSERT_FAIL same_id_bad setup");
    override_en = 1;
    override_excl_only = 1;
    ov_resp[0] = EXOKAY; ov_resp[1] = OKAY; ov_resp[2] = OKAY; ov_resp[3] = OKAY;
    ov_norm_resp[0] = OKAY; ov_norm_resp[1] = OKAY; ov_norm_resp[2] = OKAY; ov_norm_resp[3] = OKAY;
    hold_until_two = 1;
    seen_ar_same_count = 0;
    fork
      read_s1(2'd0, 32'h100, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd0, 1'b1, same_owner, rf1, rl1, d1);
      begin
        repeat (1) @(posedge clk_main);
        read_s0(2'd0, 32'h200, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd0, 1'b0, 1'b0, rf0, rl0, d0);
      end
    join
    override_en = 0;
    if (seen_ar_same_count < 1) $fatal(1, "ASSERT_FAIL same_id_bad count=%0d", seen_ar_same_count);
    writes_mark = target_writes;
    write_s1(2'd0, 32'h100, 3'd2, 8'd1, 4'b0010, 3'd0, 1'b1, same_owner,
             32'h56565656, 32'h78787878, 1'b0, bresp);
    if (bresp !== OKAY || target_writes !== writes_mark)
      $fatal(1, "ASSERT_FAIL same_id_bad write %0d", bresp);

    // 3. Write waiting at outlet (held AW) while open exclusive read finishes with OKAY.
    read_s0(2'd0, 32'h100, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd0, 1'b1, 1'b0, rf0, rl0, d0);
    read_s1(2'd0, 32'h100, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd0, 1'b1, 1'b0, rf1, rl1, d1);
    write_s1(2'd0, 32'h100, 3'd2, 8'd1, 4'b0010, 3'd0, 1'b1, 1'b0,
             32'h11111111, 32'h22222222, 1'b0, bresp);
    read_s1(2'd0, 32'h100, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd0, 1'b1, 1'b0, rf1, rl1, d1);
    aw_hold = 20;
    aw_wait = 20;
    nl_t_t0_awready = 0;
    r_gap = 6;
    release_w = 0;
    fork
      write_s1(2'd0, 32'h200, 3'd2, 8'd1, 4'b0010, 3'd0, 1'b0, 1'b0,
               32'h00000005, 32'h00000006, 1'b0, rf1);
      begin
        repeat (2) @(posedge clk_main);
        fork
          write_s0(2'd0, 32'h100, 3'd2, 8'd1, 4'b0010, 3'd0, 1'b1, 1'b0,
                   32'haaaaaaaa, 32'hbbbbbbbb, 1'b1, bresp);
          begin
            wait (address_taken_s0);
            repeat (1) @(posedge clk_main);
            fork
              read_s0(2'd0, 32'h200, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd0, 1'b1, 1'b0, rf0, rl0, d0);
              begin
                repeat (4) @(posedge clk_main);
                release_w = 1;
              end
            join
          end
        join
      end
    join
    aw_hold = 0;
    aw_wait = 0;
    r_gap = 0;
    if (rf1 !== OKAY || bresp !== OKAY || mem[0] !== 32'h11111111 ||
        aw_in != aw_out || w_in != w_out)
      $fatal(1, "ASSERT_FAIL held_aw_open_read b=%0d mem=%h", bresp, mem[0]);
  endtask

  reg [1:0] rf, rl, bresp;
  reg [31:0] d;
  integer wm;

  initial begin
INIT
    nl_t_t0_arready = 1;
    nl_t_t0_awready = 1;
    nl_t_t0_wready = 1;
    mon_valid = 2'b00;
    rq_valid[0] = 0;
    rq_valid[1] = 0;
    rq_count = 0;
    r_turn = 0;
    r_gap = 0;
    r_wait = 0;
    hold_until_two = 0;
    interleave_en = 0;
    override_en = 0;
    override_excl_only = 0;
    r_active = 0;
    aw_in = 0; aw_out = 0; w_in = 0; w_out = 0;
    aw_hold = 0; aw_wait = 0;
    cur_wbeat = 0;
    target_reads = 0; target_writes = 0; alone = 0;
    seen_cache0 = 0; seen_prot2 = 0;
    seen_arids = 0; seen_ar_same_count = 0;
    release_w = 0;
    mem[0] = 0; mem[1] = 0; mem[2] = 0; mem[3] = 0;

    repeat (6) @(negedge clk_main);
    reset_n = 1;
    repeat (6) @(negedge clk_main);

    // All 5 issue 153 reasons: addr, size, len, cache, prot.
    run_issue153_case(32'h200, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd0, OKAY, OKAY, 1'b0, 0);
    run_issue153_case(32'h100, 3'd0, 8'd0, 2'b01, 4'b0010, 3'd0, OKAY, OKAY, 1'b0, 1);
    run_issue153_case(32'h100, 3'd2, 8'd3, 2'b01, 4'b0010, 3'd0, OKAY, OKAY, 1'b0, 2);
    run_issue153_case(32'h100, 3'd2, 8'd1, 2'b01, 4'b0000, 3'd0, OKAY, OKAY, 1'b0, 3);
    run_issue153_case(32'h100, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd2, OKAY, OKAY, 1'b0, 4);
    if (!seen_cache0 || !seen_prot2)
      $fatal(1, "ASSERT_FAIL target did not see cache0=%0d prot2=%0d", seen_cache0, seen_prot2);

    // Multi-beat mixed responses and target errors (with clock-gating idle gaps between beats).
    r_gap = 16;
    override_excl_only = 1;
    ov_resp[0] = EXOKAY; ov_resp[1] = OKAY; ov_resp[2] = OKAY; ov_resp[3] = OKAY;
    run_issue153_case(32'h100, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd0, EXOKAY, OKAY, 1'b1, 10);
    ov_resp[0] = OKAY; ov_resp[1] = EXOKAY;
    run_issue153_case(32'h100, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd0, OKAY, EXOKAY, 1'b1, 11);
    ov_resp[0] = EXOKAY; ov_resp[1] = SLVERR;
    run_issue153_case(32'h100, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd0, EXOKAY, SLVERR, 1'b1, 12);
    ov_resp[0] = EXOKAY; ov_resp[1] = DECERR;
    run_issue153_case(32'h100, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd0, EXOKAY, DECERR, 1'b1, 13);

    // Positive multi-beat EXOKAY with 16-cycle beat gap (clock gating must keep r.exclusive_ok).
    check_positive_pairs();
    r_gap = 0;

    // Decode miss (unmapped 0x10000) and invalid exclusive shape (FIXED burst).
    run_issue153_case(32'h10000, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd0, DECERR, DECERR, 1'b0, 20);
    run_issue153_case(32'h100, 3'd2, 8'd0, 2'b00, 4'b0010, 3'd0, SLVERR, SLVERR, 1'b0, 21);

    // From invalid state, a decode miss or error read leaves the entry invalid.
    read_s0(ID0, 32'h200, 3'd2, 8'd1, 2'b01, 4'b0010, 3'd0, 1'b1, 1'b0, rf, rl, d);
    read_s0(ID0, 32'h10000, 3'd2, 8'd0, 2'b01, 4'b0010, 3'd0, 1'b1, 1'b0, rf, rl, d);
    if (rf !== DECERR) $fatal(1, "ASSERT_FAIL miss resp %0d", rf);
    wm = target_writes;
    write_s0(ID0, 32'h100, 3'd2, 8'd1, 4'b0010, 3'd0, 1'b1, 1'b0,
             32'hdeadbeef, 32'hfeedface, 1'b0, bresp);
    if (bresp !== OKAY || target_writes !== wm)
      $fatal(1, "ASSERT_FAIL post-miss write reached target");

    if (MULTI && !SINGLE)
      check_multi_reads();

    check_positive_pairs();
    $display("NOCLOOM_PASS exclusive okay read, %0d reads and %0d writes",
             target_reads, target_writes);
    $finish;
  end
  initial #600000 $fatal(1, "ASSERT_FAIL progress");
endmodule
