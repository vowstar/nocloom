#include "core/axi4_initiator.hpp"
#include "core/cone_walk.hpp"
#include "core/exchange_composition.hpp"
#include "core/network_plan.hpp"
#include "core/network_plan_profiles.hpp"
#include "core/tilelink_uh_outlet.hpp"
#include <algorithm>
#include <bit>
#include <catch2/catch_test_macros.hpp>
#include <nocloom/config.hpp>
#include <nocloom/generation.hpp>
#include <optional>

using namespace nocloom;
using namespace nocloom::detail;

namespace {
Definition tilelink_definition() {
  Definition d;
  d.name = "tilelink_ports";
  d.reset_ports = {{"reset_n"}};
  d.test_ports = {{"test"}};
  d.clock_domains = {{"main", "clk_main", "reset_n", "test"}};
  d.initiators = {{"s", "main"}};
  d.targets = {{"t", "main", {{0, 4096}}}};
  d.initiators[0].protocol = Protocol::TlUl;
  d.initiators[0].data_width = 32;
  d.initiators[0].max_outstanding = 4;
  d.targets[0].protocol = Protocol::TlUl;
  d.targets[0].data_width = 32;
  d.connectivity = Connectivity{.all = true};
  return d;
}
} // namespace

TEST_CASE("TileLink outputs have no combinational protocol input paths", "[tilelink]") {
  const auto plan = build_network_plan(tilelink_definition());
  REQUIRE(plan);
  const auto hardware = lower_axi4_exchange_composition(plan.value());
  REQUIRE(hardware);
  const auto &ir = hardware.value().ir;
  unsigned checked = 0;
  for (const auto &driver : ir.drivers) {
    const auto &port = ir.ports.at(driver.port.index);
    if (port.endpoint != "initiator:s" && port.endpoint != "target:t")
      continue;
    bool protocol_input = false;
    walk_cone(
        ir, driver.value, [](ValueId) {},
        [&](ValueId leaf) {
          const auto &input = ir.ports.at(ir.values.at(leaf.index).input_port.index);
          protocol_input |= input.endpoint == "initiator:s" || input.endpoint == "target:t";
        });
    INFO(port.name);
    CHECK_FALSE(protocol_input);
    ++checked;
  }
  CHECK(checked >= 16);
}

TEST_CASE("TileLink direct definitions reject unsupported target capacity", "[tilelink]") {
  auto d = tilelink_definition();
  d.targets[0].max_outstanding = 2;
  d.targets[0].source_width = 0;
  const auto result = generate(d);
  REQUIRE_FALSE(result);
  REQUIRE_FALSE(result.diagnostics().empty());
  CHECK(result.diagnostics().front().code == "NCL_TILELINK_PROFILE");
  CHECK(result.diagnostics().front().field == "targets[0].source_width");
}

TEST_CASE("TL-UL packet limits depend on target context count", "[tilelink]") {
  auto d = tilelink_definition();
  d.initiators[0].protocol = Protocol::Axi4;
  d.initiators[0].id_width = 4;
  d.initiators[0].len_width = 8;

  for (const auto capacity : {1U, 2U}) {
    CAPTURE(capacity);
    d.targets[0].max_outstanding = capacity;
    const auto plan = build_network_plan(d);
    REQUIRE(plan);
    const auto &p = plan.value();
    REQUIRE(p.pairs.size() == 1);
    const auto limits = pair_limits(p, p.pairs.front());
    CHECK(limits.bytes == 4);
    CHECK(limits.max_bytes == (capacity == 1 ? 64 : 4));
    CHECK(limits.boundary_bytes == (capacity == 1 ? 1024 : 4096));
  }
}

