// Independent Wishbone memory with the shared tape controls and access events.
module nlv_wishbone_slave #(
    parameter NAME = "t",
    parameter ADDR_W = 32,
    parameter DATA_W = 32,
    parameter DIALECT = 4, parameter WORD = 0, parameter RETRY = 0,
    parameter PIPELINED = 0, parameter REGISTERED_FEEDBACK = 0,
    parameter MEM_BYTES = 65536,
    parameter SALT = 0
) (
    input wire clk,
    input wire rst_n,
    input wire cyc, stb, we,
    input wire [ADDR_W-1:0] adr,
    input wire [DATA_W-1:0] dat_w,
    input wire [DATA_W/8-1:0] sel,
    input wire [2:0] cti,
    input wire [1:0] bte,
    output wire [DATA_W-1:0] dat_r,
    output wire ack, err, rty, stall,
    input wire sideband
);
  localparam NB = DATA_W / 8;
  localparam WORD_SHIFT = $clog2(NB);
  reg [31:0] ctl[0:63];
  reg last_cyc = 0;
  reg [63:0] cycle_count;
  wire pready, pslverr;
  reg pending = 0;
  reg held_we = 0;
  reg [ADDR_W-1:0] held_adr = 0;
  reg [DATA_W-1:0] held_data = 0;
  reg [DATA_W/8-1:0] held_sel = 0;
  assign stall = PIPELINED && (ctl[62] == 2 ? 1'b0 :
      ctl[62] == 3 ? cyc && !pready : pending || cycle_count % 5 == 2 || !rst_n);
  wire psel = PIPELINED && ctl[62] != 3 ? pending : cyc && stb;
  wire penable = PIPELINED && ctl[62] != 3 ? pending : stb;
  wire pwrite = PIPELINED && ctl[62] != 3 ? held_we : we;
  wire [ADDR_W-1:0] address = PIPELINED && ctl[62] != 3 ? held_adr : adr;
  wire [31:0] actual_address = WORD ? {address, {WORD_SHIFT{1'b0}}} : address;
  reg predicted_valid = 0;
  reg [31:0] predicted_address = 0;
  reg [2:0] predicted_cti = 0;
  reg predicted_we = 0;
  reg [DATA_W/8-1:0] predicted_sel = 0;
  wire predictive = REGISTERED_FEEDBACK && (ctl[62] == 4 || ctl[62] == 5);
  wire [31:0] paddr = predictive && predicted_valid ? predicted_address : actual_address;
  function [31:0] successor(input [31:0] a, input [2:0] c, input [1:0] b);
    reg [31:0] mask, step;
    begin
      mask = b == 0 ? 32'hffffffff : (NB << (b + 1)) - 1;
      step = a + NB;
      successor = c == 1 ? a : (a & ~mask) | (step & mask);
    end
  endfunction
  always @(posedge clk) begin
    if (!rst_n || !cyc) predicted_valid <= 0;
    else if (stb && (ack || err || rty)) begin
      if (predictive && predicted_valid &&
          {actual_address, we, sel} !== {predicted_address, predicted_we, predicted_sel})
        if (predicted_cti == 1) tb.nlv_fail_report("WB.RULE_4_35", NAME, 0);
        else tb.nlv_fail_report("WB.RULE_4_40", NAME, 0);
      predicted_valid <= cti == 1 || cti == 2;
      predicted_address <= successor(paddr, cti, bte);
      predicted_cti <= cti;
      predicted_we <= we;
      predicted_sel <= sel;
    end
  end
  wire [DATA_W-1:0] pwdata = PIPELINED && ctl[62] != 3 ? held_data : dat_w;
  wire [DATA_W/8-1:0] pstrb = PIPELINED && ctl[62] != 3 ? held_sel : sel;
  always @(posedge clk) begin
    if (!rst_n) pending <= 0;
    else if (PIPELINED) begin
      if (cyc && stb && !stall) begin
        pending <= 1;
        held_we <= we;
        held_adr <= adr;
        held_data <= dat_w;
        held_sel <= sel;
      end
      if (pending && pready) pending <= 0;
    end
  end
  wire [2:0] pprot = 0;
  reg [DATA_W-1:0] prdata;
  assign dat_r = prdata;
  assign ack = ctl[62] == 1 ? 1'b1 :
      predictive ? cyc && pready && !pslverr : psel && pready && !pslverr;
  assign err = psel && pslverr && !RETRY;
  assign rty = psel && pslverr && RETRY;
  nlv_wishbone_check #(.NAME(NAME), .ADDR_W(ADDR_W), .DATA_W(DATA_W), .PIPELINED(PIPELINED),
      .REGISTERED_FEEDBACK(REGISTERED_FEEDBACK), .WORD(WORD),
      .MASTER(1)) wb_check (
      .cti(cti), .bte(bte), .stall(stall), .clk(clk), .rst_n(rst_n), .cyc(cyc), .stb(stb), .we(we), .adr(adr),
      .dat_w(dat_w), .dat_r(dat_r), .sel(sel), .ack(ack), .err(err), .rty(rty), .constant_ack(ctl[62] == 1));
  `include "nlv_common.svh"
  reg [7:0] mem[0:MEM_BYTES-1];
  localparam WAIT_N = 0, READY_MODE = 1, READY_A1 = 2, READY_A2 = 3, ERR_DEFAULT = 15,
      OVR_I = 17, OVR_C = 21, QUIET = 35, BASE = 41, REG0_LO = 43, REG0_HI = 44,
      REG0_C = 45, REG1_LO = 47, REG1_HI = 48, REG1_C = 49, SEED = 54, ERRM_MASK = 55,
      ERRM_MATCH = 56, SLOW_MASK = 57, SLOW_MATCH = 58, SLOW_WAIT = 59, FIFO_EN = 60,
      FIFO_ADDR = 61, GAP_HI = 40, HANG_AT = 63;
  reg [63:0] n_b2b;
  reg [63:0] n_access, n_write, n_read, base;
  reg [31:0] waited, lfsr, low_run;
  reg ready_r, err_r, prev_psel, prev_penable, prev_rst, prev_pready, prev_done;
  reg [ADDR_W+DATA_W+DATA_W/8+3:0] held;
  integer i;
  reg [63:0] la;

  assign pready = (DIALECT == 2 || (ctl[62] == 1 || ctl[62] == 2)) ? 1'b1 : ready_r;
  assign pslverr = DIALECT == 2 ? 1'b0 : (ready_r && err_r);

  function [63:0] counter;
    input integer index;
    begin
      case (index)
        0: counter = n_access;
        1: counter = n_write;
        2: counter = n_read;
        8: counter = psel;
        10: counter = cyc;
        9: counter = n_b2b;
        15: counter = sideband;
        20: counter = cycle_count;
        default: counter = 0;
      endcase
    end
  endfunction

  function err_code;
    input [63:0] index;
    input [63:0] addr;
    integer e;
    begin
      if (ctl[REG0_HI] > ctl[REG0_LO] && addr >= ctl[REG0_LO] && addr < ctl[REG0_HI])
        err_code = ctl[REG0_C] != 0;
      else if (ctl[REG1_HI] > ctl[REG1_LO] && addr >= ctl[REG1_LO] && addr < ctl[REG1_HI])
        err_code = ctl[REG1_C] != 0;
      else
        err_code = ctl[ERR_DEFAULT] != 0;
      if (ctl[ERRM_MASK] != 0 && (addr & ctl[ERRM_MASK]) == ctl[ERRM_MATCH]) err_code = 1;
      for (e = 0; e < 4; e = e + 1)
        if (ctl[OVR_I+e] != 0 && ctl[OVR_I+e] - 1 == index) err_code = ctl[OVR_C+e] != 0;
    end
  endfunction

  task set_ctl;
    input integer index;
    input [31:0] value;
    begin
      if (index == BASE) base = n_access;
      if (index == SEED) lfsr = value == 0 ? 32'h1 : value;
      ctl[index] = value;
    end
  endtask

  initial begin
    for (i = 0; i < 64; i = i + 1) ctl[i] = 0;
    for (i = 0; i < MEM_BYTES; i = i + 1) mem[i] = nlv_target_byte(i, SALT);
    cycle_count = 0; n_access = 0; n_write = 0; n_read = 0; base = 0; waited = 0; lfsr = 32'h1;
    low_run = 0;
    n_b2b = 0;
    ready_r = 0; err_r = 0; prev_psel = 0; prev_penable = 0; prev_rst = 0; prev_pready = 0;
    prev_done = 0;
    held = 0; prdata = 0;
  end

  // HANG_AT n: access n - 1 after BASE waits SLOW_WAIT cycles in every ACK mode.
  wire hang = ctl[HANG_AT] != 0 && n_access - base == ctl[HANG_AT] - 1;

  // PREADY and PSLVERR settle before the clock edge that samples them; they
  // are registered from the cycle count of the current ACCESS phase.
  always @(negedge clk) begin
    if (predictive && predicted_valid && rst_n && cyc) begin
      err_r = err_code(n_access - base, paddr);
      if (!predicted_we)
        for (i = 0; i < NB; i = i + 1) prdata[i*8+:8] = mem[((paddr & ~(NB - 1)) + i) % MEM_BYTES];
    end
    if (!rst_n || !(psel && penable)) begin
      ready_r = DIALECT == 2 ||
          (predictive && rst_n && cyc && predicted_valid && ctl[62] == 4 && !hang);
      waited = 0;
    end else begin
      ready_r = ctl[READY_MODE] != 0
          ? nlv_ready_pattern(ctl[READY_MODE], ctl[READY_A1], ctl[READY_A2], cycle_count, waited, lfsr)
          : waited >= (ctl[SLOW_MASK] != 0 && (paddr & ctl[SLOW_MASK]) == ctl[SLOW_MATCH]
                       ? ctl[SLOW_WAIT] : ctl[WAIT_N]);
      if (REGISTERED_FEEDBACK && ctl[62] >= 4)
        ready_r = waited >= ((ctl[62] == 6 || !predicted_valid ? 1 : 0) +
                             (ctl[62] == 5 ? 2 : 0));
      if (hang) ready_r = waited >= ctl[SLOW_WAIT];
      err_r = err_code(n_access - base, paddr);
      la = paddr & ~(NB - 1);
      if (!pwrite)
        for (i = 0; i < NB; i = i + 1) prdata[i*8+:8] = mem[(la + i) % MEM_BYTES];
    end
  end

  always @(posedge clk) begin
    if (cyc != last_cyc)
      $fwrite(tb.nlv_fd, "{\"t\":%0.0f,\"p\":\"%0s\",\"k\":\"lv\",\"ch\":\"cyc\",\"v\":%0d}\n",
              ($realtime * 1000.0), NAME, cyc);
    if (PIPELINED && RETRY && rst_n && cyc && (stb || rty))
      $fwrite(tb.nlv_fd,
              "{\"t\":%0.0f,\"p\":\"%0s\",\"k\":\"wb\",\"stb\":%0d,\"stall\":%0d,\"rty\":%0d}\n",
              ($realtime * 1000.0), NAME, stb, stall, rty);
    last_cyc = cyc;
    cycle_count = cycle_count + 1;
    lfsr = nlv_lfsr_next(lfsr);
    if (!rst_n) begin
      if (prev_rst == 1'b1)
        $fwrite(tb.nlv_fd, "{\"t\":%0.0f,\"c\":%0d,\"p\":\"%0s\",\"k\":\"rst\",\"v\":0}\n",
                ($realtime * 1000.0), cycle_count, NAME);
      if (prev_rst == 1'b0 && cycle_count > 2 && psel !== 1'b0)
        tb.nlv_fail_report("WB.RULE_3_20", NAME, psel);
      prev_rst = 1'b0;
      prev_done = 0;
      waited = 0;
      low_run = 0;
    end else begin
      if (prev_rst == 1'b0)
        $fwrite(tb.nlv_fd, "{\"t\":%0.0f,\"c\":%0d,\"p\":\"%0s\",\"k\":\"rst\",\"v\":1}\n",
                ($realtime * 1000.0), cycle_count, NAME);
      prev_rst = 1'b1;
      if (!prev_psel) begin
        held = {paddr, pwdata, pstrb, pprot, pwrite};
        waited = 0;
      end
      if (psel && penable) begin
        if (pready) begin
          la = paddr & ~(NB - 1);
          if (pwrite && !pslverr)
            for (i = 0; i < NB; i = i + 1)
              if (DIALECT != 4 || pstrb[i]) mem[(la + i) % MEM_BYTES] = pwdata[i*8+:8];
          $fwrite(tb.nlv_fd,
                  "{\"t\":%0.0f,\"c\":%0d,\"p\":\"%0s\",\"k\":\"hs\",\"ch\":\"apb\",\"a\":\"%0h\",\"w\":%0d,\"d\":\"%0h\",\"s\":\"%0h\",\"pr\":%0d,\"r\":%0d,\"waits\":%0d}\n",
                  ($realtime * 1000.0), cycle_count, NAME, paddr, pwrite, pwrite ? pwdata : prdata,
                  DIALECT == 4 ? pstrb : {NB{1'b1}}, DIALECT == 4 ? pprot : 3'd0, pslverr, waited);
          if (REGISTERED_FEEDBACK)
            $fwrite(tb.nlv_fd,
                "{\"t\":%0.0f,\"c\":%0d,\"p\":\"%0s\",\"k\":\"wb_tag\",\"a\":\"%0h\",\"cti\":%0d,\"bte\":%0d,\"sel\":%0d,\"waits\":%0d}\n",
                ($realtime * 1000.0), cycle_count, NAME, paddr, cti, bte, sel, waited);
          if (REGISTERED_FEEDBACK && ctl[62] >= 4) waited = 0;
          n_access = n_access + 1;
          if (pwrite) n_write = n_write + 1;
          else begin
            n_read = n_read + 1;
            // A FIFO word: every read of it returns a new value.
            if (ctl[FIFO_EN] != 0 && la == ctl[FIFO_ADDR])
              for (i = 0; i < NB; i = i + 1) mem[(la + i) % MEM_BYTES] = mem[(la + i) % MEM_BYTES] + 1;
          end
        end else
          waited = waited + 1;
      end
      prev_done = psel && penable && pready;
      // An ACCESS waited GAP_HI cycles in a row without the timeout status.
      low_run = psel && penable && !pready ? low_run + 1 : 0;
      if (ctl[GAP_HI] != 0 && low_run == ctl[GAP_HI] && sideband !== 1'b1)
        tb.nlv_fail_report("CONTRACT.TIMEOUT.GAP", NAME, low_run);
    end
    prev_psel = psel;
    prev_penable = penable;
    prev_pready = pready;
  end
endmodule
