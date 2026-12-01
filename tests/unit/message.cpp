#include "core/message.hpp"
#include "core/ahb_outlet.hpp"
#include "core/atomic.hpp"
#include "core/axi4_initiator.hpp"
#include "core/axi4_outlet.hpp"
#include "core/axi4_packetizer.hpp"
#include "core/axi4_upsize.hpp"
#include "core/axi4_width_clamp.hpp"
#include "core/link_parity.hpp"
#include "core/log_bank_outlet.hpp"
#include "core/network_plan_profiles.hpp"
#include "core/piece_count.hpp"
#include "core/tilelink_uh_outlet.hpp"
#include "core/width_adapter.hpp"

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

TEST_CASE("Burst occupancy can encode every admitted full beat", "[message]") {
  using namespace nocloom::detail;
  for (unsigned data : {32U, 64U, 128U, 256U, 512U, 1024U}) {
    const unsigned expected = data == 1024 ? 8 : data == 512 ? 7 : 6;
    CHECK(burst_count_bits(data) == expected);
    for (const auto &fields : {burst_request_fields(data, {4, 8, true, 40}, 2),
                               burst_response_fields(data, {4, 8, true, 40}, 2)}) {
      const auto it =
          std::ranges::find(fields, std::string("count"), &std::pair<std::string, unsigned>::first);
      REQUIRE(it != fields.end());
      CHECK(it->second == expected);
      CHECK((1U << expected) > data / 8);
    }
  }
}

namespace {
std::uint64_t eval_comb_ir(const nocloom::detail::HardwareIR &ir,
                           const std::vector<std::uint64_t> &port_values,
                           nocloom::detail::ValueId root) {
  using namespace nocloom::detail;
  std::vector<std::uint64_t> vals(ir.values.size(), 0);
  const auto mask = [](unsigned w) -> std::uint64_t {
    return w >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << w) - 1;
  };
  for (std::size_t i = 0; i < ir.values.size(); ++i) {
    const auto &v = ir.values[i];
    const auto m = mask(v.width);
    switch (v.op) {
    case Op::Constant:
      vals[i] = v.literal & m;
      break;
    case Op::Input:
      vals[i] = port_values.at(v.input_port.index) & m;
      break;
    case Op::BitNot:
      vals[i] = (~vals[v.operands[0].index]) & m;
      break;
    case Op::BitAnd:
      vals[i] = (vals[v.operands[0].index] & vals[v.operands[1].index]) & m;
      break;
    case Op::BitOr:
      vals[i] = (vals[v.operands[0].index] | vals[v.operands[1].index]) & m;
      break;
    case Op::BitXor:
      vals[i] = (vals[v.operands[0].index] ^ vals[v.operands[1].index]) & m;
      break;
    case Op::Equal:
      vals[i] = vals[v.operands[0].index] == vals[v.operands[1].index] ? 1U : 0U;
      break;
    case Op::Select:
      vals[i] =
          (vals[v.operands[0].index] ? vals[v.operands[1].index] : vals[v.operands[2].index]) & m;
      break;
    default:
      FAIL("Unexpected combinational op in piece_count::merge");
    }
  }
  return vals.at(root.index);
}

unsigned port_width(const nocloom::detail::HardwareIR &ir, std::string_view name) {
  const auto it = std::ranges::find(ir.ports, name, &nocloom::detail::Port::name);
  REQUIRE(it != ir.ports.end());
  return it->width;
}
} // namespace

TEST_CASE("Three-bit response result width widens Weft fields and keeps two-bit default",
          "[message]") {
  using namespace nocloom::detail;
  BurstProfile narrow{4, 8, true, 32};
  CHECK(narrow.result_bits == 2);
  BurstProfile wide = narrow;
  wide.result_bits = 3;

  const auto field_width = [](const auto &fields, std::string_view name) {
    const auto it = std::ranges::find(fields, name, &std::pair<std::string, unsigned>::first);
    REQUIRE(it != fields.end());
    return it->second;
  };
  CHECK(field_width(burst_response_fields(64, narrow, 2), "result") == 2);
  CHECK(field_width(burst_response_fields(64, wide, 2), "result") == 3);
  CHECK(field_width(fragment_fields(true, 8, 2, narrow), "result") == 2);
  CHECK(field_width(fragment_fields(true, 8, 2, wide), "result") == 3);
  // Request layouts are unaffected by result_bits.
  CHECK(burst_request_fields(64, narrow, 2) == burst_request_fields(64, wide, 2));
}

