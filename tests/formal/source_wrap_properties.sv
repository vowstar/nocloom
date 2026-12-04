// SPDX-License-Identifier: Apache-2.0
// Two outstanding reads wrap through four words. The first starts in lane 3 with
// byte beats. The second starts in lane 2 with halfword beats. Responses may interleave.
module source_wrap_formal_top (
  input logic nl_clk, nl_reset_n, offer_request, request_ready, response_ready,
  input logic offer_word, return_tag,
  input logic [31:0] word_data,
  input logic [1:0] word_result, user0, user1,
  input logic word_error,
  input logic sample_tag,
  input logic [3:0] sample_offset,
  input logic [7:0] sample_byte,
  input logic [1:0] sample_result,
  input logic sample_error
);
  default clocking cb @(posedge nl_clk); endclocking
  default disable iff (!nl_reset_n);

  logic [1:0] accepted, issued;
  logic [2:0] words [2];
  logic [4:0] beats [2];
  wire req_tag = accepted[0];
  wire req_valid = offer_request && accepted != 2;
  wire [31:0] start_address = req_tag ? 32'h142 : 32'h103;
  wire req_accept, out_req, out_req_tag, word_ready, out_valid, out_tag;
  wire [31:0] out_address, out_data;
  wire [7:0] out_length;
  wire [2:0] out_size;
  wire [1:0] out_burst, out_result, out_user;
  wire out_first, out_last, out_error, out_id;
  wire word_fire = offer_word && word_ready;
  wire out_fire = out_valid && response_ready;
  wire [3:0] offset = out_tag ? 4'(2 + 2 * beats[1]) : 4'(3 + beats[0]);
  wire [1:0] word_index = offset[3:2];
  wire lane_selected = out_tag ? offset[3:1] == sample_offset[3:1] : offset == sample_offset;

  nocloom_axi4_packetizer_probe dut (
    .nl_clk, .nl_reset_n,
    .nl_up_rreq_valid(req_valid), .nl_up_rreq_ready(req_accept),
    .nl_up_rreq_address(start_address), .nl_up_rreq_start_address(start_address),
    .nl_up_rreq_tag(req_tag), .nl_up_rreq_id(req_tag), .nl_up_rreq_write(1'b0),
    .nl_up_rreq_length(req_tag ? 8'd7 : 8'd15), .nl_up_rreq_size({2'b0, req_tag}),
    .nl_up_rreq_burst(2'd2), .nl_up_rreq_cache(4'd3), .nl_up_rreq_protection(3'd0),
    .nl_up_rreq_count(req_tag ? 6'd2 : 6'd1), .nl_up_rreq_error(1'b0),
    .nl_up_rreq_first(1'b1), .nl_up_rreq_last(1'b1), .nl_up_rreq_data(32'b0),
    .nl_up_rreq_be(4'b0), .nl_up_rreq_ends(1'b0), .nl_up_rreq_wrap_end(1'b0),
    .nl_down_rreq_valid(out_req), .nl_down_rreq_ready(request_ready),
    .nl_down_rreq_address(out_address), .nl_down_rreq_length(out_length),
    .nl_down_rreq_size(out_size), .nl_down_rreq_burst(out_burst), .nl_down_rreq_tag(out_req_tag),
    .nl_down_rrsp_valid(offer_word), .nl_down_rrsp_ready(word_ready),
    .nl_down_rrsp_tag(return_tag), .nl_down_rrsp_id(return_tag), .nl_down_rrsp_data(word_data),
    .nl_down_rrsp_result(word_result), .nl_down_rrsp_error(word_error),
    .nl_down_rrsp_user(return_tag ? user1 : user0),
    .nl_down_rrsp_first(words[return_tag] == 0), .nl_down_rrsp_last(words[return_tag] == 3),
    .nl_down_rrsp_address(32'b0), .nl_down_rrsp_count(6'd4),
    .nl_up_rrsp_valid(out_valid), .nl_up_rrsp_ready(response_ready), .nl_up_rrsp_tag(out_tag),
    .nl_up_rrsp_id(out_id), .nl_up_rrsp_data(out_data), .nl_up_rrsp_result(out_result),
    .nl_up_rrsp_error(out_error), .nl_up_rrsp_user(out_user),
    .nl_up_rrsp_first(out_first), .nl_up_rrsp_last(out_last)
  );

  always_ff @(posedge nl_clk or negedge nl_reset_n) begin
    if (!nl_reset_n) begin
      accepted <= '0;
      issued <= '0;
      words[0] <= '0;
      words[1] <= '0;
      beats[0] <= '0;
      beats[1] <= '0;
    end else begin
      if (req_valid && req_accept) accepted <= accepted + 1'b1;
      if (out_req && request_ready) issued[out_req_tag] <= 1'b1;
      if (word_fire) words[return_tag] <= words[return_tag] + 1'b1;
      if (out_fire) beats[out_tag] <= beats[out_tag] + 1'b1;
    end
  end

  // Choose any tag and byte. The target supplies its arbitrary value when it
  // reaches the selected word. The outlet carries the first word's user bits.
  a_sample: assume property (1'b1 |=> $stable({sample_tag, sample_offset, sample_byte,
                                               sample_result, sample_error, user0, user1}));
  a_request_hold: assume property (req_valid && !req_accept |=> offer_request);
  a_return: assume property (offer_word |-> issued[return_tag] && words[return_tag] < 4);
  a_return_hold: assume property (offer_word && !word_ready |=> offer_word &&
                                   $stable({return_tag, word_data, word_result, word_error}));
  a_selected_word: assume property (offer_word && return_tag == sample_tag &&
    words[return_tag] == {1'b0, sample_offset[3:2]} |->
    word_data[8 * sample_offset[1:0] +: 8] == sample_byte &&
    word_result == sample_result && word_error == sample_error);

  p_request: assert property (out_req |->
    out_address == (out_req_tag ? 32'h140 : 32'h100) &&
    out_length == 3 && out_size == 2 && out_burst == 2 && !issued[out_req_tag]);
  p_frame: assert property (out_valid |-> issued[out_tag] && out_id == out_tag &&
    beats[out_tag] < (out_tag ? 8 : 16) && out_first == (beats[out_tag] == 0) &&
    out_last == (beats[out_tag] == (out_tag ? 7 : 15)));
  p_byte: assert property (out_valid && out_tag == sample_tag && lane_selected |->
    out_data[8 * sample_offset[1:0] +: 8] == sample_byte);
  p_status: assert property (out_valid && out_tag == sample_tag && word_index == sample_offset[3:2]
                              |-> out_result == sample_result && out_error == sample_error);
  p_user: assert property (out_valid |-> out_user == (out_tag ? user1 : user0));
  p_stall: assert property (out_valid && !response_ready |=> out_valid &&
    $stable({out_tag, out_data, out_error, out_result, out_user, out_first, out_last}));

  for (genvar t = 0; t < 2; t++) begin : g_tag
    wire saved_tail = words[t] == 4 && beats[t] >= (t ? 7 : 13) && beats[t] < (t ? 8 : 16);
    p_tail_release: assert property (saved_tail |->
      s_eventually (out_fire && out_tag == 1'(t) && out_last));
    c_tail_stall: cover property (saved_tail && out_valid && out_tag == 1'(t) && !response_ready
                                  ##1 out_fire && out_tag == 1'(t));
  end
  a_receiver_progress: assume property (1'b1 |-> s_eventually response_ready);
  c_interleaved_words: cover property (words[0] > 0 && words[0] < 4 && words[1] > 0);
  c_both_complete: cover property (beats[0] == 16 && beats[1] == 8);
endmodule