TEST_CASE("TileLink targets in their own clock domain own their outlet resources", "[tilelink]") {
  for (const auto &[protocol, contexts] :
       {std::pair{Protocol::TlUl, 1U}, std::pair{Protocol::TlUl, 2U}, std::pair{Protocol::TlUl, 4U},
        std::pair{Protocol::TlUh, 1U}, std::pair{Protocol::TlUh, 3U}}) {
    CAPTURE(protocol == Protocol::TlUh, contexts);
    auto d = tilelink_definition();
    d.clock_domains.push_back({"far", "clk_far", "reset_n", "test"});
    d.targets[0].clock_domain = "far";
    d.targets[0].protocol = protocol;
    d.targets[0].max_outstanding = contexts;
    ExchangeTopology topology;
    topology.request.nodes = {{"q", std::nullopt, "main"}};
    topology.request.entries = {{"s", "q"}};
    topology.request.exits = {{"t", "q"}};
    topology.response.nodes = {{"r", std::nullopt, "far"}};
    topology.response.entries = {{"t", "r"}};
    topology.response.exits = {{"s", "r"}};
    d.topology = topology;
    REQUIRE(validate(d));
    const auto plan = build_network_plan(d);
    REQUIRE(plan);
    const auto hardware = lower_axi4_exchange_composition(plan.value());
    REQUIRE(hardware);
    // A TileLink packet outlet has no shared bus; the single-context TL-UL engine has one.
    const auto &owned = hardware.value().plan.resource_domains;
    CHECK(owned.at("burst_service/t/tilelink") == "far");
    CHECK(owned.contains("burst_service/t/bus") == (protocol == Protocol::TlUl && contexts == 1));
    CHECK(generate(d));
  }
}

TEST_CASE("TileLink diagnostics identify each unsupported user field", "[tilelink]") {
  auto d = tilelink_definition();
  std::vector<std::string> fields;
  SECTION("initiator request user") {
    d.initiators[0].user_width = 1;
    fields = {"initiators[0].user_width"};
  }
  SECTION("initiator response user") {
    d.initiators[0].response_user_width = 1;
    fields = {"initiators[0].response_user_width"};
  }
  SECTION("both initiator user fields") {
    d.initiators[0].user_width = 1;
    d.initiators[0].response_user_width = 1;
    fields = {"initiators[0].user_width", "initiators[0].response_user_width"};
  }
  SECTION("target attributes") {
    d.targets[0].attributes = TargetAttributes::amba();
    fields = {"targets[0].attributes"};
  }
  SECTION("target user") {
    d.targets[0].user = {{"", true}};
    fields = {"targets[0].user"};
  }
  SECTION("both target user fields") {
    d.targets[0].attributes = TargetAttributes::amba();
    d.targets[0].user = {{"", true}};
    fields = {"targets[0].attributes", "targets[0].user"};
  }
  const auto result = generate(d);
  REQUIRE_FALSE(result);
  REQUIRE(result.diagnostics().size() == fields.size());
  for (unsigned k = 0; k < fields.size(); ++k) {
    CHECK(result.diagnostics()[k].code == "NCL_TILELINK_PROFILE");
    CHECK(result.diagnostics()[k].field == fields[k]);
    if (fields[k] == "initiators[0].user_width")
      CHECK(result.diagnostics()[k].message == "TL-UL has no user ports");
    if (fields[k] == "initiators[0].response_user_width")
      CHECK(result.diagnostics()[k].message == "TL-UL has no response user ports");
  }
}

TEST_CASE("TileLink UH validates message size and target packet capacity", "[tilelink]") {
  auto d = tilelink_definition();
  d.initiators[0].protocol = Protocol::TlUh;
  SECTION("default profile") {
    const auto p = build_network_plan(d);
    REQUIRE(p);
    CHECK(p.value().sources[0].tl_size_bits == 3);
    CHECK(p.value().sources[0].tl_max_transfer_bytes == 64);
  }
  SECTION("explicit size encoding") {
    d.initiators[0].max_transfer_bytes = 1024;
    d.initiators[0].size_width = 3;
    const auto r = generate(d);
    REQUIRE_FALSE(r);
    CHECK(r.diagnostics().front().code == "NCL_TILELINK_PROFILE");
    CHECK(r.diagnostics().front().field == "initiators[0].size_width");
  }
  SECTION("target protocol") {
    d.targets[0].protocol = Protocol::TlUh;
    const auto r = generate(d);
    REQUIRE(r);
  }
  SECTION("target capacity limit") {
    d.targets[0].protocol = Protocol::TlUh;
    d.targets[0].max_outstanding = 17;
    const auto r = generate(d);
    REQUIRE_FALSE(r);
    CHECK(r.diagnostics().front().code == "NCL_TILELINK_PROFILE");
    CHECK(r.diagnostics().front().field == "targets[0].max_outstanding");
  }
}