TEST_CASE("Three-bit response result merge follows DECERR, SLVERR, TRANSFAULT, OKAY rules",
          "[message]") {
  using namespace nocloom::detail;
  logic::Logic l;
  const auto a = l.in("in", "a", 3);
  const auto b = l.in("in", "b", 3);
  const auto merged = piece_count::merge(l, a, b);
  l.out("out", "m", merged);
  const auto hw = l.finish("nocloom_merge3_test");
  REQUIRE(hw);
  const auto &ir = hw.value().ir;
  const auto port_index = [&](std::string_view name) -> std::size_t {
    const auto it = std::ranges::find(ir.ports, name, &Port::name);
    REQUIRE(it != ir.ports.end());
    return static_cast<std::size_t>(it - ir.ports.begin());
  };
  const auto pa = port_index("nl_in_a");
  const auto pb = port_index("nl_in_b");
  const auto drv = std::ranges::find_if(
      ir.drivers, [&](const Driver &d) { return ir.ports[d.port.index].name == "nl_out_m"; });
  REQUIRE(drv != ir.drivers.end());

  constexpr std::array<unsigned, 4> codes{result_ok, result_network_miss, result_target_error,
                                          result_translation_fault};
  const auto expected = [](unsigned x, unsigned y) -> unsigned {
    if (x == result_network_miss || y == result_network_miss)
      return result_network_miss;
    if (x == result_ok && y == result_ok)
      return result_ok;
    if (x == result_translation_fault && y == result_translation_fault)
      return result_translation_fault;
    return result_target_error;
  };
  for (unsigned x : codes) {
    for (unsigned y : codes) {
      CAPTURE(x, y);
      std::vector<std::uint64_t> inputs(ir.ports.size(), 0);
      inputs[pa] = x;
      inputs[pb] = y;
      CHECK(eval_comb_ir(ir, inputs, drv->value) == expected(x, y));
    }
  }
}

TEST_CASE("Three-bit response result merge with PREFETCHED prefers OKAY over PREFETCHED",
          "[message]") {
  using namespace nocloom::detail;
  logic::Logic l;
  const auto a = l.in("in", "a", 3);
  const auto b = l.in("in", "b", 3);
  const auto merged = piece_count::merge(l, a, b, true);
  const auto ok_a = piece_count::read_result_ok(l, a, true);
  l.out("out", "m", merged);
  l.out("out", "ok", ok_a);
  const auto hw = l.finish("nocloom_merge3_prefetch_test");
  REQUIRE(hw);
  const auto &ir = hw.value().ir;
  const auto port_index = [&](std::string_view name) -> std::size_t {
    const auto it = std::ranges::find(ir.ports, name, &Port::name);
    REQUIRE(it != ir.ports.end());
    return static_cast<std::size_t>(it - ir.ports.begin());
  };
  const auto pa = port_index("nl_in_a");
  const auto pb = port_index("nl_in_b");
  const auto drv_m = std::ranges::find_if(
      ir.drivers, [&](const Driver &d) { return ir.ports[d.port.index].name == "nl_out_m"; });
  const auto drv_ok = std::ranges::find_if(
      ir.drivers, [&](const Driver &d) { return ir.ports[d.port.index].name == "nl_out_ok"; });
  REQUIRE(drv_m != ir.drivers.end());
  REQUIRE(drv_ok != ir.drivers.end());

  constexpr std::array<unsigned, 5> codes{result_ok, result_network_miss, result_target_error,
                                          result_translation_fault, result_prefetched};
  const auto expected = [](unsigned x, unsigned y) -> unsigned {
    if (x == result_network_miss || y == result_network_miss)
      return result_network_miss;
    if (x == result_prefetched && y == result_prefetched)
      return result_prefetched;
    const bool x_ok = x == result_ok || x == result_prefetched;
    const bool y_ok = y == result_ok || y == result_prefetched;
    if (x_ok && y_ok)
      return result_ok;
    if (x == result_translation_fault && y == result_translation_fault)
      return result_translation_fault;
    return result_target_error;
  };
  for (unsigned x : codes) {
    for (unsigned y : codes) {
      CAPTURE(x, y);
      std::vector<std::uint64_t> inputs(ir.ports.size(), 0);
      inputs[pa] = x;
      inputs[pb] = y;
      CHECK(eval_comb_ir(ir, inputs, drv_m->value) == expected(x, y));
    }
  }
  for (unsigned x = 0; x < 8; ++x) {
    std::vector<std::uint64_t> inputs(ir.ports.size(), 0);
    inputs[pa] = x;
    const bool expect_ok = x == result_ok || x == result_prefetched || x == result_okaydirty;
    CHECK(eval_comb_ir(ir, inputs, drv_ok->value) == (expect_ok ? 1U : 0U));
  }
}

TEST_CASE("Tag match merge requires Pass on every piece and keeps None only when all are None",
          "[message]") {
  using namespace nocloom::detail;
  logic::Logic l;
  const auto a = l.in("in", "a", 2);
  const auto b = l.in("in", "b", 2);
  const auto merged = piece_count::merge_tag_match(l, a, b);
  l.out("out", "m", merged);
  const auto hw = l.finish("nocloom_merge_tag_match_test");
  REQUIRE(hw);
  const auto &ir = hw.value().ir;
  const auto port_index = [&](std::string_view name) -> std::size_t {
    const auto it = std::ranges::find(ir.ports, name, &Port::name);
    REQUIRE(it != ir.ports.end());
    return static_cast<std::size_t>(it - ir.ports.begin());
  };
  const auto pa = port_index("nl_in_a");
  const auto pb = port_index("nl_in_b");
  const auto drv = std::ranges::find_if(
      ir.drivers, [&](const Driver &d) { return ir.ports[d.port.index].name == "nl_out_m"; });
  REQUIRE(drv != ir.drivers.end());

  constexpr std::array<unsigned, 3> codes{tag_match_none, tag_match_fail, tag_match_pass};
  const auto expected = [](unsigned x, unsigned y) -> unsigned {
    if (x == tag_match_pass && y == tag_match_pass)
      return tag_match_pass;
    if (x == tag_match_none && y == tag_match_none)
      return tag_match_none;
    return tag_match_fail;
  };
  for (unsigned x : codes) {
    for (unsigned y : codes) {
      CAPTURE(x, y);
      std::vector<std::uint64_t> inputs(ir.ports.size(), 0);
      inputs[pa] = x;
      inputs[pb] = y;
      CHECK(eval_comb_ir(ir, inputs, drv->value) == expected(x, y));
    }
  }
}

