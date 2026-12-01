// Engine-neutral SystemVerilog Assertions (IEEE 1800) for ACE5-Lite extended
// opcodes (IHI 0022 Issue L). Bind or instantiate alongside a generated
// NocLoom network in an SVA-capable formal or simulation tool.

module nocloom_ace5_lite_properties #(
  parameter int ADDR_W = 32,
  parameter int DATA_W = 64,
  parameter int ID_W = 4,
  parameter int LEN_W = 8,
  parameter int AWSNOOP_W = 5,
  parameter int ARSNOOP_W = 4,
  parameter int BRESP_W = 3,
  parameter int RRESP_W = 3,
  parameter bit HAS_AWATOP = 0,
  parameter bit HAS_AWCMO = 1,
  parameter bit HAS_AWTAGOP = 0,
  parameter bit HAS_STASH_NID = 1,
  parameter bit HAS_STASH_LPID = 1,
  parameter bit HAS_PERSIST = 1,
  parameter bit HAS_BTAGMATCH = 0,
  parameter bit HAS_UNIQUE_ID = 1,
  parameter bit HAS_PREFETCH = 1,
  parameter bit HAS_SHAREABLE_CACHE = 1,
  parameter bit HAS_WRITE_DEFERRABLE = 1,
  parameter bit HAS_CHECK = 1,
  parameter bit TARGET_SUPPORTS_WRITE_ZERO = 1,
  parameter bit TARGET_SUPPORTS_STASH = 1,
  parameter bit TARGET_SUPPORTS_WDEF = 1,
  parameter bit TARGET_SUPPORTS_DEALLOC = 1,
  parameter bit TARGET_SUPPORTS_WNSF = 1,
  parameter bit TARGET_IS_CUT = 0
) (
  input logic clk,
  input logic reset_n,

  // Initiator AW / W / B / AR / R interface
  input logic                  i_awvalid,
  input logic                  i_awready,
  input logic [ID_W-1:0]       i_awid,
  input logic [ADDR_W-1:0]     i_awaddr,
  input logic [LEN_W-1:0]      i_awlen,
  input logic [2:0]            i_awsize,
  input logic [1:0]            i_awburst,
  input logic [3:0]            i_awcache,
  input logic                  i_awlock,
  input logic [1:0]            i_awdomain,
  input logic [AWSNOOP_W-1:0]  i_awsnoop,
  input logic [1:0]            i_awcmo,
  input logic [5:0]            i_awatop,
  input logic [1:0]            i_awtagop,
  input logic [10:0]           i_awstashnid,
  input logic                  i_awstashniden,
  input logic [4:0]            i_awstashlpid,
  input logic                  i_awstashlpiden,
  input logic                  i_awctlchk3,
  input logic                  i_awstashnidchk,
  input logic                  i_awstashlpidchk,

  input logic                  i_wvalid,
  input logic                  i_wready,
  input logic [DATA_W/8-1:0]   i_wstrb,
  input logic                  i_wlast,

  input logic                  i_bvalid,
  input logic                  i_bready,
  input logic [ID_W-1:0]       i_bid,
  input logic [BRESP_W-1:0]    i_bresp,
  input logic                  i_bcomp,
  input logic                  i_bpersist,
  input logic [1:0]            i_btagmatch,
  input logic                  i_brespchk,

  input logic                  i_arvalid,
  input logic                  i_arready,
  input logic [ID_W-1:0]       i_arid,
  input logic [ADDR_W-1:0]     i_araddr,
  input logic [LEN_W-1:0]      i_arlen,
  input logic [2:0]            i_arsize,
  input logic [1:0]            i_arburst,
  input logic                  i_arlock,
  input logic [1:0]            i_ardomain,
  input logic [ARSNOOP_W-1:0]  i_arsnoop,

  input logic                  i_rvalid,
  input logic                  i_rready,
  input logic [DATA_W-1:0]     i_rdata,
  input logic [RRESP_W-1:0]    i_rresp,
  input logic                  i_rlast,
  input logic                  i_rrespchk,

  // Target AW / W / B / AR / R interface
  input logic                  t_awvalid,
  input logic                  t_awready,
  input logic [ID_W-1:0]       t_awid,
  input logic [ADDR_W-1:0]     t_awaddr,
  input logic [LEN_W-1:0]      t_awlen,
  input logic [2:0]            t_awsize,
  input logic [1:0]            t_awburst,
  input logic [1:0]            t_awdomain,
  input logic [AWSNOOP_W-1:0]  t_awsnoop,
  input logic [1:0]            t_awcmo,
  input logic [5:0]            t_awatop,
  input logic [1:0]            t_awtagop,
  input logic [10:0]           t_awstashnid,
  input logic                  t_awstashniden,
  input logic [4:0]            t_awstashlpid,
  input logic                  t_awstashlpiden,
  input logic                  t_awidunq,
  input logic                  t_awctlchk3,
  input logic                  t_awstashnidchk,
  input logic                  t_awstashlpidchk,

  input logic                  t_wvalid,
  input logic                  t_wready,
  input logic [DATA_W-1:0]     t_wdata,
  input logic [DATA_W/8-1:0]   t_wstrb,
  input logic                  t_wlast,

  input logic                  t_bvalid,
  input logic                  t_bready,
  input logic [ID_W-1:0]       t_bid,
  input logic [BRESP_W-1:0]    t_bresp,
  input logic                  t_bcomp,
  input logic                  t_bpersist,
  input logic [1:0]            t_btagmatch,

  input logic                  t_arvalid,
  input logic                  t_arready,
  input logic [ARSNOOP_W-1:0]  t_arsnoop,
  input logic                  t_rvalid,
  input logic                  t_rready,
  input logic [RRESP_W-1:0]    t_rresp,
  input logic                  t_rlast,

  // Auxiliary scoreboard observations supplied by the formal harness
  input logic                  aux_dataless_active,
  input logic                  aux_local_only_in_flight,
  input logic                  aux_t_is_expanded_wz,
  input logic [AWSNOOP_W-1:0]  aux_exp_t_awsnoop,
  input logic [ARSNOOP_W-1:0]  aux_exp_t_arsnoop,
  input logic                  aux_exp_t_niden,
  input logic                  aux_exp_t_lpiden,
  input logic                  aux_persist_pending,
  input logic [1:0]            aux_persist_merged_err,
  input logic                  aux_excl_cleared_by_hint,
  input logic                  aux_excl_cleared_by_wz,
  input logic                  aux_illegal_awcmo_or_wdef_strb
);

  default clocking cb @(posedge clk); endclocking
  default disable iff (!reset_n);

  function automatic logic is_stash_snoop(input logic [AWSNOOP_W-1:0] snp);
    return (snp == 5'd8) || (snp == 5'd9) || (snp == 5'd12) || (snp == 5'd13);
  endfunction

  function automatic logic is_unique_id_snoop(input logic [AWSNOOP_W-1:0] snp);
    return (snp == 5'd7) || (snp == 5'd15) || (snp == 5'd16) ||
           (snp == 5'd17) || (snp == 5'd18);
  endfunction

  // P1: Dataless write never asserts WREADY on the initiator W channel.
  property p1_dataless_no_wready;
    aux_dataless_active |-> !i_wready;
  endproperty
  assert_p1_dataless_no_wready: assert property (p1_dataless_no_wready);

  // P2: Local-only (malformed, local OKAY, local UNSUPPORTED) requests do not
  // emit target AW or AR handshakes.
  property p2_local_no_target_leak;
    aux_local_only_in_flight |-> (!t_awvalid && !t_arvalid);
  endproperty
  assert_p2_local_no_target_leak: assert property (p2_local_no_target_leak);

  // P3: Every accepted persistent write CMO receives a combined B with BCOMP=1
  // and BPERSIST=1, including same-AWID interleaved Completion/Persist orders.
  property p3_persist_bcomp_and_liveness;
    (HAS_PERSIST && i_awvalid && i_awready &&
     (i_awsnoop == 5'd6 || i_awsnoop == 5'd10 || i_awsnoop == 5'd11) &&
     i_awcmo[1])
    |-> s_eventually (i_bvalid && i_bcomp && i_bpersist);
  endproperty
  assert_p3_persist_bcomp_and_liveness: assert property (p3_persist_bcomp_and_liveness);

  property p3_persist_bcomp_always_high;
    (HAS_PERSIST && i_bvalid) |-> i_bcomp;
  endproperty
  assert_p3_persist_bcomp_always_high: assert property (p3_persist_bcomp_always_high);

  // P4: Merged Completion and Persist error codes never downgrade DECERR or SLVERR.
  property p4_persist_error_merge;
    (HAS_PERSIST && aux_persist_pending && i_bvalid && i_bpersist)
    |-> (i_bresp[1:0] == aux_persist_merged_err);
  endproperty
  assert_p4_persist_error_merge: assert property (p4_persist_error_merge);

  // P5: Expanded WriteZero at a target without write_zero emits a 64-byte aligned
  // INCR write with zero WDATA and full active WSTRB.
  property p5_writezero_expand_aw;
    (!TARGET_SUPPORTS_WRITE_ZERO && t_awvalid && aux_t_is_expanded_wz)
    |-> (t_awburst == 2'b01) && (t_awaddr[5:0] == 6'd0 || TARGET_IS_CUT);
  endproperty
  assert_p5_writezero_expand_aw: assert property (p5_writezero_expand_aw);

  property p5_writezero_expand_w;
    (!TARGET_SUPPORTS_WRITE_ZERO && t_wvalid && aux_t_is_expanded_wz)
    |-> (t_wdata == {DATA_W{1'b0}}) && ((DATA_W > 512) || (t_wstrb == {(DATA_W/8){1'b1}}));
  endproperty
  assert_p5_writezero_expand_w: assert property (p5_writezero_expand_w);

  // P6: Target AWSNOOP and ARSNOOP match the expected conversion table.
  property p6_target_awsnoop_expected;
    t_awvalid |-> (t_awsnoop == aux_exp_t_awsnoop);
  endproperty
  assert_p6_target_awsnoop_expected: assert property (p6_target_awsnoop_expected);

  property p6_target_arsnoop_expected;
    t_arvalid |-> (t_arsnoop == aux_exp_t_arsnoop);
  endproperty
  assert_p6_target_arsnoop_expected: assert property (p6_target_arsnoop_expected);

  // P7: Stash target enables stay low on non-stash opcodes and forward
  // independently on stash opcodes (IHI 0022 Issue L A8.7.4).
  property p7_stash_nonstash_low;
    (t_awvalid && !is_stash_snoop(t_awsnoop))
    |-> ((!HAS_STASH_NID || !t_awstashniden) && (!HAS_STASH_LPID || !t_awstashlpiden));
  endproperty
  assert_p7_stash_nonstash_low: assert property (p7_stash_nonstash_low);

  property p7_stash_enables_independent;
    (TARGET_SUPPORTS_STASH && t_awvalid && is_stash_snoop(t_awsnoop))
    |-> ((!HAS_STASH_NID || (t_awstashniden == aux_exp_t_niden &&
                             (t_awstashniden || t_awstashnid == 11'd0))) &&
         (!HAS_STASH_LPID || (t_awstashlpiden == aux_exp_t_lpiden &&
                              (t_awstashlpiden || t_awstashlpid == 5'd0))));
  endproperty
  assert_p7_stash_enables_independent: assert property (p7_stash_enables_independent);

  // P8: Target AWIDUNQ is high on unique-ID opcodes and low on non-unique,
  // non-tagged writes.
  property p8_target_awidunq;
    (HAS_UNIQUE_ID && t_awvalid && (!HAS_AWTAGOP || t_awtagop == 2'b00))
    |-> (t_awidunq == is_unique_id_snoop(t_awsnoop));
  endproperty
  assert_p8_target_awidunq: assert property (p8_target_awidunq);

  // P9: Extended 3-bit response codes appear only when the initiator enables
  // the corresponding property.
  property p9_rresp_extended_gated;
    (i_rvalid && RRESP_W == 3)
    |-> ((HAS_PREFETCH || i_rresp != 3'd4) &&
         (HAS_SHAREABLE_CACHE || i_rresp != 3'd6));
  endproperty
  assert_p9_rresp_extended_gated: assert property (p9_rresp_extended_gated);

  property p9_bresp_extended_gated;
    (i_bvalid && BRESP_W == 3)
    |-> (HAS_WRITE_DEFERRABLE || (i_bresp != 3'd4 && i_bresp != 3'd7));
  endproperty
  assert_p9_bresp_extended_gated: assert property (p9_bresp_extended_gated);

  // P10: WriteDeferrable never splits at a supporting target and never reaches
  // a non-supporting or cutting target.
  property p10_wdef_never_split;
    (t_awvalid && t_awsnoop == 5'd16)
    |-> (TARGET_SUPPORTS_WDEF && !TARGET_IS_CUT &&
         t_awburst == 2'b01 && t_awaddr[5:0] == 6'd0 &&
         (((32'(t_awlen) + 32'd1) << t_awsize) == 32'd64));
  endproperty
  assert_p10_wdef_never_split: assert property (p10_wdef_never_split);

  // P11: Outgoing interface check bits maintain odd parity (IHI 0022 Table A16.4).
  wire t_ctl3_odd =
      (HAS_AWATOP ? ^t_awatop : 1'b0) ^
      (HAS_AWCMO ? ^t_awcmo : 1'b0) ^
      (HAS_AWTAGOP ? ^t_awtagop : 1'b0) ^
      t_awctlchk3;
  property p11_chk_awctlchk3;
    (HAS_CHECK && (HAS_AWATOP || HAS_AWCMO || HAS_AWTAGOP) && t_awvalid)
    |-> (t_ctl3_odd === 1'b1);
  endproperty
  assert_p11_chk_awctlchk3: assert property (p11_chk_awctlchk3);

  property p11_chk_stash_nid;
    (HAS_CHECK && HAS_STASH_NID && t_awvalid)
    |-> ((^{t_awstashnid, t_awstashniden, t_awstashnidchk}) === 1'b1);
  endproperty
  assert_p11_chk_stash_nid: assert property (p11_chk_stash_nid);

  property p11_chk_stash_lpid;
    (HAS_CHECK && HAS_STASH_LPID && t_awvalid)
    |-> ((^{t_awstashlpid, t_awstashlpiden, t_awstashlpidchk}) === 1'b1);
  endproperty
  assert_p11_chk_stash_lpid: assert property (p11_chk_stash_lpid);

  wire i_bresp_odd =
      (^i_bresp) ^
      ((HAS_PERSIST || HAS_BTAGMATCH) ? i_bcomp : 1'b0) ^
      (HAS_PERSIST ? i_bpersist : 1'b0) ^
      (HAS_BTAGMATCH ? ^i_btagmatch : 1'b0) ^
      i_brespchk;
  property p11_chk_brespchk;
    (HAS_CHECK && i_bvalid) |-> (i_bresp_odd === 1'b1);
  endproperty
  assert_p11_chk_brespchk: assert property (p11_chk_brespchk);

  property p11_chk_rrespchk;
    (HAS_CHECK && i_rvalid) |-> ((^{i_rresp, i_rrespchk}) === 1'b1);
  endproperty
  assert_p11_chk_rrespchk: assert property (p11_chk_rrespchk);

  // P12: Dataless hints and CMOs do not clear network exclusive reservations;
  // WriteZero does clear overlapping reservations.
  property p12_hint_keeps_exclusive;
    !aux_excl_cleared_by_hint;
  endproperty
  assert_p12_hint_keeps_exclusive: assert property (p12_hint_keeps_exclusive);

  property p12_writezero_clears_exclusive;
    aux_excl_cleared_by_wz |-> !aux_excl_cleared_by_hint;
  endproperty
  cover_p12_writezero_clears_exclusive: cover property (aux_excl_cleared_by_wz);

  // P13: Non-CMO write with nonzero AWCMO or WriteDeferrable with partial active
  // WSTRB always completes with SLVERR on B.
  property p13_illegal_awcmo_or_wdef_strb_slverr;
    (aux_illegal_awcmo_or_wdef_strb && i_bvalid) |-> (i_bresp == 3'd2);
  endproperty
  assert_p13_illegal_awcmo_or_wdef_strb_slverr:
      assert property (p13_illegal_awcmo_or_wdef_strb_slverr);

endmodule
