#include "core/message.hpp"
#include "core/ahb_outlet.hpp"
#include "core/axi4_initiator.hpp"
#include "core/axi4_outlet.hpp"
#include "core/axi4_packetizer.hpp"
#include "core/axi4_upsize.hpp"
#include "core/axi4_width_clamp.hpp"
#include "core/log_bank_outlet.hpp"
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
