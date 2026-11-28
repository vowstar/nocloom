integer cycle=0, reads=0, read_beats=0, writes=0, write_beats=0, answers=0;
integer read_id[0:3], write_id[0:3], read_count[0:3], write_count[0:3];

always #5 clk=~clk;
task check(input ok, input [255:0] label);
  if(ok !== 1'b1) $fatal(1,"ASSERT_FAIL:%0s cycle=%0d",label,cycle);
endtask

always @(negedge clk) begin
  s_rready=(cycle%5!=0);
  s_bready=(cycle%3!=0);
  t_arready=(cycle%4!=0);
  t_awready=(cycle%4!=0);
  t_wready=(cycle%3!=0);
end

always @(posedge clk) if(reset_n) begin
  cycle=cycle+1;
  if(t_arvalid && t_arready) begin
    check(reads<4 && t_araddr==256+16*reads && t_arlen==1,"READ_REQUEST_ORDER");
    read_id[reads]=t_arid;
    reads=reads+1;
  end
  if(t_awvalid && t_awready) begin
    check(writes<4 && t_awaddr==512+16*writes && t_awlen==0,"WRITE_REQUEST_ORDER");
    write_id[writes]=t_awid;
    writes=writes+1;
  end
  if(t_wvalid && t_wready) begin
    check(t_wdata==100+write_beats && t_wlast && t_wstrb==15,"WRITE_DATA");
    write_beats=write_beats+1;
  end
  if(s_rvalid && s_rready) begin
    check(s_rid>=1 && s_rid<=3 && s_rresp==0,"READ_RESPONSE_ID");
    case(s_rid)
      1: check(s_rdata==1000+read_count[1]+8*(read_count[1]/2),"SAME_ID_READ_ORDER");
      2: check(s_rdata==1020+read_count[2],"SECOND_KEY_READ_DATA");
      3: check(s_rdata==1030+read_count[3],"REUSED_KEY_READ_DATA");
    endcase
    check(s_rlast==(read_count[s_rid]%2==1),"READ_LAST");
    read_count[s_rid]=read_count[s_rid]+1;
    read_beats=read_beats+1;
  end
  if(s_bvalid && s_bready) begin
    check(s_bid>=1 && s_bid<=3,"WRITE_RESPONSE_ID");
    check(s_bresp==(s_bid==1 && write_count[1]==1 ? 2 : 0),"SAME_ID_WRITE_ORDER");
    write_count[s_bid]=write_count[s_bid]+1;
    answers=answers+1;
  end
end

function integer key(input integer index);
  key=index<2 ? 1 : index;
endfunction

task send_read(input integer index);
  @(negedge clk);
  s_araddr=256+16*index; s_arid=key(index); s_arlen=1; s_arsize=2;
  s_arburst=1; s_arvalid=1;
  @(posedge clk); while(!s_arready) @(posedge clk);
  @(negedge clk); s_arvalid=0;
endtask

task read_beat(input integer index, input integer beat_index);
  @(negedge clk);
  t_rid=read_id[index]; t_rdata=1000+10*index+beat_index;
  t_rvalid=1; t_rlast=(beat_index==1);
  @(posedge clk); while(!t_rready) @(posedge clk);
  @(negedge clk); t_rvalid=0;
endtask

task send_write(input integer index);
  @(negedge clk);
  s_awaddr=512+16*index; s_awid=key(index); s_awsize=2; s_awburst=1;
  s_awvalid=1; s_wvalid=1; s_wdata=100+index; s_wlast=1; s_wstrb=15;
  fork
    begin
      @(posedge clk); while(!s_awready) @(posedge clk);
      @(negedge clk); s_awvalid=0;
    end
    begin
      @(posedge clk); while(!s_wready) @(posedge clk);
      @(negedge clk); s_wvalid=0;
    end
  join
endtask

task write_answer(input integer index, input integer code);
  @(negedge clk);
  t_bid=write_id[index]; t_bvalid=1; t_bresp=code;
  @(posedge clk); while(!t_bready) @(posedge clk);
  @(negedge clk); t_bvalid=0;
endtask

initial begin
  for(integer k=0;k<4;k=k+1) begin read_count[k]=0; write_count[k]=0; end
  repeat(10) @(negedge clk);
  reset_n=1;
  for(integer k=0;k<4;k=k+1) send_read(k);
  wait(reads==3);
  check(read_id[0]==read_id[1] && read_id[0]!=read_id[2],"SHARED_READ_KEY");
  read_beat(2,0);
  repeat(8) @(negedge clk);
  check(reads==3,"FULL_READ_POOL_BEFORE_RLAST");
  read_beat(2,1);
  wait(reads==4);
  check(read_id[3]==read_id[2],"REUSED_READ_ID");
  read_beat(0,0); read_beat(3,0); read_beat(0,1);
  read_beat(1,0); read_beat(3,1); read_beat(1,1);
  wait(read_beats==8);
  for(integer k=0;k<4;k=k+1) send_write(k);
  wait(writes==3 && write_beats>=3);
  repeat(8) @(negedge clk);
  check(writes==3,"FULL_WRITE_POOL");
  check(write_id[0]==write_id[1] && write_id[0]!=write_id[2],"SHARED_WRITE_KEY");
  write_answer(2,0);
  wait(writes==4 && write_beats==4);
  check(write_id[3]==write_id[2],"REUSED_WRITE_ID");
  write_answer(3,0); write_answer(0,0); write_answer(1,2);
  wait(answers==4);
  check(read_count[1]==4 && read_count[2]==2 && read_count[3]==2,"READ_COUNTS");
  check(write_count[1]==2 && write_count[2]==1 && write_count[3]==1,"WRITE_COUNTS");
  $display("CAPACITY_PASS read_beats=%0d writes=%0d cycles=%0d",read_beats,answers,cycle);
  $finish;
end
initial begin #100000; $fatal(1,"ASSERT_FAIL:ID_POOL_PROGRESS"); end