TEST_CASE("Burst endpoints and converters propagate three-bit response result ports", "[message]") {
  using namespace nocloom::detail;
  {
    Axi4InitiatorProfile init{"s0", 64, 32, 4, 8, true, true, 0};
    init.result_bits = 3;
    const auto hw = lower_axi4_initiator(init);
    REQUIRE(hw);
    CHECK(port_width(hw.value().ir, "nl_wrsp_result") == 3);
    CHECK(port_width(hw.value().ir, "nl_rrsp_result") == 3);
    init.result_bits = 4;
    CHECK_FALSE(lower_axi4_initiator(init));
  }
  {
    Axi4OutletProfile out{"t0", 64, 4, 8, 2, true};
    out.result_bits = 3;
    const auto hw = lower_axi4_outlet(out);
    REQUIRE(hw);
    CHECK(port_width(hw.value().ir, "nl_wrsp_result") == 3);
    CHECK(port_width(hw.value().ir, "nl_rrsp_result") == 3);
    out.result_bits = 1;
    CHECK_FALSE(lower_axi4_outlet(out));
  }
  {
    Axi4WidthClampProfile clamp;
    clamp.name = "c0";
    clamp.data_bits = 64;
    clamp.windows = {{{0, 4096}, 2}};
    clamp.result_bits = 3;
    const auto hw = lower_axi4_width_clamp(clamp);
    REQUIRE(hw);
    CHECK(port_width(hw.value().ir, "nl_up_wrsp_result") == 3);
    CHECK(port_width(hw.value().ir, "nl_down_wrsp_result") == 3);
    CHECK(port_width(hw.value().ir, "nl_up_rrsp_result") == 3);
    CHECK(port_width(hw.value().ir, "nl_down_rrsp_result") == 3);
    clamp.result_bits = 4;
    CHECK_FALSE(lower_axi4_width_clamp(clamp));
  }
  {
    Axi4PacketizerProfile pkt;
    pkt.name = "p0";
    pkt.data_bits = 64;
    pkt.windows = {{{0, 4096}, 16, 4096, 8, 16, 8, 0, std::nullopt}};
    pkt.result_bits = 3;
    const auto hw = lower_axi4_packetizer(pkt);
    REQUIRE(hw);
    CHECK(port_width(hw.value().ir, "nl_up_wrsp_result") == 3);
    CHECK(port_width(hw.value().ir, "nl_down_wrsp_result") == 3);
    pkt.result_bits = 4;
    CHECK_FALSE(lower_axi4_packetizer(pkt));
  }
  {
    Axi4UpsizeProfile up;
    up.name = "u0";
    up.data_bits = 64;
    up.result_bits = 3;
    const auto hw = lower_axi4_upsize(up);
    REQUIRE(hw);
    CHECK(port_width(hw.value().ir, "nl_up_rrsp_result") == 3);
    CHECK(port_width(hw.value().ir, "nl_down_rrsp_result") == 3);
    up.result_bits = 4;
    CHECK_FALSE(lower_axi4_upsize(up));
  }
  {
    ApbBurstOutletProfile apb;
    apb.name = "a0";
    apb.result_bits = 3;
    const auto hw = lower_apb_burst_outlet(apb);
    REQUIRE(hw);
    CHECK(port_width(hw.value().ir, "nl_wrsp_result") == 3);
    CHECK(port_width(hw.value().ir, "nl_rrsp_result") == 3);
  }
  {
    LogBankOutletProfile lb;
    lb.name = "l0";
    lb.mapping = {0, 1U << lb.window_bits, 0};
    lb.result_bits = 3;
    const auto hw = lower_log_bank_outlet(lb);
    REQUIRE(hw);
    CHECK(port_width(hw.value().ir, "nl_wrsp_result") == 3);
    CHECK(port_width(hw.value().ir, "nl_rrsp_result") == 3);
  }
  {
    TileLinkUhOutletProfile tl;
    tl.packet.name = "tl0";
    tl.packet.result_bits = 3;
    const auto hw = lower_tilelink_uh_outlet(tl);
    REQUIRE(hw);
    CHECK(port_width(hw.value().ir, "nl_wrsp_result") == 3);
    CHECK(port_width(hw.value().ir, "nl_rrsp_result") == 3);
  }
  {
    BurstProfile burst{4, 8, true, 32};
    burst.result_bits = 3;
    const auto ser = lower_width_serializer({8, 4, true, 2, burst});
    REQUIRE(ser);
    CHECK(port_width(ser.value().ir, "nl_narrow_result") == 3);
    CHECK(port_width(ser.value().ir, "nl_wide_result") == 3);
    const auto des = lower_width_deserializer({8, 4, true, 2, burst});
    REQUIRE(des);
    CHECK(port_width(des.value().ir, "nl_narrow_result") == 3);
    CHECK(port_width(des.value().ir, "nl_wide_result") == 3);
  }
}

