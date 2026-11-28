localparam N=CAP+4, STRIDE=WORD_ADDR ? 1 : DATA_W/8;
localparam [DATA_W/8-1:0] FULL_SEL='1;
integer cycle=0, target_taken=0, target_done=0, source_done=0, peak=0;
integer phase_start=0, stall_cycles=0, first_take=0, full_cycle=0;
reg enable_reply=0, direction=0;

always #5 clk=~clk;
task nlv_fail_report(input string rule_name, input string who, input integer value);
  $fatal(1,"ASSERT_FAIL:%s %s value=%0d cycle=%0d",rule_name,who,value,cycle);
endtask
task check(input ok, input string rule_name);
  if(ok !== 1'b1) nlv_fail_report(rule_name,"capacity",CAP);
endtask
function [DATA_W-1:0] data_at(input integer index);
  data_at=64'h98abf01256000000+index;
endfunction

nlv_wishbone_check #(.NAME("source"),.PIPELINED(1),.DATA_W(DATA_W),.ADDR_W($bits(s_adr)),.WORD(WORD_ADDR)) source_check(
  .clk(clk),.rst_n(reset_n),.cyc(s_cyc),.stb(s_stb),.we(s_we),.stall(s_stall),
  .ack(s_ack),.err(s_err),.rty(1'b0),.constant_ack(1'b0),.adr(s_adr),.sel(s_sel),
  .dat_w(s_dat_w),.dat_r(s_dat_r),.cti(3'b0),.bte(2'b0));
nlv_wishbone_check #(.NAME("target"),.PIPELINED(1),.MASTER(1),.DATA_W(DATA_W),.ADDR_W($bits(t_adr)),
    .WORD(WORD_ADDR)) target_check(
  .clk(clk),.rst_n(reset_n),.cyc(t_cyc),.stb(t_stb),.we(t_we),.stall(t_stall),
  .ack(t_ack),.err(t_err),.rty(t_rty),.constant_ack(1'b0),.adr(t_adr),.sel(t_sel),
  .dat_w(t_dat_w),.dat_r(t_dat_r),.cti(3'b0),.bte(2'b0));

always @(negedge clk) begin
  t_stall=(cycle%7==2 || cycle%7==3);
  t_ack=0; t_err=0; t_rty=0;
  if(enable_reply && target_done<target_taken && cycle%5!=1) begin
    t_err=(target_done-phase_start==1);
    t_rty=(target_done-phase_start==3);
    t_ack=!t_err && !t_rty;
    t_dat_r=data_at(target_done);
  end
end

always @(posedge clk) if(reset_n) begin
  cycle=cycle+1;
  if(t_cyc && t_stb && t_stall) stall_cycles=stall_cycles+1;
  if(t_cyc && t_stb && !t_stall) begin
    check(t_adr==STRIDE*target_taken && t_we==direction && t_sel==FULL_SEL,"TARGET_REQUEST");
    if(direction) check(t_dat_w==data_at(target_taken),"TARGET_WRITE_DATA");
    if(target_taken==phase_start) first_take=cycle;
    target_taken=target_taken+1;
  end
  if(t_ack || t_err || t_rty) target_done=target_done+1;
  if(target_taken-target_done>peak) begin
    peak=target_taken-target_done;
    full_cycle=cycle;
  end
  check(target_taken-target_done<=CAP,"NO_REQUEST_BEYOND_CAPACITY");
  if(s_ack || s_err) begin
    check(s_err==(source_done-phase_start==1 || source_done-phase_start==3 ||
                  source_done==2*N), "TERMINATION_ORDER");
    if(s_ack && !direction)
      check(s_dat_r==data_at(source_done),"SOURCE_READ_DATA");
    source_done=source_done+1;
  end
end

task request(input integer index);
  @(negedge clk);
  s_stb=1; s_we=direction; s_adr=STRIDE*index; s_sel=FULL_SEL; s_dat_w=data_at(index);
  @(posedge clk); while(s_stall) @(posedge clk);
  @(negedge clk); s_stb=0;
endtask

task exercise(input reg write, input integer start);
  @(negedge clk);
  phase_start=start; direction=write; enable_reply=0; peak=0;
  fork
    for(integer k=0;k<N;k=k+1) request(start+k);
    begin
      wait(target_taken==start+CAP);
      repeat(5) @(negedge clk);
      check(target_taken==start+CAP && peak==CAP,"FILLED_CAPACITY");
      $display("WB_FILL capacity=%0d write=%0d cycles=%0d",CAP,write,full_cycle-first_take);
      enable_reply=1;
    end
  join
  wait(source_done==start+N);
  check(target_done==start+N,"TARGET_TERMINATIONS");
endtask

initial begin
  repeat(10) @(negedge clk);
  reset_n=1;
  @(negedge clk);
  s_cyc=1;
  exercise(0,0); exercise(1,N);
  @(negedge clk);
  enable_reply=0; direction=0; phase_start=2*N;
  request(2*N);
  wait(target_taken==2*N+1);
  check(!t_timed_out,"TIMEOUT_BEFORE_WAIT");
  wait(t_timed_out && source_done==2*N+1);
  repeat(10) @(negedge clk);
  check(t_cyc && !t_stb && target_taken==2*N+1,"TIMEOUT_STOPS_ISSUE");
  check(stall_cycles>0,"EXERCISED_STALL");
  $display("CAPACITY_PASS capacity=%0d completed=%0d cycles=%0d",CAP,source_done,cycle);
  $finish;
end
initial begin #200000; $fatal(1,"ASSERT_FAIL:WB_CAPACITY_PROGRESS"); end
