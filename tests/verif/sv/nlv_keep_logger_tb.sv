`timescale 1ns/1ps
// An error logger keeping whole addresses and user flags, on an AXI4 target of several bursts: an
// APB4 source reads the logger's bank through a register window, an AXI4 source makes errors. The
// target answers in its own order, so a record shows which burst's fields a response found. The
// bank's offsets and bit places arrive as macros from the network's map.
module tb;
  reg clk = 0;
  always #5 clk = ~clk;
  reg rst_n = 0;
  integer failures = 0, checks = 0, cycle = 0, returned_reads = 0, reads_before = 0;
`ifdef LOG_RESPONSE_MONITORS
  reg saw_full_pool = 0;
`endif
  reg [31:0] c_addr = 0, c_wdata = 0;
  reg [3:0] c_strb = 0, lanes = 4'hf; // lanes: the strobes of the next write
  reg c_sel = 0, c_en = 0, c_wr = 0;
  wire [31:0] c_rdata;
  wire c_ready, c_err, alarm;
  reg ar_valid = 0, aw_valid = 0, w_valid = 0, w_last = 0, ar_lock = 0, aw_lock = 0;
  reg [47:0] ar_addr = 0, aw_addr = 0;
  reg [7:0] ar_len = 0, aw_len = 0;
  reg [2:0] ar_size = 2, aw_size = 2;
  reg [1:0] ar_burst = 1, aw_burst = 1;
  reg ar_id = 0, aw_id = 0;
  reg [43:0] ar_user = 0, aw_user = 0;
  wire ar_ready, aw_ready, w_ready, b_valid, r_valid, r_last;
  reg r_ready = 1;
  wire [1:0] b_resp, r_resp;
  wire t_ar_valid, t_aw_valid, t_w_valid, t_w_last;
  wire [47:0] t_ar_addr, t_aw_addr;
  wire [7:0] t_ar_len, t_aw_len;
  wire [1:0] t_ar_id, t_aw_id;
  reg t_b_valid = 0, t_r_valid = 0, t_r_last = 0;
  reg [1:0] t_b_id = 0, t_r_id = 0, t_b_resp = 0, t_r_resp = 0;
  wire t_r_ready, t_b_ready;
  localparam [31:0] BANK = 32'h00100000;
  localparam [31:0] HELD = 32'h1 << `RECORD_HELD_lsb, WAIT = 32'h1 << `WAIT_WHEN_FULL_lsb;
  // The route of a record: data is initiator 0, ram is target 1 when aux is also watched (0 when
  // ram is watched alone), and AxID 1 hits entry 0.
`ifdef RECORD_TARGET_lsb
  localparam [31:0] DATA_TO_RAM = 32'h1 << `RECORD_TARGET_lsb;