TEST_CASE("Weft memory tagging codes, granule group widths and layout", "[message]") {
  using namespace nocloom::detail;
  // Own internal codes are distinct, start at zero for none and fit in two bits.
  static_assert(tag_op_none == 0);
  static_assert(tag_op_update != tag_op_none);
  static_assert(tag_op_transfer != tag_op_none);
  static_assert(tag_op_match != tag_op_none);
  static_assert(tag_op_update == tag_op_fetch);
  static_assert(tag_op_update != tag_op_transfer);
  static_assert(tag_op_transfer != tag_op_match);
  static_assert(tag_op_update != tag_op_match);
  static_assert(tag_op_match < 4);

  static_assert(tag_match_none == 0);
  static_assert(tag_match_fail != tag_match_none);
  static_assert(tag_match_pass != tag_match_none);
  static_assert(tag_match_fail != tag_match_pass);
  static_assert(tag_match_pass < 4);

  // Granule groups per word size: one group for <= 16 bytes, word_bytes / 16 above.
  struct Expect {
    unsigned data_bits;
    unsigned groups;
    unsigned req_bits;
    unsigned rsp_bits;
  };
  const Expect table[] = {{32, 1, 5, 4},   {64, 1, 5, 4},    {128, 1, 5, 4},
                          {256, 2, 10, 8}, {512, 4, 20, 16}, {1024, 8, 40, 32}};
  const auto find_field = [](const auto &fields, std::string_view name) -> std::optional<unsigned> {
    const auto it = std::ranges::find(fields, name, &std::pair<std::string, unsigned>::first);
    return it == fields.end() ? std::nullopt : std::optional{it->second};
  };

  for (const auto &e : table) {
    CAPTURE(e.data_bits);
    const unsigned wb = e.data_bits / 8;
    CHECK(tag_granule_count(wb) == e.groups);
    CHECK(tag_granules_width(wb, false) == e.req_bits);
    CHECK(tag_granules_width(wb, true) == e.rsp_bits);

    BurstProfile off{4, 8, true, 32};
    CHECK_FALSE(off.memory_tags);
    CHECK_FALSE(off.tag_match);
    CHECK_FALSE(find_field(burst_request_fields(e.data_bits, off, 2), "tag_op").has_value());
    CHECK_FALSE(find_field(burst_request_fields(e.data_bits, off, 2), "granules").has_value());
    CHECK_FALSE(find_field(burst_response_fields(e.data_bits, off, 2), "tag_match").has_value());
    CHECK_FALSE(find_field(burst_response_fields(e.data_bits, off, 2), "granules").has_value());

    BurstProfile tags = off;
    tags.memory_tags = true;
    CHECK(find_field(burst_request_fields(e.data_bits, tags, 2), "tag_op") == 2U);
    CHECK(find_field(burst_request_fields(e.data_bits, tags, 2), "granules") == e.req_bits);
    CHECK_FALSE(find_field(burst_response_fields(e.data_bits, tags, 2), "tag_match").has_value());
    CHECK(find_field(burst_response_fields(e.data_bits, tags, 2), "granules") == e.rsp_bits);

    BurstProfile matched = tags;
    matched.tag_match = true;
    CHECK(find_field(burst_response_fields(e.data_bits, matched, 2), "tag_match") == 2U);
    CHECK(burst_request_fields(e.data_bits, tags, 2) ==
          burst_request_fields(e.data_bits, matched, 2));

    const auto frag_req = fragment_fields(false, wb, 2, matched);
    const auto frag_rsp = fragment_fields(true, wb, 2, matched);
    CHECK(find_field(frag_req, "tag_op") == 2U);
    CHECK(find_field(frag_rsp, "tag_match") == 2U);
    for (unsigned g = 0; g < e.groups; ++g) {
      const auto gname = "granules" + std::to_string(g);
      CHECK(find_field(frag_req, gname) == 5U);
      CHECK(find_field(frag_rsp, gname) == 4U);
      const auto byte_lane = payload_lane(gname);
      REQUIRE(byte_lane.has_value());
      CHECK(*byte_lane == g * 4U);
      CHECK(*byte_lane < wb / parity_lane_bytes);
    }
    CHECK_FALSE(find_field(frag_req, "granules" + std::to_string(e.groups)).has_value());
  }
  CHECK_FALSE(payload_lane("tag_op").has_value());
  CHECK_FALSE(payload_lane("tag_match").has_value());
}

