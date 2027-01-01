#include "core/exchange_composition.hpp"
#include "core/network_plan.hpp"
#include "core/network_plan_profiles.hpp"
#include <catch2/catch_test_macros.hpp>
#include <nocloom/generation.hpp>
#include <vector>

using namespace nocloom;

namespace {
Definition make_base_definition() {
  Definition d;
  d.schema_version = 10;
  d.name = "clamp_own_window";
  d.address_width = 32;
  d.reset_ports = {{"reset_n"}};
  d.clock_domains = {{"d0", "clk", "reset_n"}};
  d.clock_domains[0].gated = false;
  d.transport = TransportOptions{.max_outstanding = 1, .transport_word_bytes = 8};
  return d;
}

Initiator make_axi_initiator(std::string name, unsigned width = 64, unsigned len_width = 8,
                             unsigned outstanding = 4) {
  Initiator s{std::move(name), "d0"};
  s.protocol = Protocol::Axi4;
  s.data_width = width;
  s.id_width = 2;
  s.len_width = len_width;
  s.max_outstanding = outstanding;
  return s;
}

Target make_target(std::string name, Protocol proto, unsigned width,
                   std::vector<AddressMapping> mappings,
                   std::optional<unsigned> len_width = std::nullopt) {
  Target t{std::move(name), "d0", std::move(mappings)};
  t.protocol = proto;
  t.data_width = width;
  t.max_outstanding = 1;
  t.attributes = TargetAttributes::amba();
  if (len_width)
    t.len_width = *len_width;
  return t;
}

detail::NetworkPlan build_checked_plan(const Definition &d) {
  const auto valid = validate(d);
  for (const auto &diag : valid.diagnostics())
    UNSCOPED_INFO(diag.code << " [" << diag.field << "]: " << diag.message);
  REQUIRE(valid);
  auto plan = detail::build_network_plan(d);
  for (const auto &diag : plan.diagnostics())
    UNSCOPED_INFO(diag.code << " [" << diag.field << "]: " << diag.message);
  REQUIRE(plan);
  return std::move(plan).value();
}
} // namespace

