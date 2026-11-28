integer sent=0, accepted=0, answered=0, returned=0;
// One write first: its beat must reach the target and its B return OKAY.
reg aw_sent=0, w_sent=0, write_taken=0, write_acked=0, written=0;
always #5 clk=~clk;

task nlv_fail_report(input string rule_name, input string who, input integer value);
  $fatal(1,"ASSERT_FAIL:%s %s value=%0d",rule_name,who,value);
endtask
nlv_wishbone_check #(.NAME("target"),.PIPELINED(1),.MASTER(1)) target_check(
  .clk(clk),.rst_n(reset_n),.cyc(t_cyc),.stb(t_stb),.we(t_we),.stall(t_stall),
  .ack(t_ack),.err(t_err),.rty(t_rty),.constant_ack(1'b0),.adr(t_adr),.sel(t_sel),
  .dat_w(t_dat_w),.dat_r(t_dat_r),.cti(3'b0),.bte(2'b0));

always @(posedge clk) if(reset_n) begin
  if(s_awvalid && s_awready) aw_sent=1;
  if(s_wvalid && s_wready) w_sent=1;
  if(s_bvalid && s_bready) begin
    if(s_bid!=3 || s_bresp!=0) $fatal(1,"ASSERT_FAIL:WRITE_RESPONSE");
    written=1;
  end
  if(s_arvalid && s_arready) sent=1;
  if(t_cyc && t_stb && !t_stall) begin
    if(!written) begin
      if(t_adr!='h800 || !t_we || t_sel!={DATA_W/8{1'b1}} || t_dat_w!={DATA_W/16{16'h5a3c}})
        $fatal(1,"ASSERT_FAIL:TARGET_WRITE");
      write_taken=1;
    end else begin
      if(t_adr!=DATA_W/8*accepted || t_we || t_sel!={DATA_W/8{1'b1}})
        $fatal(1,"ASSERT_FAIL:TARGET_REQUEST");
      accepted=accepted+1;
    end
  end
  if(t_ack) begin
    if(!written) write_acked=1;
    else answered=answered+1;
  end
  if(s_rvalid && s_rready) begin
    if(s_rid!=5 || s_rlast!=(returned==31)) $fatal(1,"ASSERT_FAIL:FRAMING");
    if(returned<CAP) begin
      if(s_rdata!=101+returned || s_rresp!=0) $fatal(1,"ASSERT_FAIL:BUFFERED_DATA");
    end else if(s_rresp!=2 || s_rdata!=0) $fatal(1,"ASSERT_FAIL:TIMEOUT_DATA");
    returned=returned+1;
  end
end

always @(negedge clk) if(reset_n) begin
  s_awvalid=!aw_sent; s_awid=3; s_awaddr='h800; s_awlen=0; s_awsize=$clog2(DATA_W/8);
  s_awburst=1; s_awcache=3;
  s_wvalid=!w_sent; s_wdata={DATA_W/16{16'h5a3c}}; s_wstrb={DATA_W/8{1'b1}}; s_wlast=1; s_bready=1;
  s_arvalid=written && !sent; s_arid=5; s_arlen=31; s_arsize=$clog2(DATA_W/8); s_arburst=1; s_arcache=3;
  t_ack=t_cyc && (written ? answered<accepted && answered<CAP : write_taken && !write_acked);
  if(t_ack) t_dat_r=101+answered;
end

initial begin
  repeat(12) @(negedge clk); reset_n=1;
  wait(answered==CAP);
  repeat(130) @(negedge clk);
  if(accepted<=answered) $fatal(1,"ASSERT_FAIL:NO_TARGET_WAIT");
  if(t_timed_out) $fatal(1,"ASSERT_FAIL:TIMEOUT_WHILE_BUFFERED");
  s_rready=1;
  wait(returned==32 && t_timed_out);
  $display("CAPACITY_PASS preserved=%0d errored=%0d target_accepted=%0d",answered,returned-answered,accepted);
  $finish;
end
initial begin #100000; $fatal(1,"ASSERT_FAIL:PROGRESS"); end