TEST_CASE("Burst endpoints and converters carry memory tag Weft ports", "[message]") {
  using namespace nocloom::detail;
  {
    Axi4InitiatorProfile init{"s0", 256, 32, 4, 8, true, true, 0};
    init.memory_tags = true;
    init.tag_match = true;
    const auto hw = lower_axi4_initiator(init);
    REQUIRE(hw);
    CHECK(port_width(hw.value().ir, "nl_wreq_tag_op") == 2);
    CHECK(port_width(hw.value().ir, "nl_wreq_granules") == 10);
    CHECK(port_width(hw.value().ir, "nl_rreq_tag_op") == 2);
    CHECK(port_width(hw.value().ir, "nl_rreq_granules") == 10);
    CHECK(port_width(hw.value().ir, "nl_wrsp_tag_match") == 2);
    CHECK(port_width(hw.value().ir, "nl_wrsp_granules") == 8);
    CHECK(port_width(hw.value().ir, "nl_rrsp_tag_match") == 2);
    CHECK(port_width(hw.value().ir, "nl_rrsp_granules") == 8);
  }
  {
    Axi4OutletProfile out{"t0", 256, 4, 8, 2, true};
    out.memory_tags = true;
    out.tag_match = true;
    const auto hw = lower_axi4_outlet(out);
    REQUIRE(hw);
    CHECK(port_width(hw.value().ir, "nl_wreq_tag_op") == 2);
    CHECK(port_width(hw.value().ir, "nl_wreq_granules") == 10);
    CHECK(port_width(hw.value().ir, "nl_wrsp_tag_match") == 2);
    CHECK(port_width(hw.value().ir, "nl_rrsp_granules") == 8);
  }
  {
    Axi4WidthClampProfile clamp;
    clamp.name = "c0";
    clamp.data_bits = 256;
    clamp.windows = {{{0, 4096}, 3}};
    clamp.memory_tags = true;
    clamp.tag_match = true;
    const auto hw = lower_axi4_width_clamp(clamp);
    REQUIRE(hw);
    CHECK(port_width(hw.value().ir, "nl_down_wreq_tag_op") == 2);
    CHECK(port_width(hw.value().ir, "nl_down_wreq_granules") == 10);
    CHECK(port_width(hw.value().ir, "nl_up_wrsp_tag_match") == 2);
    CHECK(port_width(hw.value().ir, "nl_up_rrsp_granules") == 8);
  }
  {
    Axi4PacketizerProfile pkt;
    pkt.name = "p0";
    pkt.data_bits = 128;
    pkt.windows = {{{0, 4096}, 64, 4096, 16, 64, 16, 0, std::nullopt}};
    pkt.memory_tags = true;
    pkt.tag_match = true;
    const auto hw = lower_axi4_packetizer(pkt);
    REQUIRE(hw);
    CHECK(port_width(hw.value().ir, "nl_down_wreq_tag_op") == 2);
    CHECK(port_width(hw.value().ir, "nl_down_wreq_granules") == 5);
    CHECK(port_width(hw.value().ir, "nl_up_wrsp_tag_match") == 2);
    CHECK(port_width(hw.value().ir, "nl_up_rrsp_granules") == 4);
  }
  {
    Axi4UpsizeProfile up;
    up.name = "u0";
    up.data_bits = 256;
    up.memory_tags = true;
    up.tag_match = true;
    const auto hw = lower_axi4_upsize(up);
    REQUIRE(hw);
    CHECK(port_width(hw.value().ir, "nl_down_wreq_tag_op") == 2);
    CHECK(port_width(hw.value().ir, "nl_down_wreq_granules") == 10);
    CHECK(port_width(hw.value().ir, "nl_up_rrsp_granules") == 8);
  }
  {
    ApbBurstOutletProfile apb;
    apb.name = "a0";
    apb.memory_tags = true;
    apb.tag_match = true;
    const auto hw = lower_apb_burst_outlet(apb);
    REQUIRE(hw);
    CHECK(port_width(hw.value().ir, "nl_wrsp_tag_match") == 2);
    CHECK(port_width(hw.value().ir, "nl_rrsp_granules") == 4);
  }
  {
    LogBankOutletProfile lb;
    lb.name = "l0";
    lb.mapping = {0, 1U << lb.window_bits, 0};
    lb.memory_tags = true;
    lb.tag_match = true;
    const auto hw = lower_log_bank_outlet(lb);
    REQUIRE(hw);
    CHECK(port_width(hw.value().ir, "nl_wrsp_tag_match") == 2);
    CHECK(port_width(hw.value().ir, "nl_rrsp_granules") == 4);
  }
  {
    TileLinkUhOutletProfile tl;
    tl.packet.name = "tl0";
    tl.packet.memory_tags = true;
    tl.packet.tag_match = true;
    const auto hw = lower_tilelink_uh_outlet(tl);
    REQUIRE(hw);
    CHECK(port_width(hw.value().ir, "nl_wrsp_tag_match") == 2);
    CHECK(port_width(hw.value().ir, "nl_rrsp_granules") == 4);
  }
  {
    BurstProfile burst{4, 8, true, 32};
    burst.memory_tags = true;
    burst.tag_match = true;
    const auto ser = lower_width_serializer({32, 16, false, 2, burst});
    REQUIRE(ser);
    CHECK(port_width(ser.value().ir, "nl_wide_tag_op") == 2);
    CHECK(port_width(ser.value().ir, "nl_wide_granules0") == 5);
    CHECK(port_width(ser.value().ir, "nl_wide_granules1") == 5);
    CHECK(port_width(ser.value().ir, "nl_narrow_granules0") == 5);
    const auto des = lower_width_deserializer({32, 16, true, 2, burst});
    REQUIRE(des);
    CHECK(port_width(des.value().ir, "nl_narrow_tag_match") == 2);
    CHECK(port_width(des.value().ir, "nl_wide_tag_match") == 2);
    CHECK(port_width(des.value().ir, "nl_narrow_granules0") == 4);
    CHECK(port_width(des.value().ir, "nl_wide_granules0") == 4);
    CHECK(port_width(des.value().ir, "nl_wide_granules1") == 4);
  }
}

