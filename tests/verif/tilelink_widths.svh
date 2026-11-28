  localparam S_SIZE = $clog2(S_BYTES), BASE = 'h1000, FAIL_AT = 'h1800;
  reg [7:0] memory [0:4095], expected [0:4095];
  integer cycles = 0, requests = 0, a_beats = 0, d_beats = 0;
  integer put_left = 0, put_cursor = 0, get_left = 0, get_cursor = 0;
  reg fail_enabled = 0;
  always #5 clk_main = !clk_main;
  always @(posedge clk_main) cycles <= cycles + 1;

  task nlv_fail_report(input string rule_name, input string peer, input integer detail);
    $display("CHECK_FAIL %s %s %0d", rule_name, peer, detail);
    $fatal(1);
  endtask

  function [T_BYTES*8-1:0] target_word(input integer address);
    integer base;
    begin
      base = address & ~(T_BYTES-1);
      for (integer i = 0; i < T_BYTES; i++)
        target_word[i*8+:8] = memory[base+i];
    end
  endfunction

  function bit target_error(input integer address);
    return fail_enabled && (address & ~7) == FAIL_AT - BASE;
  endfunction

  always @* t_a_ready = reset_n && !t_d_valid && cycles % 4 != 1;
  always @(posedge target_clock) begin : target_peer
    integer address, beats, word_base;
    if (reset_n) begin
      if (t_d_valid && t_d_ready) begin
        d_beats <= d_beats + 1;
        if (get_left > 1) begin
          get_left <= get_left - 1;
          get_cursor <= get_cursor + T_BYTES;
          t_d_data <= t_d_corrupt ? 0 : target_word(get_cursor + T_BYTES);
        end else
          t_d_valid <= 0;
      end
      if (t_a_valid && t_a_ready) begin
        address = put_left != 0 ? put_cursor : t_a_address;
        beats = put_left != 0 ? put_left : (1 << t_a_size) / T_BYTES;
        if (beats == 0) beats = 1;
        if (address >= 4096) nlv_fail_report("TARGET_ADDRESS", "t", address);
        a_beats <= a_beats + 1;
        if (put_left == 0) requests <= requests + 1;
        t_d_source <= t_a_source;
        t_d_size <= t_a_size;
        if (t_a_opcode == 4) begin
          t_d_valid <= 1;
          t_d_opcode <= 1;
          t_d_denied <= 0;
          t_d_corrupt <= target_error(address);
          t_d_data <= target_error(address) ? 0 : target_word(address);
          get_left <= beats;
          get_cursor <= address;
        end else begin
          if (!target_error(address)) begin
            word_base = address & ~(T_BYTES-1);
            for (integer i = 0; i < T_BYTES; i++)
              if (t_a_mask[i]) memory[word_base+i] <= t_a_data[i*8+:8];
          end
          put_left <= beats - 1;
          put_cursor <= address + T_BYTES;
          if (beats == 1) begin
            t_d_valid <= 1;
            t_d_opcode <= 0;
            t_d_denied <= target_error(address);
            t_d_corrupt <= 0;
            t_d_data <= 0;
            get_left <= 0;
          end
        end
      end
    end
  end

  task automatic send(input integer op, size, id, address, salt);
    integer base, word_base, bytes, beats, lane;
    begin
      bytes = 1 << size;
      beats = op != 4 && bytes > S_BYTES ? bytes / S_BYTES : 1;
      for (integer k = 0; k < beats; k++) begin
        base = address + k * S_BYTES;
        word_base = base & ~(S_BYTES-1);
        @(negedge clk_main);
        s_a_valid = 1;
        s_a_opcode = op;
        s_a_size = size;
        s_a_source = id;
        s_a_address = address;
        for (lane = 0; lane < S_BYTES; lane++) begin
          s_a_mask[lane] = word_base + lane >= address &&
              word_base + lane < address + bytes && (op != 1 || (lane + k) % 3 != 1);
          s_a_data[lane*8+:8] = 13 * (lane + k*S_BYTES) + salt;
          if (op != 4 && s_a_mask[lane] && !target_error(base-BASE))
            expected[word_base+lane-BASE] = s_a_data[lane*8+:8];
        end
        do @(posedge clk_main); while (!s_a_ready);
        @(negedge clk_main);
        s_a_valid = 0;
      end
    end
  endtask

  task automatic receive(input integer op, size, id, address, error_expected);
    integer base, first, last, bytes, beats, cycle_start;
    begin
      bytes = 1 << size;
      beats = op == 4 && bytes > S_BYTES ? bytes / S_BYTES : 1;
      cycle_start = cycles;
      for (integer k = 0; k < beats; k++) begin
        repeat (2) @(negedge clk_main);
        s_d_ready = 1;
        do @(posedge clk_main); while (!s_d_valid);
        if (s_d_source != id || s_d_size != size || s_d_opcode != (op == 4 ? 1 : 0))
          nlv_fail_report("RESPONSE", "s", id);
        if ((s_d_denied || s_d_corrupt) != error_expected)
          nlv_fail_report("RESPONSE_ERROR", "s", address);
        if (op == 4) begin
          base = (address & ~(S_BYTES-1)) + k * S_BYTES;
          first = address > base ? address : base;
          last = address + bytes < base + S_BYTES ? address + bytes : base + S_BYTES;
          for (integer i = first; i < last; i++)
            if (s_d_data[(i-base)*8+:8] !== (error_expected ? 8'd0 : expected[i-BASE]))
              nlv_fail_report("SOURCE_R_DATA", "s", i);
        end
        @(negedge clk_main);
        s_d_ready = 0;
      end
      $display("TRANSFER op=%0d size=%0d id=%0d cycles=%0d", op, size, id, cycles-cycle_start);
    end
  endtask

  // Puts and Gets back to back, up to four in flight, at addresses in both halves of a wide word:
  // every D names a message in flight once, with its opcode, size and data.
  integer stream_sent = 0, stream_done = 0;
  reg [2:0] stream_op [0:7];
  integer stream_at [0:7];
  task automatic stream(input integer count);
    fork
      for (integer k = 0; k < count; k++) begin
        while (stream_sent - stream_done >= 4) @(negedge clk_main);
        stream_op[k % 8] = k % 3 == 2 ? 4 : 0;
        stream_at[k % 8] = 'h1400 + k * S_BYTES;
        stream_sent = stream_sent + 1;
        send(stream_op[k % 8], S_SIZE, k % 8, stream_at[k % 8], 7 * k);
      end
      begin
        s_d_ready = 1;
        while (stream_done < count) begin
          @(posedge clk_main);
          if (s_d_valid) begin
            if (s_d_opcode != (stream_op[s_d_source] == 4 ? 1 : 0) || s_d_size != S_SIZE ||
                s_d_denied || s_d_corrupt)
              nlv_fail_report("STREAM_RESPONSE", "s", s_d_source);
            if (stream_op[s_d_source] == 4)
              for (integer i = 0; i < S_BYTES; i++)
                if (s_d_data[i*8+:8] !== expected[stream_at[s_d_source] - BASE + i])
                  nlv_fail_report("STREAM_DATA", "s", stream_at[s_d_source] + i);
            stream_done = stream_done + 1;
          end
        end
        @(negedge clk_main);
        s_d_ready = 0;
      end
    join
  endtask

  // Two Puts answered while D is held, then two more that take their places: each Put still
  // gets one AccessAck.
  task automatic held_puts();
    reg [3:0] open;
    s_d_ready = 0;
    open = 4'hf;
    for (integer k = 0; k < 4; k++) begin
      send(0, S_SIZE, k, 'h1500 + k * S_BYTES, 3 * k + 1);
      if (k == 1) repeat (40) @(negedge clk_main);
    end
    repeat (40) @(negedge clk_main);
    s_d_ready = 1;
    while (open != 0) begin
      @(posedge clk_main);
      if (s_d_valid) begin
        if (s_d_source > 3 || !open[s_d_source] || s_d_opcode != 0 || s_d_size != S_SIZE ||
            s_d_denied || s_d_corrupt)
          nlv_fail_report("HELD_RESPONSE", "s", s_d_source);
        open[s_d_source] = 0;
      end
    end
    @(negedge clk_main);
    s_d_ready = 0;
    repeat (40) @(negedge clk_main);
  endtask

  task automatic access(input integer op, size, id, address, salt, failed);
    begin
      send(op, size, id, address, salt);
      receive(op, size, id, address, failed);
    end
  endtask

  initial begin
    for (integer i = 0; i < 4096; i++) begin
      memory[i] = i ^ (i >> 4);
      expected[i] = memory[i];
    end
    repeat (104) @(negedge clk_main);
    reset_n = 1;
    repeat (4) @(negedge clk_main);
    for (integer n = 0; n <= S_SIZE; n++) begin
      access(0, n, 1, 'h1108-(1<<n), 33+n, 0);
      access(4, n, 2, 'h1108-(1<<n), 0, 0);
    end
    access(1, S_SIZE, 3, 'h1200, 71, 0);
    access(4, S_SIZE, 4, 'h1200, 0, 0);
    if (LONG) begin
      access(1, 12, 2, BASE, 99, 0);
      access(4, 12, 1, BASE, 0, 0);
    end else if (UH) begin
      access(1, 6, 2, 'h1300, 99, 0);
      access(4, 6, 1, 'h1300, 0, 0);
    end
    send(4, S_SIZE, 6, 'h1100, 0);
    send(4, S_SIZE, 7, 'h1200, 0);
    wait(s_d_valid);
    if (s_d_source == 7) begin
      receive(4, S_SIZE, 7, 'h1200, 0);
      receive(4, S_SIZE, 6, 'h1100, 0);
    end else begin
      receive(4, S_SIZE, 6, 'h1100, 0);
      receive(4, S_SIZE, 7, 'h1200, 0);
    end
    held_puts();
    stream(24);
    fail_enabled = 1;
    access(0, S_SIZE, 3, FAIL_AT, 51, 1);
    access(4, S_SIZE, 4, FAIL_AT, 0, 1);
    access(0, S_SIZE, 3, 'h1810, 81, 0);
    access(4, S_SIZE, 4, 'h1810, 0, 0);
    for (integer i = 0; i < 4096; i++)
      if (memory[i] !== expected[i]) nlv_fail_report("WRITE_DATA", "t", i);
    if (requests < 14) nlv_fail_report("TARGET_PROGRESS", "t", requests);
    $display("TL_WIDTH_PASS cycles=%0d requests=%0d a=%0d d=%0d", cycles, requests, a_beats, d_beats);
    $finish;
  end

  initial begin
    repeat (LONG ? 12000 : 4000) @(posedge clk_main);
    nlv_fail_report("TIMEOUT", "s", cycles);
  end
