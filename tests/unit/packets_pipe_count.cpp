#include "core/axi4_packetizer.hpp"
#include "core/network_plan.hpp"
#include "core/network_plan_profiles.hpp"
#include <algorithm>
#include <bit>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <nocloom/generation.hpp>

using namespace nocloom;

namespace {
Definition definition(PipeSlice slice, unsigned outstanding, NarrowBursts narrow,
                      unsigned target_width) {
  Definition d;
  d.schema_version = 10;
  d.name = "packets_pipe_count";
  d.address_width = 32;
  d.reset_ports = {{"reset_n"}};
  d.clock_domains = {{"main", "clk", "reset_n"}};
  d.clock_domains[0].gated = false;
  d.transport = TransportOptions{.max_outstanding = 1, .transport_word_bytes = 8};
  Initiator s{"s0", "main"};
  s.protocol = Protocol::Axi4;
  s.data_width = 64;
  s.id_width = 3;
  s.len_width = 8;
  s.max_outstanding = outstanding;
  s.narrow_bursts = narrow;
  s.pipes.packets.slice = slice;
  d.initiators = {s};
  Target t{"t0", "main", {{0, 0x10000}}};
  t.protocol = Protocol::Axi4;
  t.data_width = target_width;
  t.max_outstanding = 16;
  t.len_width = 8;
  t.attributes = TargetAttributes::amba();
  d.targets = {t};
  return d;
}
detail::Axi4PacketizerProfile profile_of(const Definition &d) {
  auto plan = detail::build_network_plan(d);
  for (const auto &diag : plan.diagnostics())
    UNSCOPED_INFO(diag.code << " [" << diag.field << "]: " << diag.message);
  REQUIRE(plan);
  return detail::packet_profile(plan.value(), 0);
}
unsigned state_bits(const detail::Axi4PacketizerProfile &profile) {
  return detail::axi4_packetizer_state_bits(profile).first;
}
} // namespace

TEST_CASE("The piece counter holds the pool and the packets pipe", "[packets-pipe-count]") {
  const auto slice =
      GENERATE(PipeSlice::None, PipeSlice::Forward, PipeSlice::Backward, PipeSlice::Full);
  const unsigned slots = LinkPipeline{.slice = slice}.slot_count();
  for (const unsigned outstanding : {2U, 5U, 6U, 7U, 8U, 14U, 15U, 16U, 30U, 31U, 62U, 63U, 64U}) {
    CAPTURE(static_cast<int>(slice), outstanding);
    const auto profile =
        profile_of(definition(slice, outstanding, NarrowBursts::MergeModifiable, 64));
    CHECK(profile.unpooled_packets == slots);
    auto base = profile;
    base.unpooled_packets = 0;
    const auto width = [](unsigned packets) {
      return std::max(3U, static_cast<unsigned>(std::bit_width(packets)));
    };
    const unsigned contexts = std::min(outstanding, 4U);
    CHECK(state_bits(profile) - state_bits(base) ==
          contexts * (width(outstanding + slots) - width(outstanding)));
  }
}

TEST_CASE("Only split narrow bursts without a width clamp pass the pool's count",
          "[packets-pipe-count]") {
  CHECK(profile_of(definition(PipeSlice::Full, 7, NarrowBursts::Merge, 64)).unpooled_packets == 0);
  const auto clamped = definition(PipeSlice::Full, 7, NarrowBursts::MergeModifiable, 32);
  CHECK(profile_of(clamped).unpooled_packets == 0);
}

TEST_CASE("The packetizer refuses waiting packets that no pipe can hold", "[packets-pipe-count]") {
  auto profile = profile_of(definition(PipeSlice::Full, 7, NarrowBursts::MergeModifiable, 64));
  REQUIRE(detail::lower_axi4_packetizer(profile));
  profile.unpooled_packets = 3;
  CHECK_FALSE(detail::lower_axi4_packetizer(profile));
  profile.unpooled_packets = 2;
  profile.split_narrow = false;
  CHECK_FALSE(detail::lower_axi4_packetizer(profile));
}