TEST_CASE("Burst atomic and pair_tag fields appear only on requests when enabled", "[message]") {
  using namespace nocloom::detail;
  const auto has_field = [](const auto &fields, std::string_view name) {
    return std::ranges::find(fields, name, &std::pair<std::string, unsigned>::first) !=
           fields.end();
  };
  const auto field_index = [](const auto &fields, std::string_view name) {
    const auto it = std::ranges::find(fields, name, &std::pair<std::string, unsigned>::first);
    REQUIRE(it != fields.end());
    return static_cast<std::size_t>(it - fields.begin());
  };

  BurstProfile base{4, 8, true, 32};
  base.exclusive = true;
  base.tag_bits = 3;
  CHECK_FALSE(base.atomic);
  CHECK(base.pair_tag_bits == 0);
  for (const auto &fields :
       {burst_request_fields(64, base, 2), burst_response_fields(64, base, 2),
        fragment_fields(false, 8, 2, base), fragment_fields(true, 8, 2, base)}) {
    CHECK_FALSE(has_field(fields, "atomic"));
    CHECK_FALSE(has_field(fields, "pair_tag"));
  }

  BurstProfile atomic = base;
  atomic.atomic = true;
  atomic.pair_tag_bits = 3;
  for (const auto &fields :
       {burst_request_fields(64, atomic, 2), fragment_fields(false, 8, 2, atomic)}) {
    const auto lock_idx = field_index(fields, "lock");
    const auto atomic_idx = field_index(fields, "atomic");
    const auto tag_idx = field_index(fields, "tag");
    const auto pair_idx = field_index(fields, "pair_tag");
    CHECK(atomic_idx == lock_idx + 1);
    CHECK(fields[atomic_idx].second == atomic_code_bits);
    CHECK(pair_idx == tag_idx + 1);
    CHECK(fields[pair_idx].second == 3);
  }
  // Responses never gain atomic or pair_tag fields.
  CHECK(burst_response_fields(64, atomic, 2) == burst_response_fields(64, base, 2));
  CHECK(fragment_fields(true, 8, 2, atomic) == fragment_fields(true, 8, 2, base));

  // Width adapters propagate atomic and pair_tag on requests only.
  const auto req_ser = lower_width_serializer({8, 4, false, 2, atomic});
  REQUIRE(req_ser);
  CHECK(port_width(req_ser.value().ir, "nl_wide_atomic") == atomic_code_bits);
  CHECK(port_width(req_ser.value().ir, "nl_narrow_atomic") == atomic_code_bits);
  CHECK(port_width(req_ser.value().ir, "nl_wide_pair_tag") == 3);
  CHECK(port_width(req_ser.value().ir, "nl_narrow_pair_tag") == 3);
  const auto req_des = lower_width_deserializer({8, 4, false, 2, atomic});
  REQUIRE(req_des);
  CHECK(port_width(req_des.value().ir, "nl_narrow_atomic") == atomic_code_bits);
  CHECK(port_width(req_des.value().ir, "nl_wide_atomic") == atomic_code_bits);
  CHECK(port_width(req_des.value().ir, "nl_narrow_pair_tag") == 3);
  CHECK(port_width(req_des.value().ir, "nl_wide_pair_tag") == 3);

  BurstProfile bad = base;
  bad.pair_tag_bits = 2;
  CHECK_FALSE(plan_width_adapter({8, 4, false, 2, bad}));
}