TEST_CASE("TL-UH invalid maxima do not suggest a larger size port", "[tilelink]") {
  auto d = tilelink_definition();
  d.initiators[0].protocol = Protocol::TlUh;
  d.initiators[0].max_transfer_bytes = 65536;
  d.initiators[0].size_width = 4;
  const auto result = generate(d);
  REQUIRE_FALSE(result);
  REQUIRE(result.diagnostics().size() == 1);
  CHECK(result.diagnostics()[0].code == "NCL_TILELINK_PROFILE");
  CHECK(result.diagnostics()[0].field == "initiators[0].max_transfer_bytes");
}

TEST_CASE("TL-UH initiator addresses can span the maximum message", "[tilelink]") {
  for (unsigned bits = 2; bits <= 12; ++bits) {
    auto d = tilelink_definition();
    auto &source = d.initiators[0];
    source.protocol = Protocol::TlUh;
    source.max_transfer_bytes = 1U << bits;
    source.size_width = 4;
    source.address_width = bits;
    d.targets[0].mappings[0].size = 4;
    REQUIRE(build_network_plan(d));
    if (bits > 2) {
      source.address_width = bits - 1;
      const auto invalid = generate(d);
      REQUIRE_FALSE(invalid);
      REQUIRE(invalid.diagnostics().size() == 1);
      CHECK(invalid.diagnostics()[0].code == "NCL_TILELINK_PROFILE");
      CHECK(invalid.diagnostics()[0].field == "initiators[0].address_width");
    }
  }
  auto d = tilelink_definition();
  d.address_width = 4;
  d.targets[0].mappings[0].size = 4;
  d.initiators[0].protocol = Protocol::TlUh;
  const auto invalid = generate(d);
  REQUIRE_FALSE(invalid);
  REQUIRE(invalid.diagnostics().size() == 1);
  CHECK(invalid.diagnostics()[0].field == "initiators[0].address_width");
}

TEST_CASE("TL-UH target sources encode the shared packet capacity", "[tilelink]") {
  for (unsigned capacity = 1; capacity <= 16; ++capacity) {
    auto d = tilelink_definition();
    d.targets[0].protocol = Protocol::TlUh;
    d.targets[0].max_outstanding = capacity;
    const auto bits = static_cast<unsigned>(std::bit_width(capacity - 1));
    const auto plan = build_network_plan(d);
    REQUIRE(plan);
    CHECK(plan.value().targets[0].tl_source_bits == bits);
    CHECK(plan.value().targets[0].outstanding == capacity);
    if (bits) {
      d.targets[0].source_width = bits - 1;
      const auto invalid = generate(d);
      REQUIRE_FALSE(invalid);
      CHECK(invalid.diagnostics().front().code == "NCL_TILELINK_PROFILE");
      CHECK(invalid.diagnostics().front().field == "targets[0].source_width");
    }
  }
}

TEST_CASE("TL-UH large targets keep AXI and packet lengths separate", "[tilelink]") {
  auto d = tilelink_definition();
  auto &source = d.initiators[0];
  source.protocol = Protocol::Axi4;
  source.data_width = 128;
  source.id_width = 4;
  source.len_width = 8;
  auto &target = d.targets[0];
  target.protocol = Protocol::TlUh;
  target.max_transfer_bytes = 4096;
  target.max_outstanding = 3;
  target.size_width = 4;
  REQUIRE(generate(d));
  const auto plan = build_network_plan(d);
  REQUIRE(plan);
  CHECK(plan.value().sources[0].axi_len_bits == 8);
  CHECK(plan.value().packet_len_bits == 10);

  TileLinkUhOutletProfile profile;
  profile.max_transfer_bytes = 4096;
  profile.size_bits = 3;
  const auto invalid = lower_tilelink_uh_outlet(profile);
  REQUIRE_FALSE(invalid);
  CHECK(invalid.diagnostics().front().code == "NCL_TILELINK_PROFILE");
}