`else
  localparam [31:0] DATA_TO_RAM = 32'h0;
`endif
  localparam [31:0] ID_ONE = 32'h1 << `RECORD_ID_lsb,
                    RECORD_ID_MASK = 32'hffff << `RECORD_ID_lsb;
  // The classes of an error.
  localparam [3:0] CLASS_DECODE = 4'h1, CLASS_TARGET = 4'h2;
  nocloom_kept dut (.clk(clk), .reset_n(rst_n), .test(1'b0), .nl_o_errors_alarm(alarm),
    .nl_i_cfg_psel(c_sel), .nl_i_cfg_penable(c_en), .nl_i_cfg_pwrite(c_wr), .nl_i_cfg_paddr(c_addr),
    .nl_i_cfg_pwdata(c_wdata), .nl_i_cfg_pstrb(c_strb), .nl_i_cfg_pprot(3'b0),
    .nl_i_cfg_pready(c_ready), .nl_i_cfg_prdata(c_rdata), .nl_i_cfg_pslverr(c_err),
    .nl_i_data_arvalid(ar_valid), .nl_i_data_arready(ar_ready), .nl_i_data_araddr(ar_addr),
    .nl_i_data_arlen(ar_len), .nl_i_data_arsize(ar_size), .nl_i_data_arburst(ar_burst),
    .nl_i_data_arlock(ar_lock), .nl_i_data_arcache(4'h3), .nl_i_data_arprot(3'h2),
    .nl_i_data_arid(ar_id), .nl_i_data_aruser(ar_user),
    .nl_i_data_awvalid(aw_valid), .nl_i_data_awready(aw_ready), .nl_i_data_awaddr(aw_addr),
    .nl_i_data_awlen(aw_len), .nl_i_data_awsize(aw_size), .nl_i_data_awburst(aw_burst),
    .nl_i_data_awlock(aw_lock), .nl_i_data_awcache(4'h3), .nl_i_data_awprot(3'h2),
    .nl_i_data_awid(aw_id), .nl_i_data_awuser(aw_user),
    .nl_i_data_wvalid(w_valid), .nl_i_data_wready(w_ready), .nl_i_data_wdata(32'h1),
    .nl_i_data_wstrb(4'hf), .nl_i_data_wlast(w_last),
    .nl_i_data_bvalid(b_valid), .nl_i_data_bready(1'b1), .nl_i_data_bresp(b_resp), .nl_i_data_bid(),
    .nl_i_data_rvalid(r_valid), .nl_i_data_rready(r_ready), .nl_i_data_rdata(), .nl_i_data_rresp(r_resp),
    .nl_i_data_rlast(r_last), .nl_i_data_rid(),
    .nl_t_ram_arvalid(t_ar_valid), .nl_t_ram_arready(1'b1), .nl_t_ram_araddr(t_ar_addr),
    .nl_t_ram_arlen(t_ar_len), .nl_t_ram_arsize(), .nl_t_ram_arburst(), .nl_t_ram_arlock(),
    .nl_t_ram_arcache(), .nl_t_ram_arprot(), .nl_t_ram_arid(t_ar_id), .nl_t_ram_aruser(),
    .nl_t_ram_awvalid(t_aw_valid), .nl_t_ram_awready(1'b1), .nl_t_ram_awaddr(t_aw_addr),
    .nl_t_ram_awlen(t_aw_len), .nl_t_ram_awsize(), .nl_t_ram_awburst(), .nl_t_ram_awlock(),
    .nl_t_ram_awcache(), .nl_t_ram_awprot(), .nl_t_ram_awid(t_aw_id), .nl_t_ram_awuser(),
    .nl_t_ram_wvalid(t_w_valid), .nl_t_ram_wready(1'b1), .nl_t_ram_wdata(), .nl_t_ram_wstrb(),
    .nl_t_ram_wlast(t_w_last),
    .nl_t_ram_bvalid(t_b_valid), .nl_t_ram_bready(t_b_ready), .nl_t_ram_bresp(t_b_resp),
    .nl_t_ram_bid(t_b_id),
    .nl_t_ram_rvalid(t_r_valid), .nl_t_ram_rready(t_r_ready), .nl_t_ram_rdata(32'h0),
    .nl_t_ram_rresp(t_r_resp), .nl_t_ram_rlast(t_r_last), .nl_t_ram_rid(t_r_id),
    .nl_t_aux_arready(1'b1), .nl_t_aux_awready(1'b1), .nl_t_aux_wready(1'b1),
    .nl_t_aux_bvalid(1'b0), .nl_t_aux_bresp(2'b0), .nl_t_aux_bid(2'b0),
    .nl_t_aux_rvalid(1'b0), .nl_t_aux_rdata(32'h0), .nl_t_aux_rresp(2'b0),
    .nl_t_aux_rlast(1'b0), .nl_t_aux_rid(2'b0));
  always @(posedge clk) cycle <= cycle + 1;

  // The target holds the requests it took; the scenario answers them by hand.
  reg [1:0] ar_ids[0:63];
  reg [7:0] ar_lens[0:63];
  integer ar_count = 0;
  reg [1:0] aw_ids[0:63];
  integer aw_count = 0;
  always @(posedge clk) begin
    if (t_ar_valid) begin
      ar_ids[ar_count] <= t_ar_id;
      ar_lens[ar_count] <= t_ar_len;
      ar_count <= ar_count + 1;
    end
    if (t_aw_valid) begin
      aw_ids[aw_count] <= t_aw_id;
      aw_count <= aw_count + 1;
    end
  end

  always @(posedge clk) if (rst_n && r_valid && r_ready) returned_reads <= returned_reads + 1;

  task check(input ok, input [8*24-1:0] what);
    begin
      checks = checks + 1;
      if (!ok) begin
        failures = failures + 1;
        $display("CHECK_FAIL %0s cycle=%0d", what, cycle);
      end
    end
  endtask
  task csr(input w, input [31:0] offset, input [31:0] d, output [31:0] value);
    integer n;
    begin
      @(negedge clk);
      c_addr = BANK + offset; c_wr = w; c_wdata = d; c_strb = w ? lanes : 4'h0; c_sel = 1; c_en = 0;
      @(negedge clk);
      c_en = 1; n = 0;
      @(posedge clk);
      while (!c_ready) begin
        n = n + 1;
        if (n > 40) begin
          $display("CHECK_FAIL timeout csr");
          $finish;
        end
        @(posedge clk);
      end
      value = c_rdata;
      @(negedge clk);
      c_sel = 0; c_en = 0; c_strb = 0;
    end
  endtask
  task idle(input integer n);
    repeat (n) @(negedge clk);
  endtask
  task send_ar(input [47:0] a, input [7:0] l, input [2:0] s, input [1:0] b, input i, input [43:0] u,
               input lock);
    integer n;
    begin
      @(negedge clk);
      ar_addr = a; ar_len = l; ar_size = s; ar_burst = b; ar_id = i; ar_user = u; ar_lock = lock;
      ar_valid = 1; n = 0;
      @(posedge clk);
      while (!ar_ready) begin
        n = n + 1;
        if (n > 200) begin
          $display("CHECK_FAIL timeout ar");
          $finish;
        end
        @(posedge clk);
      end
      @(negedge clk);
      ar_valid = 0;
    end
  endtask
  task send_aw(input [47:0] a, input [7:0] l, input i, input [43:0] u, input lock);
    integer n, k;
    begin
      @(negedge clk);
      aw_addr = a; aw_len = l; aw_id = i; aw_user = u; aw_lock = lock; aw_valid = 1;
      w_valid = 1; w_last = l == 0; n = 0; k = 0;
      while (aw_valid || w_valid) begin
        @(posedge clk);
        n = n + 1;
        if (n > 400) begin
          $display("CHECK_FAIL timeout aw");
          $finish;
        end
        begin : step
          reg aw_done, w_done;
          aw_done = aw_ready;
          w_done = w_ready;
          @(negedge clk);
          if (aw_done) aw_valid = 0;
          if (w_done) begin
            if (k == l) w_valid = 0;
            else begin
              k = k + 1;
              w_last = k == l;
            end
          end
        end
      end
    end
  endtask
  // One read word from the target: the burst of the given ID.
  task word(input [1:0] i, input [1:0] resp, input last);
    integer waited;
    begin
      @(negedge clk);
      t_r_valid = 1; t_r_id = i; t_r_resp = resp; t_r_last = last;
      @(posedge clk);
      waited = 0;
      while (!t_r_ready) begin
        waited = waited + 1;
        if (waited > 40) begin
          $display("CHECK_FAIL data_goes_on target_rready");
          $finish;
        end
        @(posedge clk);
      end
      @(negedge clk);
      t_r_valid = 0; t_r_last = 0;
    end
  endtask
  // Words given one a cycle, as a burst whose words touch.
  task words(input [1:0] i, input [1:0] resp, input integer n);
    integer k;
    begin
      @(negedge clk);
      for (k = 0; k < n; k = k + 1) begin
        t_r_valid = 1; t_r_id = i; t_r_resp = resp; t_r_last = k == n - 1;
        @(posedge clk);
        while (!t_r_ready) @(posedge clk);
        @(negedge clk);
      end
      t_r_valid = 0; t_r_last = 0;
    end
  endtask
  task answer_b(input [1:0] i, input [1:0] resp);
    begin
      @(negedge clk);
      t_b_valid = 1; t_b_id = i; t_b_resp = resp;
      @(posedge clk);
      while (!t_b_ready) @(posedge clk);
      @(negedge clk);
      t_b_valid = 0;
    end
  endtask
  // The words of a record: head is STATE, with the status bits, the record's flags and class and
  // the AxID of its burst.
  reg [31:0] head, extent, path, region, a_lo, u_lo, u_hi, unused_read;
  task read_record(input [8*24-1:0] tag, input expect_held);
    begin
      idle(40);
      csr(0, `OFFSET_STATE, 0, head);
      csr(0, `OFFSET_EXTENT, 0, extent);
      csr(0, `OFFSET_PATH, 0, path);
      csr(0, `OFFSET_REGION, 0, region);
      csr(0, `OFFSET_ADDRESS, 0, a_lo);
      csr(0, `OFFSET_USER0, 0, u_lo);
      csr(0, `OFFSET_USER1, 0, u_hi);
      check(head[`RECORD_HELD_lsb] == expect_held, tag);
    end
  endtask
  // A written one under byte 0's strobe clears the held bit; the rw bits stay.
  task clear;
    begin
      lanes = 4'h1;
      csr(1, `OFFSET_STATE, HELD, unused_read);
      lanes = 4'hf;
      idle(3);
    end
  endtask
  // The address: its high bits stand in EXTENT below the bytes of the access.
  function [47:0] address_of(input [31:0] high_word, input [31:0] lo);
    address_of = {high_word[`RECORD_ADDRESS_HIGH_lsb +: 16], lo};
  endfunction
  function [15:0] bytes_of(input [31:0] extent_word);
    bytes_of = extent_word[`RECORD_BYTES_lsb +: 16];
  endfunction
  function [3:0] class_of(input [31:0] state_word);
    class_of = state_word[`RECORD_CLASS_lsb +: 4];
  endfunction
  localparam [47:0] A0 = 48'h1a34_5678_0040, A1 = 48'h1b00_0000_0100, HOLE = 48'hC123_0000_0104;
  localparam [43:0] U0 = 44'h5_80_0000_0001, U1 = 44'hA_01_2345_6789;
  integer seen, aw_seen, fixed_case;
  reg [47:0] fixed_address;
  reg [31:0] v;

  // Send one burst and check the spacing of the actual target handshakes.
  task segment_burst(input [47:0] address, input integer beats,
                     input [7:0] responses, input [2:0] gaps);
    integer k, previous;
    begin
      seen = ar_count;
      reads_before = returned_reads;
      send_ar(address, beats - 1, 2, 1, 1'b0, U0, 1'b0);
      wait (ar_count == seen + 1);
      check(ar_lens[seen] == beats - 1, "one_target_burst");
      idle(2);
      for (k = 0; k < beats; k = k + 1) begin
        if (k > 0 && gaps[k - 1]) begin
          t_r_valid = 0;
          idle(3);
        end
        t_r_valid = 1; t_r_id = ar_ids[seen]; t_r_resp = responses[2*k +: 2];
        t_r_last = k == beats - 1;
        @(posedge clk);
        while (!t_r_ready) @(posedge clk);
        if (k > 0)
          check(cycle - previous == (gaps[k - 1] ? 4 : 1), "target_spacing");
        previous = cycle;
        @(negedge clk);
      end
      t_r_valid = 0; t_r_last = 0;
      idle(12);
      check(returned_reads == reads_before + beats, "all_words_returned");
    end
  endtask

  task segment_record(input [8*24-1:0] tag, input [47:0] address,
                      input [3:0] code, input partial, input overflow, input waiting);
    reg [31:0] expected;
    begin
      read_record(tag, 1'b1);
      expected = HELD | ({28'b0, code} << `RECORD_CLASS_lsb)
                 | ({31'b0, partial} << `RECORD_ADDRESS_PARTIAL_lsb)
                 | ({31'b0, overflow} << `RECORD_OVERFLOW_lsb)
                 | (waiting ? WAIT : 0);
      if (head !== expected || address_of(extent, a_lo) !== address) begin
        $display("STATE=%08x expected=%08x ADDRESS=%012x expected=%012x",
                 head, expected, address_of(extent, a_lo), address);
        check(0, tag);
      end
      $display("%0s STATE=%08x ADDRESS=%012x", tag, head, address_of(extent, a_lo));
    end
  endtask

  task response_segments;
    begin
      segment_burst(A0, 3, 8'b00_10_10_00, 3'b000);
      segment_record("consecutive", A0, CLASS_TARGET, 0, 0, 0);
      clear;

      segment_burst(A0, 3, 8'b00_10_10_00, 3'b001);
      segment_record("gap_then_consecutive", 48'h44, CLASS_TARGET, 1, 0, 0);
      clear;

      segment_burst(A0, 3, 8'b00_10_10_00, 3'b011);
      segment_record("two_segments", 48'h44, CLASS_TARGET, 1, 1, 0);
      csr(1, `OFFSET_STATE, HELD | (32'h1 << `RECORD_OVERFLOW_lsb), unused_read);

      segment_burst(A0, 4, 8'b10_11_00_00, 3'b001);
      segment_record("late_first_failure", 48'h48, CLASS_DECODE, 1, 0, 0);
      clear;

      segment_burst(A0, 1, 8'h02, 3'b000);
      segment_burst(A0 + 4, 1, 8'h03, 3'b000);
      segment_record("separate_transactions", A0, CLASS_TARGET, 0, 1, 0);
      csr(1, `OFFSET_STATE, HELD | (32'h1 << `RECORD_OVERFLOW_lsb), unused_read);

      csr(1, `OFFSET_STATE, WAIT, unused_read);
      segment_burst(A0, 1, 8'h02, 3'b000);
      segment_burst(A0 + 16, 3, 8'b00_10_10_00, 3'b001);
      segment_record("wait_retains_first", A0, CLASS_TARGET, 0, 0, 1);
      clear;
      segment_record("wait_delivers_second", 48'h54, CLASS_TARGET, 1, 0, 1);
      csr(1, `OFFSET_STATE, HELD, unused_read);

      // The offered response may stall at the initiator while the log records it once.
      r_ready = 0;
      fork
        segment_burst(A0, 1, 8'h02, 3'b000);
        begin
          wait (r_valid);
          repeat (3) begin
            @(negedge clk);
            check(r_valid && r_last && r_resp == 2'b10, "stalled_r_stable");
          end
          r_ready = 1;
        end
      join
      segment_record("stalled_response", A0, CLASS_TARGET, 0, 0, 0);
    end
  endtask

  task full_pool_turnover;
    begin
      clear;
      csr(1, `OFFSET_STATE, WAIT, unused_read);
      seen = ar_count;
      reads_before = returned_reads;
      send_ar(A0, 0, 2, 1, 1'b0, U0, 1'b0);
      send_ar(A1, 0, 2, 1, 1'b1, U1, 1'b0);
      wait (ar_count == seen + 2);
      fork
        send_ar(A0 + 4, 0, 2, 1, 1'b0, U0, 1'b0);
        begin
          idle(12);
          check(ar_count == seen + 2, "third_read_waits");
          word(ar_ids[seen], 2'b10, 1'b1);
        end
      join
      wait (ar_count == seen + 3);
      segment_record("first_context_retires", A0, CLASS_TARGET, 0, 0, 1);

      // The second record waits behind the first. A successful response with different
      // address and user bits must neither replace it nor stop returning data.
      word(ar_ids[seen + 1], 2'b11, 1'b1);
      word(ar_ids[seen + 2], 2'b00, 1'b1);
      idle(12);
      check(returned_reads == reads_before + 3, "pool_reads_returned");
      clear;
      read_record("waiting_context_record", 1'b1);
      check(class_of(head) == CLASS_DECODE && (head & RECORD_ID_MASK) == ID_ONE &&
            !head[`RECORD_OVERFLOW_lsb] && address_of(extent, a_lo) == A1 &&
            {u_hi[7:0], u_lo} == U1[39:0], "waiting_context_fields");
      clear;
      read_record("no_success_record", 1'b0);
    end
  endtask

  initial begin
    repeat (5) @(negedge clk);
    rst_n = 1;
    idle(5);
    if ($test$plusargs("response_segments")) begin
      response_segments;
      full_pool_turnover;
`ifdef LOG_RESPONSE_MONITORS
      check(saw_full_pool, "both_log_contexts_live");
`endif
      if (failures != 0) $fatal(1, "response segment checks failed");
      $display("CHECK_PASS checks=%0d", checks);
      $finish;
    end
    if (!`TRIMMED_RECORD) begin
    // A failing write: its whole address and every flag, and the alarm.
    fork
      send_aw(A1, 1, 1'b1, U1, 1'b0);
      begin
        wait (aw_count == 1);
        idle(3);
        answer_b(aw_ids[0], 2'b10);
      end
    join
    read_record("whole_write", 1'b1);
    check(path == DATA_TO_RAM, "whole_path_write");
    check((head & RECORD_ID_MASK) == ID_ONE && region == 0, "whole_origin_write");
    check(class_of(head) == CLASS_TARGET, "whole_class_write");
    check(address_of(extent, a_lo) == A1, "whole_address_write");
    check({u_hi[7:0], u_lo} == U1[39:0], "whole_user_write");
`ifdef OFFSET_AUDIT
    csr(0, `OFFSET_AUDIT, 0, v);
    check(v == 32'hA, "whole_audit_write");
`endif
    check(head[`RECORD_WRITE_lsb], "opcode_write");
    clear;
    // Two reads in flight, the second answers first: the record is that second one's.
    seen = ar_count;
    send_ar(A0, 3, 2, 1, 1'b0, U0, 1'b0);
    send_ar(A1, 0, 2, 1, 1'b1, U1, 1'b0);
    wait (ar_count == seen + 2);
    idle(2);
    word(ar_ids[seen + 1], 2'b10, 1'b1);
    idle(4);
    words(ar_ids[seen], 2'b00, 4);
    read_record("newest_answers", 1'b1);
    check(path == DATA_TO_RAM, "slot_path_read");
    check((head & RECORD_ID_MASK) == ID_ONE && region == 0, "slot_origin_read");
    check(!head[`RECORD_WRITE_lsb], "slot_opcode_read");
    check(address_of(extent, a_lo) == A1, "slot_address");
    check({u_hi[7:0], u_lo} == U1[39:0], "slot_user");
`ifdef OFFSET_AUDIT
    csr(0, `OFFSET_AUDIT, 0, v);
    check(v == 32'hA, "slot_audit");
`endif
    clear;
    // Two reads of one ID: the first response word is the older one's.
    seen = ar_count;
    send_ar(A1, 0, 2, 1, 1'b0, U1, 1'b0);
    send_ar(A0, 0, 2, 1, 1'b0, U0, 1'b0);
    wait (ar_count == seen + 2);
    idle(2);
    word(ar_ids[seen], 2'b10, 1'b1);
    idle(2);
    word(ar_ids[seen + 1], 2'b00, 1'b1);
    read_record("oldest_of_key", 1'b1);
    check(address_of(extent, a_lo) == A1, "oldest_address");
    clear;
    // Contexts come free: the next read's record is its own.
    seen = ar_count;
    send_ar(A0, 0, 2, 1, 1'b1, U0, 1'b0);
    wait (ar_count == seen + 1);
    idle(2);
    word(ar_ids[seen], 2'b10, 1'b1);
    read_record("context_free", 1'b1);
    check(address_of(extent, a_lo) == A0, "context_free_address");
    check({u_hi[7:0], u_lo} == U0[39:0], "context_free_user");
    clear;
    // A word error after touching words stays with the head.
    seen = ar_count;
    send_ar(A0, 2, 2, 1, 1'b0, U0, 1'b0);
    wait (ar_count == seen + 1);
    idle(2);
    @(negedge clk);
    t_r_valid = 1; t_r_id = ar_ids[seen]; t_r_resp = 2'b00;
    @(negedge clk);
    t_r_resp = 2'b10;
    @(negedge clk);
    t_r_resp = 2'b00; t_r_last = 1;
    @(negedge clk);
    t_r_valid = 0; t_r_last = 0;
    read_record("touching_word", 1'b1);
    check(address_of(extent, a_lo) == A0, "touching_word_address");
    clear;
    // A word after a gap of two cycles heads a packet: the marker and its low address bits.
    seen = ar_count;
    send_ar(A0, 1, 2, 1, 1'b0, U0, 1'b0);
    wait (ar_count == seen + 1);
    idle(2);
    word(ar_ids[seen], 2'b00, 1'b0);
    idle(2);
    word(ar_ids[seen], 2'b10, 1'b1);
    read_record("gap_word", 1'b1);
    check(a_lo[7:0] == 8'h44, "gap_low_bits");
    check(head[`RECORD_ADDRESS_PARTIAL_lsb] && (address_of(extent, a_lo) >> 8) == 0,
          "gap_marker");
    clear;
    // A word after a one-cycle gap does not.
    seen = ar_count;
    send_ar(A0, 1, 2, 1, 1'b0, U0, 1'b0);
    wait (ar_count == seen + 1);
    idle(2);
    word(ar_ids[seen], 2'b00, 1'b0);
    word(ar_ids[seen], 2'b10, 1'b1);
    read_record("short_gap", 1'b1);
    check(address_of(extent, a_lo) == A0, "short_gap_address");
    clear;
    // A packet started after a gap records the low bits of its first failed word.
    seen = ar_count;
    send_ar(A0, 3, 2, 1, 1'b0, U0, 1'b0);
    wait (ar_count == seen + 1);
    idle(2);
    word(ar_ids[seen], 2'b00, 1'b0);
    idle(2);
    word(ar_ids[seen], 2'b00, 1'b0);
    word(ar_ids[seen], 2'b10, 1'b0);
    word(ar_ids[seen], 2'b00, 1'b1);
    read_record("gap_failed_word", 1'b1);
    check(address_of(extent, a_lo) == 48'h48, "gap_failed_word_address");
    check(head[`RECORD_ADDRESS_PARTIAL_lsb], "gap_failed_word_partial");
    clear;
    // In a FIXED burst every word has the burst's address.
    seen = ar_count;
    send_ar(A0 + 48'hb0, 3, 2, 0, 1'b0, U0, 1'b0);
    wait (ar_count == seen + 1);
    idle(2);
    word(ar_ids[seen], 2'b00, 1'b0);
    idle(2);
    word(ar_ids[seen], 2'b00, 1'b0);
    word(ar_ids[seen], 2'b10, 1'b0);
    word(ar_ids[seen], 2'b00, 1'b1);
    read_record("gap_fixed_word", 1'b1);
    check(address_of(extent, a_lo) == 48'hf0, "gap_fixed_word_address");
    clear;
    // A failed write response between the words of a clean read is the write's record.
    seen = ar_count;
    send_ar(A0, 3, 2, 1, 1'b0, U0, 1'b0);
    wait (ar_count == seen + 1);
    aw_seen = aw_count;
    fork
      send_aw(A1, 0, 1'b1, U1, 1'b0);
      begin
        wait (aw_count == aw_seen + 1);
        idle(2);
        word(ar_ids[seen], 2'b00, 1'b0);
        answer_b(aw_ids[aw_seen], 2'b10);
        word(ar_ids[seen], 2'b00, 1'b0);
        word(ar_ids[seen], 2'b00, 1'b0);
        word(ar_ids[seen], 2'b00, 1'b1);
      end
    join
    read_record("write_inside_read", 1'b1);
    check(head[`RECORD_WRITE_lsb] && address_of(extent, a_lo) == A1, "write_inside_read");
    clear;
    // A narrow burst's bytes and a FIXED burst's words come from the source's own fields.
    seen = ar_count;
    send_ar(A0 + 1, 3, 0, 1, 1'b0, U0, 1'b0);
    wait (ar_count == seen + 1);
    idle(2);
    words(ar_ids[seen], 2'b10, ar_lens[seen] + 1);
    read_record("narrow", 1'b1);
    check(bytes_of(extent) == 4, "narrow_length");
    clear;
    end
    for (fixed_case = 0; fixed_case < 4; fixed_case = fixed_case + 1) begin
      fixed_address = A0 + (fixed_case == 0 ? 1 : fixed_case == 1 ? 8 : fixed_case == 2 ? 128 : 252);
      seen = ar_count;
      send_ar(fixed_address, 3, 0, 0, 1'b0, U0, 1'b0);
      wait (ar_count == seen + 1);
      idle(2);
      words(ar_ids[seen], 2'b10, ar_lens[seen] + 1);
      read_record("fixed", 1'b1);
      check(bytes_of(extent) == 16, "fixed_length");
      check(address_of(extent, a_lo) == (`TRIMMED_RECORD ? fixed_address & 48'hff : fixed_address), "fixed_address");
      check(head[`RECORD_ADDRESS_PARTIAL_lsb] == `TRIMMED_RECORD, "fixed_partial");
      clear;
    end
    aw_burst = 0;
    seen = aw_count;
    fork
      send_aw(A0 + 12, 3, 1'b0, U0, 1'b0);
      begin
        wait (aw_count == seen + 1);
        idle(4);
        answer_b(aw_ids[seen], 2'b10);
      end
    join
    read_record("fixed_write", 1'b1);
    check(address_of(extent, a_lo) == (`TRIMMED_RECORD ? (A0 + 12) & 48'hff : A0 + 12), "fixed_write_address");
    check(head[`RECORD_ADDRESS_PARTIAL_lsb] == `TRIMMED_RECORD, "fixed_write_partial");
    clear;
    aw_burst = 1;
    if (!`TRIMMED_RECORD) begin
    // A decode miss: the window's bits of its address, the source's length and lock.
    send_ar(HOLE, 3, 2, 1, 1'b0, U1, 1'b1);
    idle(20);
    read_record("miss", 1'b1);
    check(address_of(extent, a_lo) == (HOLE & 48'h3fff_ffff_ffff), "miss_address");
    check({u_hi[7:0], u_lo} == U1[39:0], "miss_user");
    check(bytes_of(extent) == 16, "miss_length");
    check(head[`RECORD_EXCLUSIVE_lsb], "miss_lock");
    check(class_of(head) == CLASS_DECODE, "miss_class");
    clear;
    // A full logger that makes records wait cannot hold a target response or its return to the
    // source. The record behind it waits, so the overflow bit stays clear.
    seen = ar_count;
    send_ar(A0, 0, 2, 1, 1'b0, U0, 1'b0);
    wait (ar_count == seen + 1);
    word(ar_ids[seen], 2'b10, 1'b1);
    read_record("wait_first", 1'b1);
    csr(1, `OFFSET_STATE, WAIT, unused_read);
    reads_before = returned_reads;
    seen = ar_count;
    send_ar(A0 + 4, 0, 2, 1, 1'b0, U0, 1'b0);
    wait (ar_count == seen + 1);
    word(ar_ids[seen], 2'b10, 1'b1);
    idle(20);
    check(returned_reads == reads_before + 1, "data_goes_on");
    read_record("wait_first", 1'b1);
    check(!head[`RECORD_OVERFLOW_lsb] && address_of(extent, a_lo) == A0, "wait_no_overflow");
    // The waiting record enters after the clear.
    clear;
    read_record("wait_kept", 1'b1);
    check(!head[`RECORD_OVERFLOW_lsb] && address_of(extent, a_lo) == A0 + 4, "wait_kept");
    csr(1, `OFFSET_STATE, 0, unused_read);
    clear;
    end
    if (failures == 0) $display("CHECK_PASS checks=%0d", checks);
    $finish;
  end
  initial begin
    #2000000;
    $display("CHECK_FAIL timeout global");
    $finish;
  end
endmodule