TEST_CASE("Internal atomic code maps every AWATOP encoding cleanly", "[message]") {
  using namespace nocloom::detail;
  std::array<bool, 64> seen_codes{};
  unsigned valid_count = 0;
  for (unsigned awatop = 0; awatop < 64; ++awatop) {
    CAPTURE(awatop);
    const auto cls = awatop_class(awatop);
    if (awatop == 0U) {
      CHECK(cls == AwatopClass::None);
      CHECK_FALSE(awatop_reserved(awatop));
      CHECK_FALSE(awatop_returns_data(awatop));
      const auto code = awatop_to_code(awatop);
      REQUIRE(code);
      CHECK(*code == 0U);
      CHECK(code_to_awatop(*code) == 0U);
      seen_codes[*code] = true;
      ++valid_count;
    } else if (awatop <= 0x0FU || awatop >= 0x32U) {
      CHECK(cls == AwatopClass::Reserved);
      CHECK(awatop_reserved(awatop));
      CHECK_FALSE(awatop_returns_data(awatop));
      CHECK_FALSE(awatop_to_code(awatop).has_value());
    } else if (awatop <= 0x1FU) {
      CHECK(cls == AwatopClass::Store);
      CHECK_FALSE(awatop_returns_data(awatop));
      const auto code = awatop_to_code(awatop);
      REQUIRE(code);
      CHECK(*code != 0U);
      CHECK_FALSE(atomic_returns_data(*code));
      CHECK(atomic_big_endian(*code) == (((awatop >> 3) & 1U) != 0U));
      CHECK(atomic_is_alu(*code));
      CHECK(code_to_awatop(*code) == awatop);
      CHECK_FALSE(seen_codes[*code]);
      seen_codes[*code] = true;
      ++valid_count;
    } else if (awatop <= 0x2FU) {
      CHECK(cls == AwatopClass::Load);
      CHECK(awatop_returns_data(awatop));
      const auto code = awatop_to_code(awatop);
      REQUIRE(code);
      CHECK(*code != 0U);
      CHECK(atomic_returns_data(*code));
      CHECK(atomic_big_endian(*code) == (((awatop >> 3) & 1U) != 0U));
      CHECK(atomic_is_alu(*code));
      CHECK(code_to_awatop(*code) == awatop);
      CHECK_FALSE(seen_codes[*code]);
      seen_codes[*code] = true;
      ++valid_count;
    } else if (awatop == 0x30U) {
      CHECK(cls == AwatopClass::Swap);
      CHECK(awatop_returns_data(awatop));
      const auto code = awatop_to_code(awatop);
      REQUIRE(code);
      CHECK(atomic_op(*code) == AtomicOp::Swap);
      CHECK(atomic_returns_data(*code));
      CHECK_FALSE(atomic_big_endian(*code));
      CHECK(code_to_awatop(*code) == awatop);
      CHECK_FALSE(seen_codes[*code]);
      seen_codes[*code] = true;
      ++valid_count;
    } else {
      CHECK(cls == AwatopClass::Compare);
      CHECK(awatop_returns_data(awatop));
      const auto low = awatop_to_code(awatop, false);
      const auto high = awatop_to_code(awatop, true);
      REQUIRE(low);
      REQUIRE(high);
      CHECK(*low != *high);
      CHECK(atomic_op(*low) == AtomicOp::CompareLow);
      CHECK(atomic_op(*high) == AtomicOp::CompareHigh);
      CHECK(atomic_is_compare(*low));
      CHECK(atomic_is_compare(*high));
      CHECK(atomic_returns_data(*low));
      CHECK(atomic_returns_data(*high));
      CHECK(code_to_awatop(*low) == awatop);
      CHECK(code_to_awatop(*high) == awatop);
      CHECK_FALSE(seen_codes[*low]);
      CHECK_FALSE(seen_codes[*high]);
      seen_codes[*low] = true;
      seen_codes[*high] = true;
      valid_count += 2;
    }
  }
  // 1 none + 16 store + 16 load + 1 swap + 2 compare = 36 distinct internal codes.
  CHECK(valid_count == 36U);
  for (unsigned code = 0; code < 64; ++code) {
    if (!seen_codes[code])
      CHECK_FALSE(code_to_awatop(code).has_value());
  }
  // Verify all eight Table A6.9 arithmetic encodings explicitly.
  CHECK(atomic_op(*awatop_to_code(0x10U)) == AtomicOp::Add);
  CHECK(atomic_op(*awatop_to_code(0x11U)) == AtomicOp::Clr);
  CHECK(atomic_op(*awatop_to_code(0x12U)) == AtomicOp::Eor);
  CHECK(atomic_op(*awatop_to_code(0x13U)) == AtomicOp::Set);
  CHECK(atomic_op(*awatop_to_code(0x14U)) == AtomicOp::Smax);
  CHECK(atomic_op(*awatop_to_code(0x15U)) == AtomicOp::Smin);
  CHECK(atomic_op(*awatop_to_code(0x16U)) == AtomicOp::Umax);
  CHECK(atomic_op(*awatop_to_code(0x17U)) == AtomicOp::Umin);
}