TEST_CASE("Width clamp profiles include only windows reached by the initiator",
          "[clamp-own-window]") {
  SECTION("overlapping unreachable wide target is excluded") {
    auto d = make_base_definition();
    d.initiators = {make_axi_initiator("s0", 64, 4), make_axi_initiator("s1", 64, 4)};
    d.targets = {make_target("ta", Protocol::Axi4, 64, {{0x0, 0x1000}}, 8),
                 make_target("tb", Protocol::Apb4, 32, {{0x0, 0x2000}})};
    d.connectivity = Connectivity{.all = false, .pairs = {{"s0", "tb"}, {"s1", "ta"}}};

    const auto plan = build_checked_plan(d);
    const auto p0 = detail::clamp_profile(plan, 0, true);
    REQUIRE(p0.windows.size() == 1);
    CHECK(p0.windows[0] == std::pair{AddressWindow{0x0, 0x2000}, 2U});
    CHECK(p0.fixed_reject == std::vector<AddressWindow>{{0x0, 0x2000}});
    CHECK(p0.piece_len_bits.empty());
    CHECK(detail::lower_axi4_exchange_composition(plan));
  }

  SECTION("overlapping unreachable narrow target is excluded from fixed_reject") {
    auto d = make_base_definition();
    d.initiators = {make_axi_initiator("s0", 64, 4), make_axi_initiator("s1", 64, 4)};
    d.targets = {make_target("ta", Protocol::Apb4, 32, {{0x0, 0x1000}}),
                 make_target("tb", Protocol::Axi4, 64, {{0x0, 0x2000}}, 8),
                 make_target("tc", Protocol::Apb4, 32, {{0x4000, 0x1000}})};
    d.connectivity =
        Connectivity{.all = false, .pairs = {{"s0", "tb"}, {"s0", "tc"}, {"s1", "ta"}}};

    const auto plan = build_checked_plan(d);
    const auto p0 = detail::clamp_profile(plan, 0, true);
    CHECK(p0.windows == std::vector<std::pair<AddressWindow, unsigned>>{{{0x0, 0x2000}, 3U},
                                                                        {{0x4000, 0x1000}, 2U}});
    CHECK(p0.fixed_reject == std::vector<AddressWindow>{{0x4000, 0x1000}});
    CHECK(detail::lower_axi4_exchange_composition(plan));
  }

  SECTION("unreachable target length limit does not shadow reached target piece_len_bits") {
    auto d = make_base_definition();
    d.initiators = {make_axi_initiator("s0", 64, 8), make_axi_initiator("s1", 64, 8)};
    d.targets = {make_target("ta", Protocol::Axi4, 32, {{0x0, 0x1000}}, 6),
                 make_target("tb", Protocol::Axi4, 32, {{0x0, 0x2000}}, 4)};
    d.connectivity = Connectivity{.all = false, .pairs = {{"s0", "tb"}, {"s1", "ta"}}};

    const auto plan = build_checked_plan(d);
    const auto p0 = detail::clamp_profile(plan, 0, true);
    CHECK(p0.windows == std::vector<std::pair<AddressWindow, unsigned>>{{{0x0, 0x2000}, 2U}});
    CHECK(p0.piece_len_bits ==
          std::vector<std::pair<AddressWindow, unsigned>>{{{0x0, 0x2000}, 4U}});
    CHECK(detail::lower_axi4_exchange_composition(plan));
  }

  SECTION("unreachable address stripes are excluded while reached stripes remain") {
    auto d = make_base_definition();
    d.initiators = {make_axi_initiator("s0", 64, 8), make_axi_initiator("s1", 64, 8)};
    d.targets = {make_target("ta0", Protocol::Axi4, 32, {}, 4),
                 make_target("ta1", Protocol::Axi4, 32, {}, 4),
                 make_target("tb", Protocol::Apb4, 32, {{0x4000, 0x1000}})};
    d.address_stripes = {AddressStripe{
        .name = "st",
        .base = 0x0,
        .size = 0x2000,
        .stripe_bytes = 64,
        .members = {{"ta0", 0, 0}, {"ta1", 0, 0}},
        .line_bytes = 64,
    }};
    d.connectivity =
        Connectivity{.all = false, .pairs = {{"s0", "tb"}, {"s1", "ta0"}, {"s1", "ta1"}}};

    const auto plan = build_checked_plan(d);
    const auto p0 = detail::clamp_profile(plan, 0, true);
    CHECK(p0.windows == std::vector<std::pair<AddressWindow, unsigned>>{{{0x4000, 0x1000}, 2U}});
    CHECK(p0.piece_len_bits.empty());
    CHECK(p0.fixed_reject == std::vector<AddressWindow>{{0x4000, 0x1000}});

    const auto p1 = detail::clamp_profile(plan, 1, true);
    CHECK(p1.windows == std::vector<std::pair<AddressWindow, unsigned>>{{{0x0, 0x2000}, 2U}});
    CHECK(p1.piece_len_bits ==
          std::vector<std::pair<AddressWindow, unsigned>>{{{0x0, 0x2000}, 4U}});
    CHECK(p1.fixed_reject == std::vector<AddressWindow>{{0x0, 0x2000}});
    CHECK(detail::lower_axi4_exchange_composition(plan));
  }

  SECTION("partial target flows and aliases keep only reached routes") {
    auto d = make_base_definition();
    d.initiators = {make_axi_initiator("s0", 64, 4), make_axi_initiator("s1", 64, 4),
                    make_axi_initiator("s2", 64, 4)};
    auto ta = make_target("ta", Protocol::Axi4, 64, {{0x0, 0x1000}}, 8);
    auto tb = make_target(
        "tb", Protocol::Apb4, 32,
        {{0x0, 0x2000, 0, {}, 0}, {0x8000, 0x1000, 0, {}, 0}, {0x10000, 0x1000, 0, {}, 1}});
    tb.flows = 2;
    auto td = make_target("td", Protocol::Apb4, 32, {{0x14000, 0x200}});
    d.targets = {ta, tb, td};
    d.connectivity = Connectivity{.all = false,
                                  .pairs = {{"s0", "tb", std::nullopt, 0U},
                                            {"s1", "ta"},
                                            {"s2", "tb", std::nullopt, 1U},
                                            {"s2", "td"}}};

    const auto plan = build_checked_plan(d);
    const auto p0 = detail::clamp_profile(plan, 0, true);
    CHECK(p0.windows == std::vector<std::pair<AddressWindow, unsigned>>{{{0x0, 0x2000}, 2U},
                                                                        {{0x8000, 0x1000}, 2U}});
    CHECK(p0.fixed_reject == std::vector<AddressWindow>{{0x0, 0x2000}, {0x8000, 0x1000}});
    CHECK(detail::lower_axi4_exchange_composition(plan));
  }

  SECTION("a covered narrower target needs no width clamp") {
    auto d = make_base_definition();
    d.initiators = {make_axi_initiator("s0", 128, 4), make_axi_initiator("s1", 128, 4)};
    const auto covered = make_target("tn", Protocol::Axi4, 32, {{0x0, 0x1000}}, 8);
    const auto wide = make_target("tw", Protocol::Axi4, 128, {{0x0, 0x800}, {0x800, 0x800}}, 8);
    const auto other = make_target("tx", Protocol::Axi4, 32, {{0x40000, 0x1000}}, 8);
    for (const bool unreached : {false, true}) {
      d.targets = {covered, wide};
      d.connectivity = Connectivity{.all = false, .pairs = {{"s0", "tn"}, {"s0", "tw"}}};
      if (unreached) {
        d.targets.push_back(other);
        d.connectivity->pairs.push_back({"s1", "tx"});
      } else {
        d.connectivity->pairs.push_back({"s1", "tw"});
        d.connectivity->pairs.push_back({"s1", "tn"});
      }
      const auto plan = build_checked_plan(d);
      CHECK_FALSE(plan.sources[0].clamp);
      CHECK(plan.sources[1].clamp.has_value() == unreached);
      CHECK(detail::lower_axi4_exchange_composition(plan));
    }
  }
}