TEST_CASE("TL-UH outlet watchdog rejects an out-of-range count", "[tilelink]") {
  TileLinkUhOutletProfile profile;
  for (unsigned cycles : {15U, 1048577U}) {
    profile.packet.timeout_cycles = cycles;
    const auto rejected = lower_tilelink_uh_outlet(profile);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.diagnostics().front().code == "NCL_TILELINK_PROFILE");
    CHECK(rejected.diagnostics().front().field == "timeout_cycles");
  }
}

namespace {
bool refused_at(const Definition &d, const std::string &code, const std::string &field) {
  const auto result = generate(d);
  if (result)
    return false;
  return std::ranges::any_of(result.diagnostics(), [&](const Diagnostic &x) {
    return x.code == code && x.field == field;
  });
}
// A TL-UH initiator and one target of the given protocol with atomic support.
Definition atomic_definition(Protocol target, AtomicAccess mode) {
  auto d = tilelink_definition();
  d.initiators[0].protocol = Protocol::TlUh;
  d.initiators[0].atomic = true;
  d.targets[0].protocol = target;
  d.targets[0].atomic = mode;
  if (target == Protocol::Axi5) {
    d.targets[0].attributes = TargetAttributes::amba();
    d.targets[0].max_outstanding = 4;
  }
  return d;
}
} // namespace

TEST_CASE("TL-UH initiators admit atomic messages only on request", "[tilelink]") {
  // The field belongs to TL-UH: TL-UL has no atomic messages, and an AXI5 initiator declares
  // its own property.
  auto d = tilelink_definition();
  d.initiators[0].atomic = false;
  CHECK(refused_at(d, "NCL_TILELINK_PROFILE", "initiators[0].atomic"));
  d.initiators[0].protocol = Protocol::Axi4;
  d.initiators[0].max_outstanding.reset();
  d.initiators[0].atomic = true;
  CHECK(refused_at(d, "NCL_TILELINK_PROFILE", "initiators[0].atomic"));

  // Absent and false keep the face without atomic state. True adds the AWATOP input of the
  // engine and the storage of the returned beats.
  for (const auto setting : {std::optional<bool>{}, std::optional{false}, std::optional{true}}) {
    CAPTURE(setting.value_or(false));
    d = tilelink_definition();
    d.initiators[0].protocol = Protocol::TlUh;
    d.initiators[0].atomic = setting;
    const auto plan = build_network_plan(d);
    REQUIRE(plan);
    const bool atomic = setting.value_or(false);
    CHECK(plan.value().sources[0].tl_atomic == atomic);
    CHECK(plan.value().sources[0].atomics() == atomic);
    // A TL-UL target takes no atomic transaction, so the transport has no atomic field.
    CHECK_FALSE(plan.value().atomic);
    const auto profile = initiator_profile(plan.value(), 0);
    CHECK(profile.axi5_ports.atomic == atomic);
    CHECK_FALSE(profile.atomic);
    const auto node = lower_axi4_initiator(profile);
    REQUIRE(node);
    CHECK(node.value().bindings.contains("tl.atomic.data") == atomic);
    CHECK(node.value().bindings.contains("tl.slot0.atomic") == atomic);
  }

  // The transport carries the atomic fields when the initiator reaches an atomic target.
  d = atomic_definition(Protocol::Axi5, AtomicAccess::Target);
  const auto plan = build_network_plan(d);
  REQUIRE(plan);
  CHECK(plan.value().atomic);
  const auto profile = initiator_profile(plan.value(), 0);
  CHECK(profile.atomic);
  REQUIRE(profile.atomic_windows.size() == 1);
  CHECK(generate(d));
}

TEST_CASE("TL-UH atomic initiators are not combined with tags or untranslated v2", "[tilelink]") {
  auto d = atomic_definition(Protocol::Axi5, AtomicAccess::Target);
  d.targets[0].axi5.emplace().mte = Axi5Tagging::Standard;
  CHECK(refused_at(d, "NCL_AXI5_ATOMIC_TAGS", "initiators[0].atomic"));
  d = atomic_definition(Protocol::Axi5, AtomicAccess::Target);
  d.targets[0].axi5.emplace().untranslated = Axi5Untranslated::V2;
  CHECK(refused_at(d, "NCL_AXI5_ATOMIC_UNTRANSLATED", "initiators[0].atomic"));
}