TEST_CASE("Atomic plan derivation propagates profile flags and atomic windows", "[message]") {
  using namespace nocloom;
  using namespace nocloom::detail;

  Definition d;
  d.schema_version = 10;
  d.name = "atomic_plan_probe";
  d.address_width = 32;
  d.reset_ports = {{"reset_n"}};
  d.clock_domains = {{.name = "main", .clock_port = "clk", .reset_port = "reset_n"}};

  Initiator cpu;
  cpu.name = "cpu";
  cpu.clock_domain = "main";
  cpu.protocol = Protocol::Axi5;
  cpu.data_width = 64;
  cpu.id_width = 3;
  cpu.len_width = 8;
  cpu.max_outstanding = 4;
  cpu.axi5 = Axi5Properties{};

  Initiator dma;
  dma.name = "dma";
  dma.clock_domain = "main";
  dma.protocol = Protocol::Axi5;
  dma.data_width = 32;
  dma.id_width = 2;
  dma.len_width = 4;
  dma.max_outstanding = 1;
  dma.axi5 = Axi5Properties{};

  d.initiators = {cpu, dma};

  Target ram;
  ram.name = "ram";
  ram.clock_domain = "main";
  ram.protocol = Protocol::Axi5;
  ram.data_width = 32;
  ram.id_width = 6;
  ram.len_width = 8;
  ram.axi5 = Axi5Properties{};
  ram.mappings = {{0x00000000ULL, 0x10000ULL}};

  Target uart;
  uart.name = "uart";
  uart.clock_domain = "main";
  uart.protocol = Protocol::Apb4;
  uart.data_width = 32;
  uart.mappings = {{0x10000ULL, 0x1000ULL}};

  d.targets = {ram, uart};
  d.connectivity = Connectivity{.all = true, .pairs = {}};

  auto planned = build_network_plan(d);
  REQUIRE(planned);
  auto plan = planned.value();

  // Validated input keeps atomic support off until validation admits it.
  CHECK_FALSE(plan.atomic);
  CHECK(plan.burst_pair_tag_bits == 0U);
  CHECK_FALSE(endpoint_burst(plan).atomic);
  CHECK_FALSE(transport_burst(plan).atomic);
  CHECK(initiator_profile(plan, 0).atomic_windows.empty());

  // Derive profiles directly on a plan with an atomic initiator and one native atomic target.
  const unsigned cpu_idx = plan.sources[0].name == "cpu" ? 0U : 1U;
  const unsigned dma_idx = 1U - cpu_idx;
  const unsigned ram_idx = plan.targets[0].name == "ram" ? 0U : 1U;
  const unsigned uart_idx = 1U - ram_idx;

  plan.sources[cpu_idx].axi5->atomic = true;
  plan.targets[ram_idx].atomic = AtomicAccess::Target;
  plan.targets[ram_idx].axi5->atomic = true;
  plan.atomic = true;
  plan.burst_pair_tag_bits = plan.burst_tag_bits;
  for (auto &pair : plan.pairs) {
    if (pair.source == cpu_idx && pair.target == ram_idx)
      pair.max_bytes = 16;
  }

  CHECK(plan.burst_tag_bits == 2U);
  CHECK(plan.burst_pair_tag_bits == 2U);
  CHECK(endpoint_burst(plan).atomic);
  CHECK(endpoint_burst(plan).pair_tag_bits == 2U);
  CHECK(transport_burst(plan).atomic);
  CHECK(transport_burst(plan).pair_tag_bits == 2U);

  const auto cpu_init = initiator_profile(plan, cpu_idx);
  CHECK(cpu_init.axi5_ports.atomic);
  CHECK(cpu_init.atomic);
  CHECK(cpu_init.pair_tag_bits == 2U);
  REQUIRE(cpu_init.atomic_windows.size() == 1U);
  CHECK(cpu_init.atomic_windows.front().window == AddressWindow{0x0ULL, 0x10000ULL});
  CHECK(cpu_init.atomic_windows.front().max_bytes == 16U);

  const auto dma_init = initiator_profile(plan, dma_idx);
  CHECK_FALSE(dma_init.axi5_ports.atomic);
  CHECK(dma_init.atomic);
  CHECK(dma_init.pair_tag_bits == 2U);
  CHECK(dma_init.atomic_windows.empty());

  const auto cpu_pkt = packet_profile(plan, cpu_idx);
  CHECK(cpu_pkt.atomic);
  CHECK(cpu_pkt.pair_tag_bits == 2U);
  const auto dma_pkt = packet_profile(plan, dma_idx);
  CHECK(dma_pkt.atomic);
  CHECK(dma_pkt.pair_tag_bits == 0U);

  const auto cpu_clamp = clamp_profile(plan, cpu_idx);
  CHECK(cpu_clamp.atomic);
  CHECK(cpu_clamp.pair_tag_bits == 2U);

  const auto ram_up = upsize_profile(plan, ram_idx);
  CHECK(ram_up.atomic);
  CHECK(ram_up.pair_tag_bits == 2U);

  const auto ram_out = axi4_outlet_profile(plan, ram_idx);
  CHECK(ram_out.atomic);
  CHECK(ram_out.pair_tag_bits == 2U);
  CHECK(ram_out.atomic_target == AtomicAccess::Target);
  CHECK(ram_out.axi5_ports.atomic);

  const auto uart_out = outlet_profile(plan, uart_idx);
  CHECK(uart_out.atomic);
  CHECK(uart_out.pair_tag_bits == 2U);
  const auto uart_hw = lower_apb_burst_outlet(uart_out);
  REQUIRE(uart_hw);
  CHECK(port_width(uart_hw.value().ir, "nl_wreq_atomic") == atomic_code_bits);
  CHECK(port_width(uart_hw.value().ir, "nl_wreq_pair_tag") == 2U);
}