TEST_CASE("TL-UH initiator atomic is a YAML boolean", "[tilelink]") {
  const std::string text = R"(schema_version: 10
name: uh_atomic
address_width: 32
clock_gating: false
reset_ports: [{name: reset_n}]
clock_domains: [{name: main, clock_port: clk, reset_port: reset_n}]
initiators:
  - {name: s, clock_domain: main, protocol: tl_uh, data_width: 32, atomic: true}
targets:
  - {name: t, clock_domain: main, protocol: tl_ul, data_width: 32,
     mappings: [{base: '0x0', size: '0x1000'}]}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";
  const auto parsed = config::parse(text, "uh_atomic.yaml");
  REQUIRE(parsed);
  CHECK(parsed.value().definition.initiators[0].atomic == std::optional{true});
  auto bad = text;
  bad.replace(bad.find("atomic: true"), 12, "atomic: target");
  CHECK_FALSE(config::parse(bad, "uh_atomic.yaml"));
}

TEST_CASE("TL-UH targets take atomic messages with atomic: target", "[tilelink]") {
  // TL-UL has no atomic messages.
  auto d = atomic_definition(Protocol::TlUl, AtomicAccess::Target);
  CHECK(refused_at(d, "NCL_TILELINK_PROFILE", "targets[0].atomic"));
  // The adapter of a TileLink target executes no atomic transaction.
  d = atomic_definition(Protocol::TlUh, AtomicAccess::Network);
  CHECK(refused_at(d, "NCL_TARGET_ATOMIC", "targets[0].atomic"));
  // An 8-byte operation must fit one message.
  d = atomic_definition(Protocol::TlUh, AtomicAccess::Target);
  d.targets[0].max_transfer_bytes = 4;
  CHECK(refused_at(d, "NCL_TILELINK_PROFILE", "targets[0].max_transfer_bytes"));
  TileLinkUhOutletProfile small;
  small.max_transfer_bytes = 4;
  small.atomic_messages = true;
  CHECK_FALSE(lower_tilelink_uh_outlet(small));

  for (const auto contexts : {1U, 4U}) {
    CAPTURE(contexts);
    d = atomic_definition(Protocol::TlUh, AtomicAccess::Target);
    d.targets[0].max_outstanding = contexts;
    const auto plan = build_network_plan(d);
    REQUIRE(plan);
    CHECK(plan.value().atomic);
    // The initiator keeps the operations that TileLink lacks away from this target, and no
    // operand is longer than 8 bytes.
    const auto windows = initiator_profile(plan.value(), 0).atomic_windows;
    REQUIRE(windows.size() == 1);
    CHECK(windows[0].tilelink_operations);
    CHECK(windows[0].max_bytes == 8);
    CHECK(generate(d));
  }
  // An AXI5 target takes every AXI5 operation.
  d = atomic_definition(Protocol::Axi5, AtomicAccess::Target);
  const auto plan = build_network_plan(d);
  REQUIRE(plan);
  CHECK_FALSE(initiator_profile(plan.value(), 0).atomic_windows.at(0).tilelink_operations);

  // Without atomic: target the outlet has no atomic state.
  d = atomic_definition(Protocol::TlUh, AtomicAccess::None);
  d.targets[0].atomic.reset();
  for (const bool atomic : {false, true}) {
    CAPTURE(atomic);
    if (atomic)
      d.targets[0].atomic = AtomicAccess::Target;
    const auto built = build_network_plan(d);
    REQUIRE(built);
    TileLinkUhOutletProfile profile{outlet_profile(built.value(), 0), 0, 3, 0, 64};
    profile.atomic_messages = atomic;
    const auto node = lower_tilelink_uh_outlet(profile);
    REQUIRE(node);
    CHECK(node.value().bindings.contains("tl.packet.atomic") == atomic);
    CHECK(node.value().bindings.contains("tl.release_write") == atomic);
  }
}
