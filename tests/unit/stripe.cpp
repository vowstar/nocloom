#include "core/axi4_initiator.hpp"
#include "core/exchange_composition.hpp"
#include "core/ir_cone.hpp"
#include "core/network_plan_profiles.hpp"
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <nocloom/config.hpp>
#include <nocloom/generation.hpp>
#include <nocloom/ipxact.hpp>
#include <numeric>
#include <string>
#include <vector>

using namespace nocloom;

namespace {
Target make_target(std::string name, std::uint64_t map_base, Protocol protocol = Protocol::Axi4,
                   unsigned data_width = 64) {
  Target t;
  t.name = std::move(name);
  t.clock_domain = "main";
  t.protocol = protocol;
  t.data_width = data_width;
  t.attributes = TargetAttributes::amba();
  if (protocol == Protocol::Axi4 || protocol == Protocol::Axi3) {
    t.id_width = 4;
    t.len_width = protocol == Protocol::Axi3 ? 4 : 8;
  }
  t.mappings = {{map_base, 0x1000, 0x20000000}};
  return t;
}

Initiator make_initiator(std::string name, Protocol protocol = Protocol::Axi4,
                         unsigned data_width = 64) {
  Initiator s;
  s.name = std::move(name);
  s.clock_domain = "main";
  s.protocol = protocol;
  s.data_width = data_width;
  if (protocol == Protocol::Axi4 || protocol == Protocol::Axi3) {
    s.id_width = 4;
    s.len_width = protocol == Protocol::Axi3 ? 4 : 8;
  }
  return s;
}

Definition base_striped() {
  Definition d;
  d.schema_version = 10;
  d.name = "striped";
  d.address_width = 32;
  d.reset_ports = {{"reset_n"}};
  d.test_ports = {{"test"}};
  d.clock_domains = {{"main", "clk_main", "reset_n", "test"}};
  d.initiators = {make_initiator("cpu")};
  d.targets = {make_target("ddr0", 0x00000000), make_target("ddr1", 0x00001000),
               make_target("ddr2", 0x00002000), make_target("ddr3", 0x00003000)};
  d.connectivity = Connectivity{.all = true};
  d.address_stripes = {AddressStripe{
      .name = "dram",
      .base = 0x80000000ULL,
      .size = 0x40000000ULL,
      .stripe_bytes = 256,
      .members = {{"ddr0", 0, 0}, {"ddr1", 0, 0}, {"ddr2", 0, 0}, {"ddr3", 0, 0}},
  }};
  return d;
}

std::string format_diags(const std::vector<Diagnostic> &diags) {
  std::string out;
  for (const auto &d : diags)
    out += d.code + " [" + d.field + "]: " + d.message + "\n";
  return out;
}

void expect_rejected(const Definition &d, const std::string &code, const std::string &field = "") {
  const auto plan = make_plan(d);
  INFO(format_diags(plan.diagnostics()));
  REQUIRE_FALSE(plan);
  bool matched = false;
  for (const auto &diag : plan.diagnostics()) {
    if (diag.code == code && (field.empty() || diag.field == field))
      matched = true;
  }
  CHECK(matched);
}
} // namespace

TEST_CASE("YAML and C++ construct equal striped definitions", "[stripe]") {
  const char *yaml = R"(schema_version: 10
name: striped
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains:
  - {name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}
initiators:
  - {name: cpu, clock_domain: main, protocol: axi4, data_width: 64, id_width: 4, len_width: 8}
targets:
  - {name: ddr0, clock_domain: main, protocol: axi4, data_width: 64, id_width: 4, len_width: 8,
     attributes: amba, mappings: [{base: '0x0', size: '0x1000', local_address: '0x20000000'}]}
  - {name: ddr1, clock_domain: main, protocol: axi4, data_width: 64, id_width: 4, len_width: 8,
     attributes: amba, mappings: [{base: '0x1000', size: '0x1000', local_address: '0x20000000'}]}
  - {name: ddr2, clock_domain: main, protocol: axi4, data_width: 64, id_width: 4, len_width: 8,
     attributes: amba, mappings: [{base: '0x2000', size: '0x1000', local_address: '0x20000000'}]}
  - {name: ddr3, clock_domain: main, protocol: axi4, data_width: 64, id_width: 4, len_width: 8,
     attributes: amba, mappings: [{base: '0x3000', size: '0x1000', local_address: '0x20000000'}]}
address_stripes:
  - name: dram
    base: '0x80000000'
    size: '0x40000000'
    stripe_bytes: 256
    line_bytes: 64
    members:
      - {target: ddr0, local_address: '0x0'}
      - {target: ddr1, local_address: '0x0'}
      - {target: ddr2, local_address: '0x0'}
      - {target: ddr3, flow: 0, local_address: '0x0'}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";
  const auto parsed = config::parse(yaml, "striped.yaml");
  INFO(format_diags(parsed.diagnostics()));
  REQUIRE(parsed);
  auto expected = base_striped();
  expected.address_stripes[0].line_bytes = 64;
  CHECK(parsed.value().definition == expected);
  const auto status = validate(parsed.value().definition);
  INFO(format_diags(status.diagnostics()));
  CHECK(status);

  // Stripe-only targets can omit mappings in YAML when address_stripes is present.
  const char *stripe_only_yaml = R"(schema_version: 10
name: striped_only
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains:
  - {name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}
initiators:
  - {name: cpu, clock_domain: main, protocol: axi4, data_width: 64, id_width: 4, len_width: 8}
targets:
  - {name: ddr0, clock_domain: main, protocol: axi4, data_width: 64, id_width: 4, len_width: 8, attributes: amba}
  - {name: ddr1, clock_domain: main, protocol: axi4, data_width: 64, id_width: 4, len_width: 8, attributes: amba}
address_stripes:
  - name: dram
    base: '0x10000'
    size: '0x10000'
    stripe_bytes: 64
    members:
      - {target: ddr0}
      - {target: ddr1}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";
  const auto parsed_only = config::parse(stripe_only_yaml, "striped_only.yaml");
  INFO(format_diags(parsed_only.diagnostics()));
  REQUIRE(parsed_only);
  CHECK(parsed_only.value().definition.targets[0].mappings.empty());
  CHECK(parsed_only.value().definition.address_stripes.size() == 1);
  CHECK(parsed_only.value().definition.address_stripes[0].members[0].local_address == 0);
}

TEST_CASE("YAML parser rejects malformed striped regions and when conditions", "[stripe]") {
  const std::string header = R"(schema_version: 10
name: bad
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators: [{name: cpu, clock_domain: main, protocol: axi4, data_width: 32}]
targets:
  - {name: ddr0, clock_domain: main, protocol: axi4, data_width: 32, attributes: amba, mappings: [{base: '0x0', size: '0x1000'}]}
  - {name: ddr1, clock_domain: main, protocol: axi4, data_width: 32, attributes: amba, mappings: [{base: '0x1000', size: '0x1000'}]}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";

  // Mode condition when on a stripe region is rejected with NCL_STRIPE_SHAPE.
  const auto with_when = config::parse(header + R"(address_stripes:
  - name: dram
    base: '0x10000'
    size: '0x10000'
    stripe_bytes: 64
    when: {boot: true}
    members: [{target: ddr0}, {target: ddr1}]
)",
                                       "when.yaml");
  REQUIRE_FALSE(with_when);
  CHECK(with_when.diagnostics()[0].code == "NCL_STRIPE_SHAPE");
  CHECK(with_when.diagnostics()[0].field == "address_stripes[0].when");

  // Unquoted hex base fails strict address parsing.
  const auto unquoted = config::parse(header + R"(address_stripes:
  - name: dram
    base: 0x10000
    size: '0x10000'
    stripe_bytes: 64
    members: [{target: ddr0}, {target: ddr1}]
)",
                                      "unquoted.yaml");
  REQUIRE_FALSE(unquoted);
  CHECK(unquoted.diagnostics()[0].code == "NCL_SCHEMA_TYPE");

  // Unknown key on stripe region fails strict object check.
  const auto extra = config::parse(header + R"(address_stripes:
  - name: dram
    base: '0x10000'
    size: '0x10000'
    stripe_bytes: 64
    unknown_key: 1
    members: [{target: ddr0}, {target: ddr1}]
)",
                                   "extra.yaml");
  REQUIRE_FALSE(extra);
  CHECK(extra.diagnostics()[0].code == "NCL_SCHEMA_UNKNOWN_FIELD");
}

TEST_CASE("Striped region shape rules are enforced", "[stripe]") {
  SECTION("Member count must be a power of two from 2 to 256") {
    auto d = base_striped();
    d.address_stripes[0].members.resize(1);
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].members");

    d = base_striped();
    d.address_stripes[0].members.resize(3);
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].members");

    d = base_striped();
    d.address_stripes[0].members.clear();
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].members");
  }

  SECTION("stripe_bytes must be a power of two within [alignment word, 2^30]") {
    auto d = base_striped();
    d.address_stripes[0].stripe_bytes = 0;
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].stripe_bytes");

    d = base_striped();
    d.address_stripes[0].stripe_bytes = 48;
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].stripe_bytes");

    d = base_striped();
    d.address_stripes[0].stripe_bytes = std::uint64_t{1} << 31;
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].stripe_bytes");

    // Below target word (64-bit = 8 bytes).
    d = base_striped();
    d.address_stripes[0].stripe_bytes = 4;
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].stripe_bytes");

    // Below wide reaching initiator word (128-bit = 16 bytes).
    d = base_striped();
    d.initiators[0].data_width = 128;
    d.address_stripes[0].stripe_bytes = 8;
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].stripe_bytes");
  }

  SECTION("Base and size alignment and range checks") {
    auto d = base_striped();
    d.address_stripes[0].base = 0x80000100ULL; // Not aligned to G*N = 1024
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].base");

    d = base_striped();
    d.address_stripes[0].size = 0x10000200ULL; // Not a multiple of G*N = 1024
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].size");

    d = base_striped();
    d.address_stripes[0].size = 0;
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].size");

    d = base_striped();
    d.address_stripes[0].size = 0x90000000ULL; // Exceeds 32-bit address_width
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].size");

    // Exceeds reaching initiator address_width.
    d = base_striped();
    d.address_width = 40;
    d.initiators[0].address_width = 32;
    d.address_stripes[0].base = 0x100000000ULL;
    d.address_stripes[0].size = 0x1000000ULL;
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].base");
  }

  SECTION("Member identity, protocol, width and local interval checks") {
    // Unknown target
    auto d = base_striped();
    d.address_stripes[0].members[1].target = "missing";
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].members[1].target");

    // Duplicate (target, flow)
    d = base_striped();
    d.address_stripes[0].members[1].target = "ddr0";
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].members[1]");

    // Out-of-range flow
    d = base_striped();
    d.address_stripes[0].members[0].flow = 1;
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].members[0].flow");

    // Local address misaligned to G
    d = base_striped();
    d.address_stripes[0].members[2].local_address = 128;
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].members[2].local_address");

    // Member local interval overflows target address_width
    d = base_striped();
    d.targets[0].address_width = 24;
    d.targets[0].mappings = {{0x0, 0x1000, 0x0}};
    d.address_stripes[0].size = 0x10000000ULL; // 64 MiB per member > 16 MiB
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].members[0].local_address");

    // Mismatched member data width
    d = base_striped();
    d.targets[1].data_width = 32;
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].members[1].target");

    // Mismatched member protocol
    d = base_striped();
    d.targets[1].protocol = Protocol::Axi3;
    d.targets[1].len_width = 4;
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].members[1].target");

    // Mismatched member access direction
    d = base_striped();
    d.targets[1].access = Access::ReadOnly;
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].members[1].target");

    // Mismatched member exclusive mode (none vs network, network vs target)
    d = base_striped();
    d.targets[0].exclusive = ExclusiveAccess::Network;
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].members[1].target");

    d = base_striped();
    for (auto &t : d.targets)
      t.exclusive = ExclusiveAccess::Network;
    d.targets[1].exclusive = ExclusiveAccess::Target;
    expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].members[1].target");

    // Uniform exclusive mode (target or network across all members) is accepted.
    for (const auto mode : {ExclusiveAccess::Network, ExclusiveAccess::Target}) {
      d = base_striped();
      if (mode == ExclusiveAccess::Target) {
        d.transport.emplace();
        d.transport->user_flags = {"owner"};
        d.initiators[0].user_flags["owner"] = {AttributeSource::Zero};
      }
      for (auto &t : d.targets) {
        t.exclusive = mode;
        t.id_width = 8;
        if (mode == ExclusiveAccess::Target)
          t.exclusive_owner_flags = {"owner"};
      }
      const auto ok = validate(d);
      INFO(format_diags(ok.diagnostics()));
      CHECK(ok);
    }

    // Unsupported member protocols (APB, AHB, Wishbone, TileLink, AXI5, ACE5-Lite)
    for (const auto proto : {Protocol::Apb4, Protocol::AhbLite, Protocol::Wishbone, Protocol::TlUl,
                             Protocol::TlUh, Protocol::Axi5, Protocol::Ace5Lite}) {
      d = base_striped();
      for (auto &t : d.targets) {
        t.protocol = proto;
        t.data_width = 32;
        if (proto == Protocol::Wishbone) {
          t.address_unit = AddressUnit::Byte;
          t.attributes.reset();
        }
        if (proto == Protocol::TlUl || proto == Protocol::TlUh)
          t.attributes.reset();
        if (proto != Protocol::Axi5 && proto != Protocol::Ace5Lite) {
          t.id_width.reset();
          t.len_width.reset();
        }
      }
      expect_rejected(d, "NCL_STRIPE_SHAPE", "address_stripes[0].members[0].target");
    }

    // Only AXI4, AXI3 and AXI4-Lite initiators can reach striped regions.
    for (const auto proto : {Protocol::Apb4, Protocol::AhbLite, Protocol::Wishbone, Protocol::TlUl,
                             Protocol::TlUh, Protocol::Axi5, Protocol::Ace5Lite}) {
      d = base_striped();
      d.initiators[0].protocol = proto;
      if (proto != Protocol::Axi5 && proto != Protocol::Ace5Lite) {
        d.initiators[0].data_width = 32;
        d.initiators[0].id_width.reset();
        d.initiators[0].len_width.reset();
        if (proto == Protocol::Wishbone)
          d.initiators[0].address_unit = AddressUnit::Byte;
      }
      expect_rejected(d, "NCL_STRIPE_SHAPE", "initiators[0].protocol");
    }

    // A non-reaching APB initiator coexists with a striped region reached by AXI4.
    d = base_striped();
    d.targets.push_back(make_target("uart", 0x00010000, Protocol::Apb4, 32));
    d.initiators.push_back(make_initiator("apb_ctl", Protocol::Apb4, 32));
    d.connectivity = Connectivity{
        .all = false,
        .pairs = {{"cpu", "ddr0"},
                  {"cpu", "ddr1"},
                  {"cpu", "ddr2"},
                  {"cpu", "ddr3"},
                  {"apb_ctl", "uart"}},
    };
    const auto mixed_ok = validate(d);
    INFO(format_diags(mixed_ok.diagnostics()));
    CHECK(mixed_ok);
  }

  SECTION("Names must be valid and unique") {
    auto d = base_striped();
    d.address_stripes[0].name = "nl_bad";
    expect_rejected(d, "NCL_NAME_INVALID", "address_stripes[0].name");

    d = base_striped();
    auto second = d.address_stripes[0];
    second.base = 0xc0000000ULL;
    d.address_stripes.push_back(second);
    expect_rejected(d, "NCL_NAME_COLLISION", "address_stripes[1].name");
  }
}

TEST_CASE("Striped regions enforce connectivity, overlap, line_bytes and window limits",
          "[stripe]") {
  SECTION("Partial connectivity of a route class is rejected") {
    auto d = base_striped();
    d.initiators.push_back(make_initiator("dma"));
    d.connectivity = Connectivity{
        .all = false,
        .pairs = {{"cpu", "ddr0"},
                  {"cpu", "ddr1"},
                  {"cpu", "ddr2"},
                  {"cpu", "ddr3"},
                  {"dma", "ddr0"},
                  {"dma", "ddr1"}},
    };
    expect_rejected(d, "NCL_STRIPE_CONNECTIVITY", "connectivity.dma[0]");
  }

  SECTION("Networks with striped regions reject target read interleaving options") {
    auto d = base_striped();
    d.targets.push_back(make_target("rom", 0x00010000));
    d.targets.back().read_interleaving_disabled = true;
    expect_rejected(d, "NCL_TARGET_READ_INTERLEAVE", "targets[4].read_interleaving_disabled");
    d.targets.back().read_interleaving_disabled = std::nullopt;
    d.targets.back().read_block_words = 2;
    expect_rejected(d, "NCL_TARGET_READ_INTERLEAVE", "targets[4].read_block_words");
  }

  SECTION("Initiator reaching no member is allowed when another reaches all") {
    auto d = base_striped();
    d.targets.push_back(make_target("uart", 0x00010000));
    d.initiators.push_back(make_initiator("dbg"));
    d.initiators[1].address_width = 20; // Region is above 1 MiB, but dbg does not reach it
    d.connectivity = Connectivity{
        .all = false,
        .pairs =
            {{"cpu", "ddr0"}, {"cpu", "ddr1"}, {"cpu", "ddr2"}, {"cpu", "ddr3"}, {"dbg", "uart"}},
    };
    const auto status = validate(d);
    INFO(format_diags(status.diagnostics()));
    CHECK(status);
  }

  SECTION("An initiator that reaches no member does not admit the region") {
    auto d = base_striped();
    d.targets.push_back(make_target("uart", 0x00010000));
    d.initiators.push_back(make_initiator("dbg"));
    d.initiators[1].max_outstanding = 4;
    d.connectivity = Connectivity{
        .all = false,
        .pairs =
            {{"cpu", "ddr0"}, {"cpu", "ddr1"}, {"cpu", "ddr2"}, {"cpu", "ddr3"}, {"dbg", "uart"}},
    };
    const auto built = detail::build_network_plan(d);
    INFO(format_diags(built.diagnostics()));
    REQUIRE(built);
    const auto &plan = built.value();
    const auto dbg = static_cast<unsigned>(
        std::ranges::find(plan.sources, "dbg", &detail::SourcePlan::name) - plan.sources.begin());
    const auto profile = detail::initiator_profile(plan, dbg);
    REQUIRE(profile.admitted_windows);
    for (const auto &w : *profile.admitted_windows)
      CHECK((w.base + w.size <= 0x80000000ULL || w.base >= 0xc0000000ULL));
    REQUIRE(profile.stripe_destinations.size() == 1);
    CHECK(profile.stripe_destinations.front().hidden);
    const auto miss = detail::miss_route(plan, "dbg");
    REQUIRE(miss);
    CHECK(plan.targets[miss->target].name == "uart");
    const auto gen = generate(d);
    INFO(format_diags(gen.diagnostics()));
    REQUIRE(gen);
  }

  SECTION("Overlap with ordinary mapping or another stripe region is rejected") {
    auto d = base_striped();
    d.targets[0].mappings.push_back({0x80000000ULL, 0x1000, 0x200000});
    expect_rejected(d, "NCL_ADDRESS_OVERLAP", "address_stripes[0]");

    d = base_striped();
    auto second = d.address_stripes[0];
    second.name = "dram_overlap";
    second.base = 0x90000000ULL;
    second.size = 0x10000000ULL;
    d.address_stripes.push_back(second);
    expect_rejected(d, "NCL_ADDRESS_OVERLAP", "address_stripes[1]");
  }

  SECTION("line_bytes checks power of two, divisibility and member aliases") {
    // Counterexample: N = 2, G = 32, L = 64 splits cache lines.
    auto d = base_striped();
    d.initiators[0].data_width = 32;
    for (auto &t : d.targets)
      t.data_width = 32;
    d.targets.resize(2);
    d.address_stripes[0].members.resize(2);
    d.address_stripes[0].stripe_bytes = 32;
    d.address_stripes[0].size = 0x10000;
    d.address_stripes[0].line_bytes = 64;
    expect_rejected(d, "NCL_STRIPE_LINE", "address_stripes[0].line_bytes");

    // Non-power-of-two line_bytes.
    d = base_striped();
    d.address_stripes[0].line_bytes = 48;
    expect_rejected(d, "NCL_STRIPE_LINE", "address_stripes[0].line_bytes");

    // Member local interval aliases an ordinary mapping of the same target flow.
    d = base_striped();
    d.targets[0].mappings = {
        {0x0, 0x1000, 0x0}}; // local [0, 0x1000) aliases member 0 [0, 0x10000000)
    d.address_stripes[0].line_bytes = 64;
    expect_rejected(d, "NCL_STRIPE_LINE", "address_stripes[0].line_bytes");

    // Without line_bytes, the same local alias is allowed.
    d.address_stripes[0].line_bytes.reset();
    const auto status = validate(d);
    INFO(format_diags(status.diagnostics()));
    CHECK(status);

    // Alias between two stripe regions on the same member flow rejected by line_bytes.
    d = base_striped();
    d.address_stripes[0].size = 0x100000; // member local [0, 0x40000)
    d.address_stripes[0].line_bytes = 64;
    auto second = d.address_stripes[0];
    second.name = "dram2";
    second.base = 0x90000000ULL;
    d.address_stripes.push_back(second); // same local [0, 0x40000)
    expect_rejected(d, "NCL_STRIPE_LINE", "address_stripes[0].line_bytes");
  }

  SECTION("Routing windows count N per striped region toward 256 limit") {
    auto d = base_striped();
    d.initiators[0].max_outstanding = 2;
    d.targets.clear();
    d.address_stripes[0].members.clear();
    for (unsigned i = 0; i < 128; ++i) {
      d.targets.push_back(make_target("m" + std::to_string(i), std::uint64_t{i} * 0x1000));
      d.targets.back().mappings[0].local_address = 0x1000000;
      d.address_stripes[0].members.push_back({"m" + std::to_string(i), 0, 0});
    }
    // 128 ordinary windows + 128 stripe members = 256 -> accepted.
    d.address_stripes[0].size = 128ULL * 256ULL * 4ULL;
    REQUIRE(make_plan(d));
    // Add one extra ordinary mapping -> 257 > 256 -> rejected.
    d.targets[0].mappings.push_back({0x1000000ULL, 0x1000, 0x2000000});
    expect_rejected(d, "NCL_AXI4_CAPACITY_COMBINATION", "initiators[0].max_outstanding");
  }

  SECTION("Overlap with conditional mapping is rejected regardless of mode condition") {
    auto d = base_striped();
    d.address_inputs = {{"boot", 1, "main"}};
    d.address_selectors = {{"alt", {{"boot", 1}}}};
    d.targets[0].mappings.push_back({0x80000000ULL, 0x1000, 0x30000000, {{"alt", true}}});
    expect_rejected(d, "NCL_ADDRESS_OVERLAP", "address_stripes[0]");
  }

  SECTION("Multi-route-class initiator partial connectivity is rejected") {
    auto d = base_striped();
    d.initiators[0].route_classes = {"c0", "c1"};
    d.initiators[0].default_class = "c0";
    d.initiators[0].id_ranges = {{0, 7, "c0"}, {8, 15, "c1"}};
    d.connectivity = Connectivity{
        .all = false,
        .pairs = {{"cpu", "ddr0", 0, std::nullopt},
                  {"cpu", "ddr1", 0, std::nullopt},
                  {"cpu", "ddr2", 0, std::nullopt},
                  {"cpu", "ddr3", 0, std::nullopt},
                  {"cpu", "ddr0", 1, std::nullopt}},
    };
    expect_rejected(d, "NCL_STRIPE_CONNECTIVITY", "connectivity.cpu[4]");
  }
}

TEST_CASE("Striped region lowering, decode and local translation", "[stripe]") {
  SECTION("Stripe-only AXI4 network generates cleanly and decodes every member") {
    auto d = base_striped();
    d.initiators[0].max_outstanding = 4;
    for (auto &t : d.targets)
      t.mappings.clear();
    d.address_stripes[0].stripe_bytes = 64;
    d.address_stripes[0].size = 0x100000;
    d.address_stripes[0].members[1].local_address = 0x4000;
    d.address_stripes[0].members[2].local_address = 0x8000;
    d.address_stripes[0].members[3].local_address = 0xc000;

    const auto built = detail::build_network_plan(d);
    INFO(format_diags(built.diagnostics()));
    REQUIRE(built);
    const auto composed = detail::lower_axi4_exchange_composition(built.value());
    INFO(format_diags(composed.diagnostics()));
    REQUIRE(composed);

    // Evaluate route_target directly against Stripe.member for multiple rounds.
    const auto &h = composed.value();
    detail::ConeEvaluator eval(h.ir);
    const auto target_sig = h.bindings.at("source/cpu/write.route_target").index;
    const auto addr_sig = h.bindings.at("source/cpu/write.route_address").index;
    for (std::uint64_t round = 0; round < 4; ++round) {
      for (unsigned member = 0; member < 4; ++member) {
        for (const std::uint64_t off : {std::uint64_t{0}, std::uint64_t{8}, std::uint64_t{63}}) {
          const auto addr = 0x80000000ULL + round * 256ULL + std::uint64_t{member} * 64ULL + off;
          const auto got = eval(target_sig, {}, {}, {{addr_sig, addr}});
          REQUIRE(got);
          CHECK(*got == member);
        }
      }
    }

    // Full RTL emission succeeds cleanly.
    const auto gen = generate(d);
    INFO(format_diags(gen.diagnostics()));
    REQUIRE(gen);
  }

  SECTION("Stripe-only default target routes misses to that member, not member 0") {
    auto d = base_striped();
    d.initiators[0].max_outstanding = 4;
    d.initiators[0].default_target = "ddr2";
    for (auto &t : d.targets)
      t.mappings.clear();
    d.address_stripes[0].stripe_bytes = 64;
    d.address_stripes[0].size = 0x100000;

    const auto built = detail::build_network_plan(d);
    INFO(format_diags(built.diagnostics()));
    REQUIRE(built);
    const auto miss = detail::miss_route(built.value(), "cpu");
    REQUIRE(miss);
    CHECK(built.value().targets[miss->target].name == "ddr2");
    CHECK(miss->window.base == 0x80000000ULL + 2 * 64ULL);
    CHECK(miss->window.size == 64ULL);

    const auto composed = detail::lower_axi4_exchange_composition(built.value());
    INFO(format_diags(composed.diagnostics()));
    REQUIRE(composed);
  }

  SECTION("Automatic default target prefers target mappings, then the smallest stripe") {
    auto d = base_striped();
    d.initiators[0].max_outstanding = 4;
    d.address_stripes[0].stripe_bytes = 64;
    d.address_stripes[0].size = 0x100000;
    {
      const auto built = detail::build_network_plan(d);
      INFO(format_diags(built.diagnostics()));
      REQUIRE(built);
      const auto miss = detail::miss_route(built.value(), "cpu");
      REQUIRE(miss);
      CHECK(built.value().targets[miss->target].name == "ddr0");
      CHECK(miss->window.base == 0x0ULL);
      CHECK(miss->window.size == 0x1000ULL);
    }
    for (auto &t : d.targets)
      t.mappings.clear();
    const auto built = detail::build_network_plan(d);
    INFO(format_diags(built.diagnostics()));
    REQUIRE(built);
    const auto miss = detail::miss_route(built.value(), "cpu");
    REQUIRE(miss);
    CHECK(built.value().targets[miss->target].name == "ddr0");
    CHECK(miss->window.base == 0x80000000ULL);
    CHECK(miss->window.size == 64ULL);
  }

  SECTION("Local miss completion needs region base and size on 4 KiB boundaries") {
    auto d = base_striped();
    for (auto &t : d.targets)
      t.mappings.clear();
    d.address_stripes[0].stripe_bytes = 64;
    d.address_stripes[0].size = 0x100000;
    {
      const auto built = detail::build_network_plan(d);
      INFO(format_diags(built.diagnostics()));
      REQUIRE(built);
      CHECK(detail::local_decode_miss(built.value(), 0));
      CHECK_FALSE(detail::miss_route(built.value(), "cpu"));
    }
    d.address_stripes[0].size = 0x300;
    const auto built = detail::build_network_plan(d);
    INFO(format_diags(built.diagnostics()));
    REQUIRE(built);
    CHECK_FALSE(detail::local_decode_miss(built.value(), 0));
    const auto miss = detail::miss_route(built.value(), "cpu");
    REQUIRE(miss);
    CHECK(built.value().targets[miss->target].name == "ddr0");
  }

  SECTION("Members with row-table capacities lower with stripe decode at the outlet") {
    auto d = base_striped();
    d.initiators[0].max_outstanding = 4;
    for (auto &t : d.targets)
      t.mappings.clear();
    d.targets[0].max_outstanding = 32;
    d.targets[1].max_outstanding = 128;
    d.targets[2].max_outstanding = 16;
    d.targets[2].capacity_split = TargetCapacitySplit{.reads = 8, .writes = 8};
    d.targets[3].max_outstanding = 4;
    const auto built = detail::build_network_plan(d);
    INFO(format_diags(built.diagnostics()));
    REQUIRE(built);
    for (unsigned k = 0; k < 4; ++k) {
      const auto profile = detail::axi4_outlet_profile(built.value(), k);
      REQUIRE(profile.stripes.size() == 1);
      CHECK(profile.stripes.front().member_index == k);
    }
    const auto gen = generate(d);
    INFO(format_diags(gen.diagnostics()));
    REQUIRE(gen);
  }

  SECTION("Multi-flow single target striping, AXI3, AXI4-Lite, width conversion, CDC and pipes") {
    // 1. Multi-flow target: 1 target with 4 flows as all 4 members.
    {
      auto d = base_striped();
      d.initiators[0].max_outstanding = 4;
      d.targets.resize(1);
      d.targets[0].flows = 4;
      d.targets[0].id_width = 8;
      d.targets[0].mappings.clear();
      d.address_stripes[0].stripe_bytes = 64;
      d.address_stripes[0].size = 0x100000;
      d.address_stripes[0].members = {
          {"ddr0", 0, 0x0},
          {"ddr0", 1, 0x100000},
          {"ddr0", 2, 0x200000},
          {"ddr0", 3, 0x300000},
      };
      const auto gen = generate(d);
      INFO(format_diags(gen.diagnostics()));
      REQUIRE(gen);
    }

    // 2. AXI4-Lite members with width conversion (64-bit initiator -> 32-bit Lite members).
    {
      auto d = base_striped();
      d.initiators[0].max_outstanding = 2;
      d.initiators[0].data_width = 64;
      for (auto &t : d.targets) {
        t.protocol = Protocol::Axi4Lite;
        t.data_width = 32;
        t.id_width.reset();
        t.len_width.reset();
        t.mappings.clear();
      }
      d.address_stripes[0].stripe_bytes = 64;
      d.address_stripes[0].size = 0x10000;
      const auto gen = generate(d);
      INFO(format_diags(gen.diagnostics()));
      REQUIRE(gen);
    }

    // 3. AXI3 members with exclusive: network and packets pipe (merger_holds).
    {
      auto d = base_striped();
      d.initiators[0].max_outstanding = 4;
      d.initiators[0].pipes.packets = {PipeSlice::Forward};
      for (auto &t : d.targets) {
        t.protocol = Protocol::Axi3;
        t.len_width = 4;
        t.exclusive = ExclusiveAccess::Network;
        t.mappings.clear();
      }
      d.address_stripes[0].stripe_bytes = 64;
      d.address_stripes[0].size = 0x100000;
      const auto gen = generate(d);
      INFO(format_diags(gen.diagnostics()));
      REQUIRE(gen);
    }

    // 4. Async clock crossing on one member with explicit graph topology.
    {
      auto d = base_striped();
      d.initiators[0].max_outstanding = 2;
      d.clock_domains[0].gated = false;
      d.reset_ports.push_back({"rst_slow_n"});
      ClockDomain slow{"slow", "clk_slow", "rst_slow_n"};
      slow.gated = false;
      d.clock_domains.push_back(std::move(slow));
      d.targets[3].clock_domain = "slow";
      for (auto &t : d.targets)
        t.mappings.clear();
      d.address_stripes[0].stripe_bytes = 64;
      d.address_stripes[0].size = 0x100000;
      ExchangeGraph req{
          .nodes = {{.name = "sw0", .clock_domain = "main"}},
          .links = {},
          .entries = {{"cpu", "sw0"}},
          .exits = {{"ddr0", "sw0"}, {"ddr1", "sw0"}, {"ddr2", "sw0"}, {"ddr3", "sw0"}},
      };
      ExchangeGraph rsp{
          .nodes = {{.name = "sw0", .clock_domain = "main"}},
          .links = {},
          .entries = {{"ddr0", "sw0"}, {"ddr1", "sw0"}, {"ddr2", "sw0"}, {"ddr3", "sw0"}},
          .exits = {{"cpu", "sw0"}},
      };
      d.topology = ExchangeTopology{std::move(req), std::move(rsp), {}};
      const auto gen = generate(d);
      INFO(format_diags(gen.diagnostics()));
      REQUIRE(gen);
    }

    // 5. Striped region combined with error_logging watching 32-bit AXI4 stripe members.
    {
      auto d = base_striped();
      d.initiators[0].data_width = 32;
      d.initiators[0].max_outstanding = 4;
      d.initiators.push_back(make_initiator("cfg", Protocol::Apb4, 32));
      for (auto &t : d.targets) {
        t.data_width = 32;
        t.mappings.clear();
      }
      d.address_stripes[0].stripe_bytes = 256;
      d.address_stripes[0].size = 0x10000;
      auto csr = make_target("csr", 0x100000, Protocol::Apb4, 32);
      csr.mappings = {{0x100000, 0x10000, 0x1000}};
      csr.log_registers = true;
      d.targets.push_back(std::move(csr));
      d.connectivity = Connectivity{
          .all = false,
          .pairs =
              {{"cpu", "ddr0"}, {"cpu", "ddr1"}, {"cpu", "ddr2"}, {"cpu", "ddr3"}, {"cfg", "csr"}},
      };
      d.error_logging.logs = {
          {"fault", {"ddr0", "ddr1", "ddr2", "ddr3"}, std::nullopt, false, {{.offset = 0x1000}}}};
      const auto gen = generate(d);
      INFO(format_diags(gen.diagnostics()));
      REQUIRE(gen);
      const auto it = std::ranges::find_if(
          gen.value(), [](const Artifact &a) { return a.path.ends_with(".map.json"); });
      REQUIRE(it != gen.value().end());
      const auto map = nlohmann::json::parse(it->text);
      const auto &def = map.at("definition");
      REQUIRE(def.contains("error_logs"));
      REQUIRE(def.contains("log_registers"));
      const auto &fault = def.at("error_logs").at("fault");
      CHECK(fault.at("watch").size() == 4);
      for (const char *mem : {"ddr0", "ddr1", "ddr2", "ddr3"}) {
        REQUIRE(fault.at("entries").contains(mem));
        const auto &entries = fault.at("entries").at(mem);
        REQUIRE(entries.size() == 1);
        CHECK(entries[0].at("base") == 0x80000000ULL);
        CHECK(entries[0].at("size") == 0x10000ULL);
        CHECK(fault.at("reachable_entries").at("cpu").at(mem) == nlohmann::json::array({0}));
      }

      // A register-window target cannot be a stripe region member.
      auto bad = d;
      bad.address_stripes[0].members[0].target = "csr";
      expect_rejected(bad, "NCL_STRIPE_SHAPE", "address_stripes[0].members[0].target");
    }
  }

  SECTION("Generated RTL size is independent of stripe count") {
    auto make_region = [](std::uint64_t stripes) {
      auto d = base_striped();
      d.address_width = 36;
      d.initiators[0].address_width = 36;
      d.initiators[0].max_outstanding = 2;
      for (auto &t : d.targets) {
        t.address_width = 34;
        t.mappings.clear();
      }
      d.address_stripes[0].base = 0x100000000ULL;
      d.address_stripes[0].stripe_bytes = 256;
      d.address_stripes[0].size = stripes * 256ULL;
      return d;
    };
    const auto small = generate(make_region(1ULL << 10));
    const auto large = generate(make_region(1ULL << 20));
    INFO(format_diags(small.diagnostics()));
    INFO(format_diags(large.diagnostics()));
    REQUIRE(small);
    REQUIRE(large);
    const auto verilog_bytes = [](const ArtifactSet &r) {
      return std::accumulate(r.begin(), r.end(), std::size_t{0},
                             [](std::size_t sum, const Artifact &f) {
                               return sum + (f.path.ends_with(".v") ? f.text.size() : 0);
                             });
    };
    const auto s_bytes = verilog_bytes(small.value());
    const auto l_bytes = verilog_bytes(large.value());
    REQUIRE(s_bytes > 0);
    // 1024x more stripes must not grow RTL size; only comparator literal bits may differ.
    const auto diff = s_bytes > l_bytes ? s_bytes - l_bytes : l_bytes - s_bytes;
    CHECK(diff < 512);
  }
}

TEST_CASE("Striped regions in maps, address tables, C headers and IP-XACT", "[stripe]") {
  SECTION("Map, address table and C header describe the region in O(N) space") {
    auto d = base_striped();
    d.initiators[0].max_outstanding = 4;
    d.address_stripes[0].stripe_bytes = 256;
    d.address_stripes[0].size = 0x1000000; // 16 MiB = 65536 stripes across 4 members
    d.address_stripes[0].line_bytes = 64;
    d.address_stripes[0].members[1].local_address = 0x1000;
    d.targets[0].mappings = {{0x0, 0x1000, 0x10000000}}; // ordinary mapping, non-aliased
    for (std::size_t i = 1; i < d.targets.size(); ++i)
      d.targets[i].mappings.clear();

    GenerationOptions opts;
    opts.address_table = true;
    opts.c_header = true;
    const auto gen = generate(d, opts);
    INFO(format_diags(gen.diagnostics()));
    REQUIRE(gen);

    const auto find_artifact = [&](std::string_view suffix) -> const Artifact & {
      const auto it = std::ranges::find_if(
          gen.value(), [&](const Artifact &a) { return a.path.ends_with(suffix); });
      REQUIRE(it != gen.value().end());
      return *it;
    };

    // 1. Map JSON: definition.stripes + definition.targets member rows without begin/end.
    const auto map = nlohmann::json::parse(find_artifact(".map.json").text);
    const auto &def = map.at("definition");
    REQUIRE(def.contains("stripes"));
    REQUIRE(def.at("stripes").size() == 1);
    const auto &s = def.at("stripes").at(0);
    CHECK(s.at("name") == "dram");
    CHECK(s.at("begin") == std::to_string(0x80000000ULL));
    CHECK(s.at("end") == std::to_string(0x81000000ULL));
    CHECK(s.at("stripe_bytes") == 256);
    CHECK(s.at("line_bytes") == 64);
    REQUIRE(s.at("members").size() == 4);
    CHECK(s.at("members").at(0).at("target") == "ddr0");
    CHECK(s.at("members").at(1).at("local") == std::to_string(0x1000ULL));
    CHECK(s.at("members").at(3).at("index") == 3);

    unsigned ordinary_rows = 0, stripe_member_rows = 0;
    for (const auto &row : def.at("targets")) {
      if (row.contains("stripe")) {
        ++stripe_member_rows;
        CHECK(row.at("stripe") == "dram");
        CHECK(!row.contains("begin"));
        CHECK(!row.contains("end"));
      } else {
        ++ordinary_rows;
      }
    }
    CHECK(ordinary_rows == 1);
    CHECK(stripe_member_rows == 4);

    // 2. Address table JSON & CSV: exactly one row for the striped region, never per stripe.
    const auto tbl = nlohmann::json::parse(find_artifact(".address_table.json").text);
    REQUIRE(tbl.at("initiators").size() == 1);
    const auto &wins = tbl.at("initiators").at(0).at("windows");
    REQUIRE(wins.size() == 2); // 1 ordinary window + 1 striped region
    CHECK(wins.at(0).at("target") == "ddr0");
    const auto &sw = wins.at(1);
    CHECK(sw.at("kind") == "stripe");
    CHECK(sw.at("name") == "dram");
    CHECK(sw.at("base") == "0x80000000");
    CHECK(sw.at("size") == "0x01000000");
    CHECK(sw.at("stripe_bytes") == 256);
    CHECK(sw.at("line_bytes") == 64);
    REQUIRE(sw.at("members").size() == 4);
    CHECK(sw.at("members").at(1).at("local_base") == "0x00001000");

    const auto &csv = find_artifact(".address_table.csv").text;
    CHECK(csv.find(",kind,stripe_bytes,members\n") != std::string::npos);
    CHECK(csv.find(",stripe,256,ddr0@0x00000000 ddr1@0x00001000") != std::string::npos);

    // 3. C header: all seven stripe macros present.
    const auto &hdr = find_artifact(".cpu.addresses.h").text;
    CHECK(hdr.find("#define NOCLOOM_STRIPED_CPU_DRAM_BASE (0x80000000U)") != std::string::npos);
    CHECK(hdr.find("#define NOCLOOM_STRIPED_CPU_DRAM_SIZE (0x1000000U)") != std::string::npos);
    CHECK(hdr.find("#define NOCLOOM_STRIPED_CPU_DRAM_STRIPE_BYTES (0x100U)") != std::string::npos);
    CHECK(hdr.find("#define NOCLOOM_STRIPED_CPU_DRAM_MEMBERS (0x4U)") != std::string::npos);
    CHECK(hdr.find("#define NOCLOOM_STRIPED_CPU_DRAM_MEMBER(addr)") != std::string::npos);
    CHECK(hdr.find("#define NOCLOOM_STRIPED_CPU_DRAM_LOCAL(addr)") != std::string::npos);
    CHECK(hdr.find("#define NOCLOOM_STRIPED_CPU_DRAM_GLOBAL(member, offset)") != std::string::npos);
  }

  SECTION("Error logging C headers and address tables coexist with striped regions") {
    auto d = base_striped();
    d.initiators[0].data_width = 32;
    d.initiators[0].max_outstanding = 4;
    d.initiators.push_back(make_initiator("cfg", Protocol::Apb4, 32));
    for (auto &t : d.targets) {
      t.data_width = 32;
      t.mappings.clear();
    }
    d.address_stripes[0].stripe_bytes = 256;
    d.address_stripes[0].size = 0x10000;
    auto csr = make_target("csr", 0x100000, Protocol::Apb4, 32);
    csr.mappings = {{0x100000, 0x10000, 0x1000}};
    csr.log_registers = true;
    d.targets.push_back(std::move(csr));
    d.connectivity = Connectivity{
        .all = false,
        .pairs =
            {{"cpu", "ddr0"}, {"cpu", "ddr1"}, {"cpu", "ddr2"}, {"cpu", "ddr3"}, {"cfg", "csr"}},
    };
    d.error_logging.logs = {
        {"fault", {"ddr0", "ddr1", "ddr2", "ddr3"}, std::nullopt, false, {{.offset = 0x1000}}}};
    GenerationOptions opts;
    opts.address_table = true;
    opts.c_header = true;
    const auto gen = generate(d, opts);
    INFO(format_diags(gen.diagnostics()));
    REQUIRE(gen);
    const auto has = [&](std::string_view suffix) {
      return std::ranges::any_of(gen.value(),
                                 [&](const Artifact &a) { return a.path.ends_with(suffix); });
    };
    CHECK(has(".error_logs.h"));
    CHECK(has(".cpu.addresses.h"));
    CHECK(has(".cfg.addresses.h"));
    const auto cpu_hdr = std::ranges::find_if(
        gen.value(), [](const Artifact &a) { return a.path.ends_with(".cpu.addresses.h"); });
    REQUIRE(cpu_hdr != gen.value().end());
    CHECK(cpu_hdr->text.find("NOCLOOM_STRIPED_CPU_DRAM_GLOBAL(member, offset)") !=
          std::string::npos);
    const auto cfg_hdr = std::ranges::find_if(
        gen.value(), [](const Artifact &a) { return a.path.ends_with(".cfg.addresses.h"); });
    REQUIRE(cfg_hdr != gen.value().end());
    CHECK(cfg_hdr->text.find("NOCLOOM_STRIPED_CFG_CSR_WINDOW_0_BASE") != std::string::npos);
  }

  SECTION("IP-XACT rejects definitions with address_stripes before writing") {
    auto d = base_striped();
    for (auto &t : d.targets)
      t.mappings.clear();

    GenerationOptions opts;
    opts.ipxact = true;
    const auto v = validate(d, opts);
    REQUIRE(!v);
    CHECK(v.diagnostics().front().code == "NCL_IPXACT_STRIPE");
    CHECK(v.diagnostics().front().field == "address_stripes[0]");

    const auto g = generate(d, opts);
    REQUIRE(!g);
    CHECK(g.diagnostics().front().code == "NCL_IPXACT_STRIPE");
    CHECK(g.diagnostics().front().field == "address_stripes[0]");

    const auto plain = generate(d);
    REQUIRE(plain);
    const auto added = add_ipxact(d, plain.value());
    REQUIRE(!added);
    CHECK(added.diagnostics().front().code == "NCL_IPXACT_STRIPE");
    CHECK(added.diagnostics().front().field == "address_stripes[0]");
  }

  SECTION("RTL, map, address table and C header sizes are independent of stripe count") {
    auto make_region = [](std::uint64_t stripes) {
      auto d = base_striped();
      d.address_width = 36;
      d.initiators[0].address_width = 36;
      d.initiators[0].max_outstanding = 2;
      for (auto &t : d.targets) {
        t.address_width = 34;
        t.mappings.clear();
      }
      d.address_stripes[0].base = 0x100000000ULL;
      d.address_stripes[0].stripe_bytes = 256;
      d.address_stripes[0].size = stripes * 256ULL;
      return d;
    };
    GenerationOptions opts;
    opts.address_table = true;
    opts.c_header = true;
    const auto small = generate(make_region(1ULL << 10), opts);
    const auto large = generate(make_region(1ULL << 20), opts);
    INFO(format_diags(small.diagnostics()));
    INFO(format_diags(large.diagnostics()));
    REQUIRE(small);
    REQUIRE(large);
    for (const std::string_view suffix :
         {".v", ".map.json", ".address_table.json", ".address_table.csv", ".addresses.h"}) {
      const auto sum_bytes = [&](const ArtifactSet &set) {
        return std::accumulate(set.begin(), set.end(), std::size_t{0},
                               [&](std::size_t acc, const Artifact &a) {
                                 return acc + (a.path.ends_with(suffix) ? a.text.size() : 0);
                               });
      };
      const auto sb = sum_bytes(small.value()), lb = sum_bytes(large.value());
      REQUIRE(sb > 0);
      const auto diff = sb > lb ? sb - lb : lb - sb;
      CHECK(diff < 512);
    }
  }
}

TEST_CASE("Partial stripe pages preserve admission and packet windows", "[stripe]") {
  auto d = base_striped();
  auto &stripe = d.address_stripes.front();
  for (auto &t : d.targets)
    t.mappings.clear();
  d.targets.resize(2);
  stripe.members.resize(2);
  stripe.members[0].local_address = 0x1000;
  stripe.members[1].local_address = 0x2000;
  stripe.stripe_bytes = 64;
  stripe.base = 0x80001000;
  stripe.size = 0x1100;
  d.initiators[0].max_outstanding = 4;

  std::vector<std::uint64_t> cut{0x80002000};
  SECTION("partial last page") {}
  SECTION("partial first and last pages around a page-sized region") {
    stripe.base += 128;
    stripe.size = 4096;
    cut.insert(cut.begin(), 0x80001000);
  }
  SECTION("conflicting route classes share the last page") {
    auto &s = d.initiators[0];
    s.route_classes = {"even", "odd"};
    s.default_class = "odd";
    s.id_ranges = {{0, 0, "even"}};
    d.targets.push_back(make_target("other", 0x80002800));
    d.targets.back().mappings.front().size = 0x800;
    d.connectivity =
        Connectivity{.pairs = {{"cpu", "ddr0", 0}, {"cpu", "ddr1", 0}, {"cpu", "other", 1}}};
    expect_rejected(d, "NCL_SOURCE_PATH", "connectivity.cpu");
    return;
  }
  const auto built = detail::build_network_plan(d);
  INFO(format_diags(built.diagnostics()));
  REQUIRE(built);
  const auto source = detail::initiator_profile(built.value(), 0);
  REQUIRE(source.admitted_windows);
  CHECK(*source.admitted_windows == std::vector<AddressWindow>{{0x80001000, 0x2000}});
  const auto packets = detail::packet_profile(built.value(), 0);
  REQUIRE_FALSE(packets.windows.empty());
  CHECK(packets.windows.front().window == AddressWindow{stripe.base, stripe.size});
  std::vector<std::uint64_t> misses;
  for (const auto &w : packets.windows)
    if (w.miss) {
      CHECK(w.window.size == 4096);
      misses.push_back(w.window.base);
    }
  CHECK(misses == cut);
  const auto product = generate(d);
  INFO(format_diags(product.diagnostics()));
  REQUIRE(product);
}

TEST_CASE("Direct slot tracking accounts for striped destinations", "[stripe]") {
  const auto check_slot_dest_width = [](const detail::Axi4InitiatorProfile &prof,
                                        unsigned expected_bits) {
    const auto hw = detail::lower_axi4_initiator(prof);
    INFO(format_diags(hw.diagnostics()));
    REQUIRE(hw);
    for (const char *key : {"wr.s0.dest", "rr.s0.dest"}) {
      REQUIRE(hw.value().bindings.contains(key));
      const auto vid = hw.value().bindings.at(key);
      CHECK(hw.value().ir.values.at(vid.index).width == expected_bits);
    }
  };
  const auto verilog_text = [](const ArtifactSet &set) {
    const auto it =
        std::ranges::find_if(set, [](const Artifact &a) { return a.path.ends_with(".v"); });
    REQUIRE(it != set.end());
    return it->text;
  };

  SECTION("Pure 4 KiB striped network uses narrow destination width without underflow") {
    auto d = base_striped();
    d.initiators[0].data_width = 32;
    d.initiators[0].max_outstanding = 4;
    d.targets.resize(2);
    for (auto &t : d.targets) {
      t.data_width = 32;
      t.address_width = 28;
      t.id_width = 6;
      t.mappings.clear();
    }
    d.address_stripes[0].base = 0x10000000ULL;
    d.address_stripes[0].size = 0x20000ULL;
    d.address_stripes[0].stripe_bytes = 4096;
    d.address_stripes[0].members.resize(2);

    const auto built = detail::build_network_plan(d);
    INFO(format_diags(built.diagnostics()));
    REQUIRE(built);
    const auto prof = detail::initiator_profile(built.value(), 0);
    CHECK(prof.destinations.empty());
    CHECK(prof.stripe_destinations.size() == 1);
    CHECK(prof.destination_count() == 2);
    check_slot_dest_width(prof, 1U);

    const auto gen = generate(d);
    INFO(format_diags(gen.diagnostics()));
    REQUIRE(gen);
    CHECK(verilog_text(gen.value()).find("reg [63:0]") == std::string::npos);
  }

  SECTION("One ordinary target plus 2-way 4 KiB stripe keeps destination tracking active") {
    auto d = base_striped();
    d.initiators[0].data_width = 32;
    d.initiators[0].max_outstanding = 4;
    d.targets.resize(3);
    d.targets[0].name = "t_ord";
    d.targets[0].data_width = 32;
    d.targets[0].address_width = 28;
    d.targets[0].id_width = 6;
    d.targets[0].mappings = {{0x00000000ULL, 0x10000ULL, 0}};
    for (std::size_t i = 1; i < 3; ++i) {
      d.targets[i].name = "t_s" + std::to_string(i - 1);
      d.targets[i].data_width = 32;
      d.targets[i].address_width = 28;
      d.targets[i].id_width = 6;
      d.targets[i].mappings.clear();
    }
    d.address_stripes[0].base = 0x10000000ULL;
    d.address_stripes[0].size = 0x20000ULL;
    d.address_stripes[0].stripe_bytes = 4096;
    d.address_stripes[0].members = {{"t_s0", 0, 0}, {"t_s1", 0, 0}};

    const auto built = detail::build_network_plan(d);
    INFO(format_diags(built.diagnostics()));
    REQUIRE(built);
    const auto prof = detail::initiator_profile(built.value(), 0);
    CHECK(prof.destinations.size() == 1);
    CHECK(prof.destination_count() == 3);
    check_slot_dest_width(prof, 2U);

    const auto gen = generate(d);
    INFO(format_diags(gen.diagnostics()));
    REQUIRE(gen);
  }

  SECTION("Two ordinary targets plus 2-way 4 KiB stripe allocate 2-bit slot destinations") {
    auto d = base_striped();
    d.initiators[0].data_width = 32;
    d.initiators[0].max_outstanding = 4;
    d.targets[0].name = "t_ord0";
    d.targets[1].name = "t_ord1";
    d.targets[2].name = "t_s0";
    d.targets[3].name = "t_s1";
    for (auto &t : d.targets) {
      t.data_width = 32;
      t.address_width = 28;
      t.id_width = 6;
    }
    d.targets[0].mappings = {{0x00000000ULL, 0x10000ULL, 0}};
    d.targets[1].mappings = {{0x00010000ULL, 0x10000ULL, 0}};
    d.targets[2].mappings.clear();
    d.targets[3].mappings.clear();
    d.address_stripes[0].base = 0x10000000ULL;
    d.address_stripes[0].size = 0x20000ULL;
    d.address_stripes[0].stripe_bytes = 4096;
    d.address_stripes[0].members = {{"t_s0", 0, 0}, {"t_s1", 0, 0}};

    const auto built = detail::build_network_plan(d);
    INFO(format_diags(built.diagnostics()));
    REQUIRE(built);
    const auto prof = detail::initiator_profile(built.value(), 0);
    CHECK(prof.destination_count() == 4);
    check_slot_dest_width(prof, 2U);

    const auto gen = generate(d);
    INFO(format_diags(gen.diagnostics()));
    REQUIRE(gen);
  }
}

TEST_CASE("Multi-flow striped targets generate explicit multi-path routes", "[stripe]") {
  const auto make_multiflow_yaml = [](bool with_ordinary) {
    const std::string ord = with_ordinary ? ", mappings: [{base: '0x00000000', size: '0x00010000', "
                                            "flow: 0, local_address: '0x0'}]"
                                          : "";
    return std::string(R"(schema_version: 10
name: multiflow_stripe
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: i0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, address_width: 28,
     id_width: 4, len_width: 8, attributes: amba, flows: 2)") +
           ord + R"(}
address_stripes:
  - name: sf
    base: '0x10000000'
    size: '0x00010000'
    stripe_bytes: 256
    members:
      - {target: t0, flow: 0, local_address: '0x10000'}
      - {target: t0, flow: 1, local_address: '0x20000'}
connectivity: all
topology:
  request:
    nodes: [{name: qa}, {name: qb}, {name: qc}, {name: qd}]
    links: [{from: qa, to: qb}, {from: qa, to: qc}, {from: qb, to: qd}, {from: qc, to: qd}]
    entries: [{endpoint: i0, node: qa}]
    exits: [{endpoint: t0, node: qd}]
  response:
    nodes: [{name: ra}, {name: rb}, {name: rc}, {name: rd}]
    links:
      - {from: ra, to: rb}
      - {from: ra, to: rc, stages: [{side: sender, pipes: [{slice: forward}, {slice: forward}]}]}
      - {from: rb, to: rd}
      - {from: rc, to: rd}
    entries: [{endpoint: t0, node: ra}]
    exits: [{endpoint: i0, node: rd}]
  routes:
    - {initiator: i0, target: t0, target_path: 0, request: [qa, qb, qd], response: [ra, rb, rd]}
    - {initiator: i0, target: t0, target_path: 1, request: [qa, qc, qd], response: [ra, rc, rd]}
output: {backend: verilog, language: verilog_2001}
)";
  };

  for (const bool with_ordinary : {false, true}) {
    const auto parsed = config::parse(make_multiflow_yaml(with_ordinary), "multiflow.yaml");
    INFO(format_diags(parsed.diagnostics()));
    REQUIRE(parsed);
    const auto gen = generate(parsed.value().definition);
    INFO(format_diags(gen.diagnostics()));
    REQUIRE(gen);
  }
}

TEST_CASE("Error logging observes striped blocks on overlapping targets and named defaults",
          "[stripe]") {
  SECTION("Overlapping ordinary mappings plus stripe widen entry address bits and blocks") {
    const char *yaml = R"(schema_version: 10
name: errlog_overlap_stripe
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: cfg, clock_domain: main, protocol: apb4, data_width: 32}
  - {name: m0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, address_width: 32,
     id_width: 4, len_width: 8, attributes: amba,
     mappings: [{base: '0x00000000', size: '0x00020000'},
                {base: '0x00004000', size: '0x00001000', local_address: '0x00040000'}]}
  - {name: t1, clock_domain: main, protocol: axi4, data_width: 32, address_width: 32,
     id_width: 4, len_width: 8, attributes: amba}
address_stripes:
  - name: dram
    base: '0x80000000'
    size: '0x00020000'
    stripe_bytes: 256
    members:
      - {target: t0, local_address: '0x00100000'}
      - {target: t1, local_address: '0x00000000'}
error_logging:
  registers: {name: csr, base: '0x00100000', size: '0x1000', clock_domain: main}
  logs:
    - name: fault
      watch: [t0, t1]
      loggers:
        - {}
connectivity:
  cfg: [csr]
  m0: [t0, t1]
output: {backend: verilog, language: verilog_2001}
)";
    const auto parsed = config::parse(yaml, "errlog_overlap.yaml");
    INFO(format_diags(parsed.diagnostics()));
    REQUIRE(parsed);
    const auto built = detail::build_network_plan(parsed.value().definition);
    INFO(format_diags(built.diagnostics()));
    REQUIRE(built);
    REQUIRE(built.value().error_logs.size() == 1);
    const auto &log = built.value().error_logs[0];
    const auto ti0 = built.value().target_index("t0");
    const auto seen_it = std::ranges::find(log.observed, ti0, &detail::ObservedTarget::target);
    REQUIRE(seen_it != log.observed.end());
    REQUIRE(seen_it->entry_address_bits.has_value());
    CHECK(*seen_it->entry_address_bits == 32U);
    REQUIRE(seen_it->sources.size() == 1);
    const auto has_stripe_block =
        std::ranges::any_of(seen_it->sources[0].blocks, [](const detail::ObservedBlock &b) {
          return b.base == 0x80000000ULL && b.size == 0x20000ULL && b.entry == 2U;
        });
    CHECK(has_stripe_block);

    const auto gen = generate(parsed.value().definition);
    INFO(format_diags(gen.diagnostics()));
    REQUIRE(gen);
  }

  SECTION(
      "Observed multi-flow striped targets and named defaults on observed sources are rejected") {
    auto d = base_striped();
    d.address_width = 16;
    d.initiators[0].address_width = 16;
    d.initiators[0].data_width = 32;
    auto cfg_init = make_initiator("cfg", Protocol::Apb4, 32);
    cfg_init.address_width = 16;
    d.initiators.push_back(std::move(cfg_init));
    d.targets.resize(1);
    d.targets[0].name = "mem";
    d.targets[0].data_width = 32;
    d.targets[0].address_width = 16;
    d.targets[0].id_width = 6;
    d.targets[0].flows = 2;
    d.targets[0].mappings.clear();
    auto csr = make_target("csr", 0x1000, Protocol::Apb4, 32);
    csr.address_width = 16;
    csr.mappings = {{0x1000, 0x1000, 0x0}};
    csr.log_registers = true;
    d.targets.push_back(std::move(csr));
    d.address_stripes[0].base = 0x8000;
    d.address_stripes[0].size = 0x8000;
    d.address_stripes[0].stripe_bytes = 256;
    d.address_stripes[0].members = {{"mem", 0, 0}, {"mem", 1, 0x4000}};
    d.connectivity = Connectivity{.all = false, .pairs = {{"cpu", "mem"}, {"cfg", "csr"}}};
    d.error_logging.logs = {{"fault", {"mem"}, std::nullopt, false, {{.offset = 0x0}}}};
    expect_rejected(d, "NCL_UNSUPPORTED_TOPOLOGY");
  }

  SECTION("Named default target on unwatched striped region coexisting with error logging") {
    auto d = base_striped();
    d.initiators[0].data_width = 32;
    d.initiators[0].default_target = "ddr1";
    d.initiators.push_back(make_initiator("cfg", Protocol::Apb4, 32));
    d.initiators.push_back(make_initiator("obs_m", Protocol::Axi4, 32));
    d.targets.resize(2);
    for (auto &t : d.targets) {
      t.data_width = 32;
      t.mappings.clear();
    }
    auto obs_t = make_target("obs_t", 0x200000, Protocol::Axi4, 32);
    obs_t.mappings = {{0x200000, 0x10000, 0x0}};
    d.targets.push_back(std::move(obs_t));
    auto csr = make_target("csr", 0x100000, Protocol::Apb4, 32);
    csr.mappings = {{0x100000, 0x10000, 0x1000}};
    csr.log_registers = true;
    d.targets.push_back(std::move(csr));
    d.address_stripes[0].base = 0x80000000ULL;
    d.address_stripes[0].size = 0x10000ULL;
    d.address_stripes[0].stripe_bytes = 256;
    d.address_stripes[0].members = {{"ddr0", 0, 0}, {"ddr1", 0, 0}};
    d.connectivity = Connectivity{
        .all = false,
        .pairs = {{"cpu", "ddr0"}, {"cpu", "ddr1"}, {"obs_m", "obs_t"}, {"cfg", "csr"}}};
    d.error_logging.logs = {{"fault", {"obs_t"}, std::nullopt, false, {{.offset = 0x1000}}}};

    const auto built = detail::build_network_plan(d);
    INFO(format_diags(built.diagnostics()));
    REQUIRE(built);
    const auto cpu_idx = static_cast<unsigned>(
        std::ranges::find(built.value().sources, "cpu", &detail::SourcePlan::name) -
        built.value().sources.begin());
    const auto prof = detail::initiator_profile(built.value(), cpu_idx);
    REQUIRE(prof.miss_kept.has_value());
    CHECK(prof.miss_kept->base == 0x80000100ULL);
    CHECK(prof.miss_kept->bits == 0xffULL);
  }
}

TEST_CASE("Partial-page stripes emit cut_page connectivity contract", "[stripe]") {
  for (const std::pair<std::uint64_t, std::uint64_t> span :
       std::array<std::pair<std::uint64_t, std::uint64_t>, 2>{
           {{0x80001080ULL, 0x100ULL}, {0x80001080ULL, 0x1000ULL}}}) {
    auto d = base_striped();
    d.initiators[0].data_width = 32;
    d.initiators[0].max_outstanding = 4;
    d.targets.resize(2);
    for (auto &t : d.targets) {
      t.data_width = 32;
      t.mappings.clear();
    }
    d.address_stripes[0].base = span.first;
    d.address_stripes[0].size = span.second;
    d.address_stripes[0].stripe_bytes = 64;
    d.address_stripes[0].members.resize(2);

    const auto gen = generate(d);
    INFO(format_diags(gen.diagnostics()));
    REQUIRE(gen);
    const auto map_it = std::ranges::find_if(
        gen.value(), [](const Artifact &a) { return a.path.ends_with(".map.json"); });
    REQUIRE(map_it != gen.value().end());
    const auto map = nlohmann::json::parse(map_it->text);
    const auto &conn = map.at("definition").at("contract").at("connectivity");
    CHECK(conn.contains("cut_page"));
    CHECK_FALSE(conn.contains("sub_page_remainder"));
  }
}

TEST_CASE("Striped packet boundaries ignore unrelated ordinary mappings and default member fields",
          "[stripe]") {
  SECTION("Small ordinary mapping on a member does not shrink a 4 KiB stripe boundary") {
    auto d = base_striped();
    d.targets.resize(2);
    d.targets[0].mappings = {{0x0ULL, 64ULL, 0x100000ULL}};
    d.targets[1].mappings.clear();
    for (auto &t : d.targets) {
      t.exclusive = ExclusiveAccess::Network;
      t.exclusive_monitor = ExclusiveMonitorOptions{2, 64};
    }
    d.address_stripes[0].base = 0x80000000ULL;
    d.address_stripes[0].size = 0x20000ULL;
    d.address_stripes[0].stripe_bytes = 4096;
    d.address_stripes[0].members.resize(2);

    const auto built = detail::build_network_plan(d);
    INFO(format_diags(built.diagnostics()));
    REQUIRE(built);
    const auto pkt = detail::packet_profile(built.value(), 0);
    const auto stripe_it = std::ranges::find_if(pkt.windows, [](const detail::Axi4PacketWindow &w) {
      return w.window.base == 0x80000000ULL;
    });
    REQUIRE(stripe_it != pkt.windows.end());
    CHECK(stripe_it->boundary_bytes == 4096ULL);
    CHECK(stripe_it->max_bytes >= 128ULL);
  }

  SECTION("Missing member protocol or data_width does not emit spurious stripe shape errors") {
    auto d = base_striped();
    d.targets.resize(2);
    for (auto &t : d.targets)
      t.mappings.clear();
    d.address_stripes[0].members.resize(2);
    d.transport = TransportOptions{};
    d.transport->data_width = 64;
    d.targets[1].protocol = std::nullopt;
    d.targets[1].data_width = std::nullopt;

    const auto status = validate(d);
    REQUIRE_FALSE(status);
    CHECK(std::ranges::any_of(status.diagnostics(), [](const Diagnostic &diag) {
      return diag.code == "NCL_SCHEMA_MISSING_FIELD";
    }));
    CHECK(std::ranges::none_of(status.diagnostics(), [](const Diagnostic &diag) {
      return diag.code == "NCL_STRIPE_SHAPE";
    }));
  }
}

TEST_CASE("Shadowed ordinary mappings handle default targets and stripes without crashing",
          "[stripe]") {
  SECTION("Multi-flow target with shadowed flow 0 falls back to striped flow 1 default") {
    const char *yaml = R"(schema_version: 10
name: shadow_flow_stripe
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8,
     max_outstanding: 4, default_target: t0}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, address_width: 28,
     id_width: 4, len_width: 8, attributes: amba, flows: 2,
     mappings: [{base: '0x00000000', size: '0x00002000', flow: 0}]}
  - {name: t1, clock_domain: main, protocol: axi4, data_width: 32, address_width: 28,
     id_width: 4, len_width: 8, attributes: amba,
     mappings: [{base: '0x00000000', size: '0x00001000'},
                {base: '0x00001000', size: '0x00001000'}]}
  - {name: t2, clock_domain: main, protocol: axi4, data_width: 32, address_width: 28,
     id_width: 4, len_width: 8, attributes: amba}
address_stripes:
  - {name: s1, base: '0x10000000', size: '0x00010000', stripe_bytes: 256,
     members: [{target: t0, flow: 1, local_address: '0x0'}, {target: t2, local_address: '0x0'}]}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";
    const auto parsed = config::parse(yaml, "shadow_stripe.yaml");
    INFO(format_diags(parsed.diagnostics()));
    REQUIRE(parsed);
    const auto built = detail::build_network_plan(parsed.value().definition);
    INFO(format_diags(built.diagnostics()));
    REQUIRE(built);
    const auto miss = detail::miss_route(built.value(), "m0");
    REQUIRE(miss.has_value());
    CHECK(built.value().targets[miss->target].name == "t0");
    CHECK(miss->target_path == 1U);
    CHECK(miss->window.base == 0x10000000ULL);
    const auto pkt = detail::packet_profile(built.value(), 0);
    REQUIRE(pkt.fallback.has_value());
    CHECK(pkt.fallback->group == built.value().flow_group(miss->target, 1U));
    const auto gen = generate(parsed.value().definition);
    INFO(format_diags(gen.diagnostics()));
    REQUIRE(gen);
  }

  SECTION("Completely shadowed target as named default target is rejected cleanly") {
    const char *yaml = R"(schema_version: 10
name: shadow_nostripe
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8,
     default_target: t0}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, address_width: 28,
     id_width: 4, len_width: 8, attributes: amba,
     mappings: [{base: '0x00000000', size: '0x00002000'}]}
  - {name: t1, clock_domain: main, protocol: axi4, data_width: 32, address_width: 28,
     id_width: 4, len_width: 8, attributes: amba,
     mappings: [{base: '0x00000000', size: '0x00001000'},
                {base: '0x00001000', size: '0x00001000'}]}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";
    const auto parsed = config::parse(yaml, "shadow_nostripe.yaml");
    INFO(format_diags(parsed.diagnostics()));
    REQUIRE(parsed);
    expect_rejected(parsed.value().definition, "NCL_CONNECTIVITY_REFERENCE",
                    "initiators[0].default_target");
  }

  SECTION("Completely shadowed non-default target and translation target still generate") {
    const char *nondef_yaml = R"(schema_version: 10
name: shadow_nondef
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8,
     max_outstanding: 4}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8,
     attributes: amba, mappings: [{base: '0x00000000', size: '0x00002000'}]}
  - {name: t1, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8,
     attributes: amba,
     mappings: [{base: '0x00000000', size: '0x00001000'},
                {base: '0x00001000', size: '0x00001000'}]}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";
    const auto parsed = config::parse(nondef_yaml, "shadow_nondef.yaml");
    INFO(format_diags(parsed.diagnostics()));
    REQUIRE(parsed);
    const auto gen = generate(parsed.value().definition);
    INFO(format_diags(gen.diagnostics()));
    REQUIRE(gen);

    const char *trans_yaml = R"(schema_version: 10
name: shadow_translation
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m0, clock_domain: main, protocol: axi5, data_width: 64, id_width: 2, len_width: 8,
     translation_target: t0,
     axi5: {untranslated: v3, sid_width: 16, ssid_width: 8, mmu_flow: true}}
targets:
  - {name: t0, clock_domain: main, protocol: axi5, data_width: 64, id_width: 6, len_width: 8,
     attributes: amba, axi5: {untranslated: v3, sid_width: 16, ssid_width: 8, mmu_flow: true},
     mappings: [{base: '0x00000000', size: '0x00002000'}]}
  - {name: t1, clock_domain: main, protocol: axi5, data_width: 64, id_width: 6, len_width: 8,
     attributes: amba, axi5: {untranslated: v3, sid_width: 16, ssid_width: 8, mmu_flow: true},
     mappings: [{base: '0x00000000', size: '0x00001000'},
                {base: '0x00001000', size: '0x00001000'}]}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";
    const auto tparsed = config::parse(trans_yaml, "shadow_translation.yaml");
    INFO(format_diags(tparsed.diagnostics()));
    REQUIRE(tparsed);
    const auto tgen = generate(tparsed.value().definition);
    INFO(format_diags(tgen.diagnostics()));
    REQUIRE(tgen);
  }

  SECTION("Shadowed-only initiator allows local miss completion and rejects routed miss paths") {
    const char *local_yaml = R"(schema_version: 10
name: shadow_only_local
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8,
     max_outstanding: 1}
  - {name: m1, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8,
     max_outstanding: 1}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 5, len_width: 8,
     attributes: amba, flows: 2,
     mappings: [{base: '0x00000000', size: '0x00002000', flow: 0},
                {base: '0x00000000', size: '0x00001000', flow: 1},
                {base: '0x00001000', size: '0x00001000', flow: 1}]}
connectivity:
  m0: [{target: t0, target_path: 0}]
  m1: [{target: t0, target_path: 1}]
output: {backend: verilog, language: verilog_2001}
)";
    const auto lparsed = config::parse(local_yaml, "shadow_only_local.yaml");
    INFO(format_diags(lparsed.diagnostics()));
    REQUIRE(lparsed);
    const auto lplan = detail::build_network_plan(lparsed.value().definition);
    INFO(format_diags(lplan.diagnostics()));
    REQUIRE(lplan);
    CHECK(detail::local_decode_miss(lplan.value(), 0));
    CHECK(!detail::miss_route(lplan.value(), "m0").has_value());
    const auto lgen = generate(lparsed.value().definition);
    INFO(format_diags(lgen.diagnostics()));
    REQUIRE(lgen);

    auto routed = lparsed.value().definition;
    routed.initiators[0].max_outstanding = 4;
    expect_rejected(routed, "NCL_CONNECTIVITY_REFERENCE", "connectivity");
  }

  SECTION("Narrow initiator without default_target falls back to high live mapping") {
    const char *yaml = R"(schema_version: 10
name: narrow_shadow_high_live
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m0, clock_domain: main, protocol: axi4, data_width: 32, address_width: 16,
     id_width: 2, len_width: 8, max_outstanding: 4}
  - {name: m1, clock_domain: main, protocol: axi4, data_width: 32, address_width: 32,
     id_width: 2, len_width: 8, max_outstanding: 4}
  - {name: m2, clock_domain: main, protocol: axi4, data_width: 32, address_width: 32,
     id_width: 2, len_width: 8, max_outstanding: 4}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, address_width: 32,
     id_width: 6, len_width: 8, attributes: amba, flows: 2,
     mappings: [{base: '0x00000000', size: '0x00002000', flow: 0},
                {base: '0x00010000', size: '0x00001000', flow: 0},
                {base: '0x00000000', size: '0x00001000', flow: 1},
                {base: '0x00001000', size: '0x00001000', flow: 1}]}
connectivity:
  m0: [{target: t0, target_path: 0}]
  m1: [{target: t0, target_path: 1}]
  m2: [{target: t0, target_path: 0}]
output: {backend: verilog, language: verilog_2001}
)";
    const auto parsed = config::parse(yaml, "narrow_shadow_high_live.yaml");
    INFO(format_diags(parsed.diagnostics()));
    REQUIRE(parsed);
    const auto multi_plan = detail::build_network_plan(parsed.value().definition);
    INFO(format_diags(multi_plan.diagnostics()));
    REQUIRE(multi_plan);
    const auto miss = detail::miss_route(multi_plan.value(), "m0");
    REQUIRE(miss.has_value());
    CHECK(multi_plan.value().targets[miss->target].name == "t0");
    CHECK(miss->target_path == 0U);
    CHECK(miss->window.base == 0x00010000ULL);
    CHECK(!detail::local_decode_miss(multi_plan.value(), 0));
    const auto mgen = generate(parsed.value().definition);
    INFO(format_diags(mgen.diagnostics()));
    REQUIRE(mgen);

    auto single = parsed.value().definition;
    for (auto &init : single.initiators)
      init.max_outstanding = 1;
    const auto single_plan = detail::build_network_plan(single);
    INFO(format_diags(single_plan.diagnostics()));
    REQUIRE(single_plan);
    CHECK(detail::local_decode_miss(single_plan.value(), 0));
    CHECK(!detail::miss_route(single_plan.value(), "m0").has_value());
    const auto sgen = generate(single);
    INFO(format_diags(sgen.diagnostics()));
    REQUIRE(sgen);
  }

  SECTION("Named default target reaching only a shadowed flow is rejected") {
    const char *yaml = R"(schema_version: 10
name: shadow_default_flow
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8,
     default_target: t0}
  - {name: m1, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, address_width: 28,
     id_width: 4, len_width: 8, attributes: amba, flows: 2,
     mappings: [{base: '0x00000000', size: '0x00002000', flow: 0}]}
  - {name: t1, clock_domain: main, protocol: axi4, data_width: 32, address_width: 28,
     id_width: 4, len_width: 8, attributes: amba,
     mappings: [{base: '0x00000000', size: '0x00001000'},
                {base: '0x00001000', size: '0x00001000'}]}
  - {name: t2, clock_domain: main, protocol: axi4, data_width: 32, address_width: 28,
     id_width: 4, len_width: 8, attributes: amba}
address_stripes:
  - {name: s1, base: '0x10000000', size: '0x00010000', stripe_bytes: 256,
     members: [{target: t0, flow: 1, local_address: '0x0'}, {target: t2, local_address: '0x0'}]}
connectivity:
  m0: [{target: t0, target_path: 0}, t1]
  m1: [t0, t1, t2]
output: {backend: verilog, language: verilog_2001}
)";
    const auto parsed = config::parse(yaml, "shadow_default_flow.yaml");
    INFO(format_diags(parsed.diagnostics()));
    REQUIRE(parsed);
    expect_rejected(parsed.value().definition, "NCL_CONNECTIVITY_REFERENCE",
                    "initiators[0].default_target");
  }

  SECTION("Named default target whose low mapping is shadowed uses its live high mapping") {
    const char *yaml = R"(schema_version: 10
name: shadow_low_live_high
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: cpu0, clock_domain: main, protocol: axi4, data_width: 64, address_width: 16,
     id_width: 4, len_width: 8, max_outstanding: 4, default_target: t0}
  - {name: cpu1, clock_domain: main, protocol: axi4, data_width: 64, address_width: 32,
     access: write_only, id_width: 4, len_width: 8, max_outstanding: 4}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 64, address_width: 32,
     id_width: 6, len_width: 8, attributes: amba,
     mappings: [{base: '0x00000000', size: '0x00002000'},
                {base: '0x00010000', size: '0x00001000'}]}
  - {name: t1, clock_domain: main, protocol: axi4, data_width: 64, address_width: 32,
     id_width: 6, len_width: 8, attributes: amba,
     mappings: [{base: '0x00000000', size: '0x00001000'},
                {base: '0x00001000', size: '0x00001000'}]}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";
    const auto parsed = config::parse(yaml, "shadow_low_live_high.yaml");
    INFO(format_diags(parsed.diagnostics()));
    REQUIRE(parsed);
    const auto built = detail::build_network_plan(parsed.value().definition);
    INFO(format_diags(built.diagnostics()));
    REQUIRE(built);
    const auto miss = detail::miss_route(built.value(), "cpu0");
    REQUIRE(miss.has_value());
    CHECK(built.value().targets[miss->target].name == "t0");
    CHECK(miss->window.base == 0x00010000ULL);
    const auto gen = generate(parsed.value().definition);
    INFO(format_diags(gen.diagnostics()));
    REQUIRE(gen);
  }
}

TEST_CASE("Atomic initiators preserve stripe edges in cut_page connectivity contract", "[stripe]") {
  const auto cut_page_of = [](const char *yaml) {
    const auto parsed = config::parse(yaml, "atomic_cut_page.yaml");
    INFO(format_diags(parsed.diagnostics()));
    REQUIRE(parsed);
    const auto gen = generate(parsed.value().definition);
    INFO(format_diags(gen.diagnostics()));
    REQUIRE(gen);
    const auto map_it = std::ranges::find_if(
        gen.value(), [](const Artifact &a) { return a.path.ends_with(".map.json"); });
    REQUIRE(map_it != gen.value().end());
    const auto map = nlohmann::json::parse(map_it->text);
    const auto &conn = map.at("definition").at("contract").at("connectivity");
    REQUIRE(conn.contains("cut_page"));
    return conn.at("cut_page").get<std::string>();
  };

  const std::string with_stripe = cut_page_of(R"(schema_version: 10
name: atomic_plus_stripe
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m_at, clock_domain: main, protocol: axi5, data_width: 64, id_width: 2, len_width: 8,
     max_outstanding: 4, axi5: {atomic: true}}
  - {name: m_st, clock_domain: main, protocol: axi4, data_width: 64, id_width: 2, len_width: 8,
     max_outstanding: 4}
targets:
  - {name: t_at, clock_domain: main, protocol: axi5, data_width: 64, address_width: 28,
     id_width: 4, len_width: 8, attributes: amba, atomic: target,
     mappings: [{base: '0x00000000', size: '0x00010000'}]}
  - {name: t_s0, clock_domain: main, protocol: axi4, data_width: 64, address_width: 28,
     id_width: 4, len_width: 8, attributes: amba}
  - {name: t_s1, clock_domain: main, protocol: axi4, data_width: 64, address_width: 28,
     id_width: 4, len_width: 8, attributes: amba}
address_stripes:
  - {name: sub_s, base: '0x80001080', size: '0x00000100', stripe_bytes: 64,
     members: [{target: t_s0, local_address: '0x0'}, {target: t_s1, local_address: '0x0'}]}
connectivity:
  m_at: [t_at]
  m_st: [t_s0, t_s1]
output: {backend: verilog, language: verilog_2001}
)");
  CHECK(with_stripe ==
        "ordinary_packets_cut_at_mapping_and_stripe_edges_routed_gap_uses_default_target_no_bus_"
        "access_atomic_gap_in_partially_mapped_page_local_target_failure");

  const std::string ordinary_only = cut_page_of(R"(schema_version: 10
name: atomic_ordinary_cut
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m_at, clock_domain: main, protocol: axi5, data_width: 64, id_width: 2, len_width: 8,
     max_outstanding: 4, axi5: {atomic: true}}
targets:
  - {name: t_at, clock_domain: main, protocol: axi5, data_width: 64, address_width: 28,
     id_width: 4, len_width: 8, attributes: amba, atomic: target,
     mappings: [{base: '0x00001000', size: '0x00000100'}]}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)");
  CHECK(ordinary_only ==
        "ordinary_packets_cut_at_mapping_edges_routed_gap_uses_default_target_no_bus_access_"
        "atomic_gap_in_partially_mapped_page_local_target_failure");
}

TEST_CASE("Unified miss planning covers all branches and error-log steering", "[stripe]") {
  const auto check_miss = [](const char *yaml, const std::string &src,
                             const std::string &want_target, bool want_stripe,
                             std::uint64_t want_base, std::uint64_t want_size,
                             std::uint64_t want_kept_base, std::uint64_t want_kept_bits) {
    const auto parsed = config::parse(yaml, "unified_miss.yaml");
    INFO(format_diags(parsed.diagnostics()));
    REQUIRE(parsed);
    const auto &d = parsed.value().definition;
    const auto built = detail::build_network_plan(d);
    INFO(format_diags(built.diagnostics()));
    REQUIRE(built);
    const auto &plan = built.value();
    const auto miss = detail::miss_route(plan, src);
    REQUIRE(miss.has_value());
    CHECK(plan.targets[miss->target].name == want_target);
    CHECK(miss->stripe == want_stripe);
    CHECK(miss->window.base == want_base);
    CHECK(miss->window.size == want_size);
    CHECK(miss->kept_base == want_kept_base);
    CHECK(miss->kept_bits == want_kept_bits);
    const auto gen = generate(d);
    INFO(format_diags(gen.diagnostics()));
    REQUIRE(gen);
    const auto table = add_address_table(gen.value());
    INFO(format_diags(table.diagnostics()));
    REQUIRE(table);
    const auto at_it = std::ranges::find_if(
        table.value(), [](const Artifact &a) { return a.path.ends_with(".address_table.json"); });
    REQUIRE(at_it != table.value().end());
    const auto at = nlohmann::json::parse(at_it->text);
    for (const auto &init : at.at("initiators")) {
      const auto name = init.at("name").get<std::string>();
      const auto planned = detail::default_target(plan, name);
      const std::string want = planned ? plan.targets[*planned].name : "";
      CHECK(init.at("default_target").get<std::string>() == want);
    }
    const auto sit = std::ranges::find(plan.sources, src, &detail::SourcePlan::name);
    REQUIRE(sit != plan.sources.end());
    const auto si = static_cast<unsigned>(sit - plan.sources.begin());
    const auto ip = detail::initiator_profile(plan, si);
    if (plan.observes_miss_address) {
      REQUIRE(ip.miss_kept.has_value());
      CHECK(ip.miss_kept->base == want_kept_base);
      CHECK(ip.miss_kept->bits == want_kept_bits);
    }
  };

  SECTION("Narrow axi4_lite named default on stripe with high ordinary mapping and error log") {
    check_miss(R"(schema_version: 10
name: u_lite_stripe_def
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m0, clock_domain: main, protocol: axi4_lite, data_width: 32, address_width: 16,
     default_target: t1}
  - {name: m1, clock_domain: main, protocol: axi4_lite, data_width: 32}
  - {name: m_obs, clock_domain: main, protocol: apb4, data_width: 32}
  - {name: m_apb, clock_domain: main, protocol: apb4, data_width: 32}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8,
     attributes: amba, max_outstanding: 2, timeout: {cycles: 16, on_expiry: report}}
  - {name: t1, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8,
     attributes: amba, max_outstanding: 2,
     mappings: [{base: '0x00010000', size: '0x00001000', local_address: '0x00002000'}]}
  - {name: t_obs, clock_domain: main, protocol: apb4, data_width: 32, attributes: amba,
     mappings: [{base: '0x00020000', size: '0x00001000'}]}
address_stripes:
  - {name: s0, base: '0x00000000', size: '0x00002000', stripe_bytes: 256,
     members: [{target: t0}, {target: t1}]}
error_logging:
  registers: {name: csr, base: '0x00040000', size: '0x00001000', clock_domain: main}
  logs: [{name: l0, watch: [t_obs], loggers: [{offset: '0x0'}]}]
connectivity:
  m0: [t0, t1]
  m1: [t0, t1]
  m_obs: [t_obs]
  m_apb: [csr]
output: {backend: verilog, language: verilog_2001}
)",
               "m0", "t1", true, 0x00000100ULL, 0x100ULL, 0x00000100ULL, 0xFFULL);
  }

  SECTION("Narrow apb4 automatic default with high-address fallback and error logging") {
    check_miss(R"(schema_version: 10
name: u_apb_high_auto
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m0, clock_domain: main, protocol: apb4, data_width: 32, address_width: 16}
  - {name: m1, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8,
     max_outstanding: 2}
  - {name: m2, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8,
     max_outstanding: 2}
  - {name: m_obs, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8}
  - {name: m_apb, clock_domain: main, protocol: apb4, data_width: 32}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 6, len_width: 8,
     attributes: amba, flows: 2,
     mappings: [{base: '0x00000000', size: '0x00002000', flow: 0},
                {base: '0x00020000', size: '0x00001000', flow: 0},
                {base: '0x00000000', size: '0x00001000', flow: 1},
                {base: '0x00001000', size: '0x00001000', flow: 1}]}
  - {name: t1, clock_domain: main, protocol: axi4, data_width: 32, id_width: 6, len_width: 8,
     attributes: amba, flows: 2, timeout: {cycles: 16, on_expiry: report},
     mappings: [{base: '0x00004000', size: '0x00004000', flow: 0},
                {base: '0x00010000', size: '0x00002000', flow: 0},
                {base: '0x00004000', size: '0x00002000', flow: 1},
                {base: '0x00006000', size: '0x00002000', flow: 1}]}
  - {name: t_obs, clock_domain: main, protocol: axi4, data_width: 32, id_width: 6, len_width: 8,
     attributes: amba, mappings: [{base: '0x00030000', size: '0x00001000'}]}
error_logging:
  registers: {name: csr, base: '0x00040000', size: '0x00001000', clock_domain: main}
  logs: [{name: l0, watch: [t_obs], loggers: [{offset: '0x0'}]}]
connectivity:
  m0: [{target: t0, target_path: 0}, {target: t1, target_path: 0}]
  m1: [{target: t0, target_path: 1}, {target: t1, target_path: 1}]
  m2: [{target: t0, target_path: 0}, {target: t1, target_path: 0}]
  m_obs: [t_obs]
  m_apb: [csr]
output: {backend: verilog, language: verilog_2001}
)",
               "m0", "t0", false, 0x00020000ULL, 0x1000ULL, 0x00020000ULL, 0xFFFULL);
  }

  SECTION("Narrow apb4 named default in striped network with high ordinary mapping and error log") {
    check_miss(R"(schema_version: 10
name: u_apb_stripe_def
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m0, clock_domain: main, protocol: apb4, data_width: 32, address_width: 16,
     default_target: t0}
  - {name: m2, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8,
     max_outstanding: 2}
  - {name: m_obs, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8}
  - {name: m_apb, clock_domain: main, protocol: apb4, data_width: 32}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 6, len_width: 8,
     attributes: amba,
     mappings: [{base: '0x00000000', size: '0x00002000'},
                {base: '0x00010000', size: '0x00001000'}]}
  - {name: t1, clock_domain: main, protocol: axi4, data_width: 32, id_width: 6, len_width: 8,
     attributes: amba, timeout: {cycles: 16, on_expiry: report},
     mappings: [{base: '0x00000000', size: '0x00001000'},
                {base: '0x00001000', size: '0x00001000'}]}
  - {name: t2, clock_domain: main, protocol: axi4, data_width: 32, id_width: 6, len_width: 8,
     attributes: amba}
  - {name: t3, clock_domain: main, protocol: axi4, data_width: 32, id_width: 6, len_width: 8,
     attributes: amba}
  - {name: t_obs, clock_domain: main, protocol: axi4, data_width: 32, id_width: 6, len_width: 8,
     attributes: amba, mappings: [{base: '0x00030000', size: '0x00001000'}]}
address_stripes:
  - {name: s0, base: '0x00004000', size: '0x00001000', stripe_bytes: 256,
     members: [{target: t2}, {target: t3}]}
error_logging:
  registers: {name: csr, base: '0x00040000', size: '0x00001000', clock_domain: main}
  logs: [{name: l0, watch: [t_obs], loggers: [{offset: '0x0'}]}]
connectivity:
  m0: [t0, t1]
  m2: [t0, t1, t2, t3]
  m_obs: [t_obs]
  m_apb: [csr]
output: {backend: verilog, language: verilog_2001}
)",
               "m0", "t0", false, 0x00010000ULL, 0x1000ULL, 0x00010000ULL, 0xFFFULL);
  }

  SECTION("Non-striped apb4 named default with error logging steers to named target") {
    check_miss(R"(schema_version: 10
name: u_apb_plain_def
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m0, clock_domain: main, protocol: apb4, data_width: 32, default_target: t0}
  - {name: m2, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8,
     max_outstanding: 2}
  - {name: m_obs, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8}
  - {name: m_apb, clock_domain: main, protocol: apb4, data_width: 32}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 6, len_width: 8,
     attributes: amba, mappings: [{base: '0x00010000', size: '0x00010000'}]}
  - {name: t1, clock_domain: main, protocol: axi4, data_width: 32, id_width: 6, len_width: 8,
     attributes: amba, timeout: {cycles: 16, on_expiry: report},
     mappings: [{base: '0x00000000', size: '0x00001000'}]}
  - {name: t_obs, clock_domain: main, protocol: axi4, data_width: 32, id_width: 6, len_width: 8,
     attributes: amba, mappings: [{base: '0x00030000', size: '0x00001000'}]}
error_logging:
  registers: {name: csr, base: '0x00040000', size: '0x00001000', clock_domain: main}
  logs: [{name: l0, watch: [t_obs], loggers: [{offset: '0x0'}]}]
connectivity:
  m0: [t0, t1]
  m2: [t0, t1]
  m_obs: [t_obs]
  m_apb: [csr]
output: {backend: verilog, language: verilog_2001}
)",
               "m0", "t0", false, 0x00010000ULL, 0x10000ULL, 0x00010000ULL, 0xFFFFULL);
  }

  SECTION("Shadowed ordinary mapping plus live stripe on named default selects first stripe") {
    check_miss(R"(schema_version: 10
name: u_shadow_stripe_def
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m0, clock_domain: main, protocol: axi4, data_width: 64, id_width: 2, len_width: 8,
     max_outstanding: 4, default_target: t0}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 64, id_width: 4, len_width: 8,
     attributes: amba, max_outstanding: 4,
     mappings: [{base: '0x00000000', size: '0x00002000'}]}
  - {name: t1, clock_domain: main, protocol: axi4, data_width: 64, id_width: 4, len_width: 8,
     attributes: amba, max_outstanding: 4,
     mappings: [{base: '0x00000000', size: '0x00001000'},
                {base: '0x00001000', size: '0x00001000'}]}
address_stripes:
  - {name: str0, base: '0x00010000', size: '0x00002000', stripe_bytes: 64,
     members: [{target: t0, local_address: '0x00004000'},
               {target: t1, local_address: '0x00004000'}]}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)",
               "m0", "t0", true, 0x00010000ULL, 0x40ULL, 0x00010000ULL, 0x3FULL);
  }

  SECTION("Narrow automatic default selects in-range stripe over high ordinary mapping") {
    check_miss(R"(schema_version: 10
name: u_auto_stripe_hi
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m0, clock_domain: main, protocol: axi4_lite, data_width: 32, address_width: 16}
  - {name: m1, clock_domain: main, protocol: axi4_lite, data_width: 32}
  - {name: m_obs, clock_domain: main, protocol: apb4, data_width: 32}
  - {name: m_apb, clock_domain: main, protocol: apb4, data_width: 32}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8,
     attributes: amba,
     mappings: [{base: '0x00010000', size: '0x00001000', local_address: '0x00002000'}]}
  - {name: t1, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8,
     attributes: amba}
  - {name: t_obs, clock_domain: main, protocol: apb4, data_width: 32, attributes: amba,
     mappings: [{base: '0x00020000', size: '0x00001000'}]}
address_stripes:
  - {name: s0, base: '0x00000000', size: '0x00002000', stripe_bytes: 256,
     members: [{target: t0}, {target: t1}]}
error_logging:
  registers: {name: csr, base: '0x00040000', size: '0x00001000', clock_domain: main}
  logs: [{name: l0, watch: [t_obs], loggers: [{offset: '0x0'}]}]
connectivity:
  m0: [t0, t1]
  m1: [t0, t1]
  m_obs: [t_obs]
  m_apb: [csr]
output: {backend: verilog, language: verilog_2001}
)",
               "m0", "t0", true, 0x00000000ULL, 0x100ULL, 0x00000000ULL, 0xFFULL);
  }

  SECTION("Single multi-flow target with stripe steers into its stripe under error logging") {
    check_miss(R"(schema_version: 10
name: u_single_mf_stripe
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m0, clock_domain: main, protocol: axi4_lite, data_width: 32}
  - {name: m_obs, clock_domain: main, protocol: apb4, data_width: 32}
  - {name: m_apb, clock_domain: main, protocol: apb4, data_width: 32}
targets:
  - {name: a_obs, clock_domain: main, protocol: apb4, data_width: 32, attributes: amba,
     mappings: [{base: '0x00020000', size: '0x00001000'}]}
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 5, len_width: 8,
     attributes: amba, flows: 2}
address_stripes:
  - {name: s0, base: '0x00004000', size: '0x00002000', stripe_bytes: 256,
     members: [{target: t0, flow: 0, local_address: '0x0'},
               {target: t0, flow: 1, local_address: '0x1000'}]}
error_logging:
  registers: {name: csr, base: '0x00040000', size: '0x00001000', clock_domain: main}
  logs: [{name: l0, watch: [a_obs], loggers: [{offset: '0x0'}]}]
connectivity:
  m0: [t0]
  m_obs: [a_obs]
  m_apb: [csr]
output: {backend: verilog, language: verilog_2001}
)",
               "m0", "t0", true, 0x00004000ULL, 0x100ULL, 0x00004000ULL, 0xFFULL);
  }

  SECTION("Dual stripes on same target pick smallest stripe_bytes window consistently") {
    check_miss(R"(schema_version: 10
name: u_dual_stripes
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m0, clock_domain: main, protocol: axi4_lite, data_width: 32, default_target: t1}
  - {name: m_obs, clock_domain: main, protocol: apb4, data_width: 32}
  - {name: m_apb, clock_domain: main, protocol: apb4, data_width: 32}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8,
     attributes: amba}
  - {name: t1, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8,
     attributes: amba}
  - {name: t_obs, clock_domain: main, protocol: apb4, data_width: 32, attributes: amba,
     mappings: [{base: '0x00030000', size: '0x00001000'}]}
address_stripes:
  - {name: s_big, base: '0x00000000', size: '0x00002000', stripe_bytes: 512,
     members: [{target: t0, local_address: '0x0'}, {target: t1, local_address: '0x0'}]}
  - {name: s_small, base: '0x00008000', size: '0x00002000', stripe_bytes: 128,
     members: [{target: t0, local_address: '0x4000'}, {target: t1, local_address: '0x4000'}]}
error_logging:
  registers: {name: csr, base: '0x00040000', size: '0x00001000', clock_domain: main}
  logs: [{name: l0, watch: [t_obs], loggers: [{offset: '0x0'}]}]
connectivity:
  m0: [t0, t1]
  m_obs: [t_obs]
  m_apb: [csr]
output: {backend: verilog, language: verilog_2001}
)",
               "m0", "t1", true, 0x00008080ULL, 0x80ULL, 0x00008080ULL, 0x7FULL);
  }

  SECTION("Partially shadowed named default steers into its unshadowed half under error logging") {
    check_miss(R"(schema_version: 10
name: u_partial_shadow_def
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m0, clock_domain: main, protocol: apb4, data_width: 32, default_target: t0}
  - {name: m_obs, clock_domain: main, protocol: apb4, data_width: 32}
  - {name: m_apb, clock_domain: main, protocol: apb4, data_width: 32}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8,
     attributes: amba, mappings: [{base: '0x00000000', size: '0x00002000'}]}
  - {name: t1, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8,
     attributes: amba, mappings: [{base: '0x00000000', size: '0x00001000'}]}
  - {name: t_obs, clock_domain: main, protocol: apb4, data_width: 32, attributes: amba,
     mappings: [{base: '0x00030000', size: '0x00001000'}]}
error_logging:
  registers: {name: csr, base: '0x00040000', size: '0x00001000', clock_domain: main}
  logs: [{name: l0, watch: [t_obs], loggers: [{offset: '0x0'}]}]
connectivity:
  m0: [t0, t1]
  m_obs: [t_obs]
  m_apb: [csr]
output: {backend: verilog, language: verilog_2001}
)",
               "m0", "t0", false, 0x00001000ULL, 0x1000ULL, 0x00001000ULL, 0xFFFULL);
  }

  SECTION("Non-striped multi-mapping error logging steers to winning smallest block") {
    check_miss(R"(schema_version: 10
name: u_errlog_multimap
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8,
     max_outstanding: 2}
  - {name: m_apb, clock_domain: main, protocol: apb4, data_width: 32}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8,
     attributes: amba, max_outstanding: 2,
     mappings: [{base: '0x00000000', size: '0x00002000', local_address: '0x00000000'},
                {base: '0x00004000', size: '0x00001000', local_address: '0x00002000'}]}
  - {name: t1, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8,
     attributes: amba, max_outstanding: 2,
     mappings: [{base: '0x00008000', size: '0x00008000'}]}
error_logging:
  registers: {name: csr, base: '0x00020000', size: '0x00001000', clock_domain: main}
  logs: [{name: l0, watch: [t0], loggers: [{offset: '0x0'}]}]
connectivity:
  m0: [t0, t1]
  m_apb: [csr]
output: {backend: verilog, language: verilog_2001}
)",
               "m0", "t0", false, 0x00000000ULL, 0x2000ULL, 0x00004000ULL, 0xFFFULL);
  }

  SECTION("Error-log full address applies only when source reaches one target flow") {
    check_miss(R"(schema_version: 10
name: u_errlog_two_targets
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8,
     max_outstanding: 2}
  - {name: m_apb, clock_domain: main, protocol: apb4, data_width: 32}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8,
     attributes: amba, max_outstanding: 2,
     mappings: [{base: '0x00000000', size: '0x00001000'}]}
  - {name: t1, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8,
     attributes: amba, max_outstanding: 2,
     mappings: [{base: '0x00008000', size: '0x00008000'}]}
error_logging:
  registers: {name: csr, base: '0x00020000', size: '0x00001000', clock_domain: main}
  logs: [{name: l0, watch: [t0], loggers: [{offset: '0x0'}]}]
connectivity:
  m0: [t0, t1]
  m_apb: [csr]
output: {backend: verilog, language: verilog_2001}
)",
               "m0", "t0", false, 0x00000000ULL, 0x1000ULL, 0x00000000ULL, 0xFFFULL);
    check_miss(R"(schema_version: 10
name: u_errlog_one_dest
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8,
     max_outstanding: 2}
  - {name: m_apb, clock_domain: main, protocol: apb4, data_width: 32}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8,
     attributes: amba, max_outstanding: 2,
     mappings: [{base: '0x00000000', size: '0x00001000'}]}
error_logging:
  registers: {name: csr, base: '0x00020000', size: '0x00001000', clock_domain: main}
  logs: [{name: l0, watch: [t0], loggers: [{offset: '0x0'}]}]
connectivity:
  m0: [t0]
  m_apb: [csr]
output: {backend: verilog, language: verilog_2001}
)",
               "m0", "t0", false, 0x00000000ULL, 0x1000ULL, 0ULL, ~std::uint64_t{0});
  }

  SECTION("Narrow named default skips ordinary mapping shadowed below limit for live stripe") {
    check_miss(R"(schema_version: 10
name: u_narrow_named_partial
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m0, clock_domain: main, protocol: axi4_lite, data_width: 32, address_width: 16,
     default_target: t0}
  - {name: m1, clock_domain: main, protocol: axi4_lite, data_width: 32}
  - {name: m2, clock_domain: main, protocol: axi4_lite, data_width: 32}
  - {name: m_obs, clock_domain: main, protocol: apb4, data_width: 32}
  - {name: m_apb, clock_domain: main, protocol: apb4, data_width: 32}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8,
     attributes: amba, max_outstanding: 2,
     mappings: [{base: '0x00008000', size: '0x00010000', local_address: '0x00004000'}]}
  - {name: t1, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8,
     attributes: amba, max_outstanding: 2, timeout: {cycles: 16, on_expiry: report},
     mappings: [{base: '0x00008000', size: '0x00004000'},
                {base: '0x0000c000', size: '0x00004000'}]}
  - {name: t2, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8,
     attributes: amba, max_outstanding: 2, timeout: {cycles: 16, on_expiry: report}}
  - {name: t_obs, clock_domain: main, protocol: apb4, data_width: 32, attributes: amba,
     mappings: [{base: '0x00020000', size: '0x00001000'}]}
address_stripes:
  - {name: s0, base: '0x00000000', size: '0x00002000', stripe_bytes: 256,
     members: [{target: t0, local_address: '0x0'}, {target: t2, local_address: '0x0'}]}
error_logging:
  registers: {name: csr, base: '0x00040000', size: '0x00001000', clock_domain: main}
  logs: [{name: l0, watch: [t_obs], loggers: [{offset: '0x0'}]}]
connectivity:
  m0: [t0, t1, t2]
  m1: [t0, t1, t2]
  m2: [t0, t1, t2]
  m_obs: [t_obs]
  m_apb: [csr]
output: {backend: verilog, language: verilog_2001}
)",
               "m0", "t0", true, 0x00000000ULL, 0x100ULL, 0x00000000ULL, 0xFFULL);
  }

  SECTION("Narrow automatic default skips ordinary mapping shadowed below limit for live stripe") {
    check_miss(R"(schema_version: 10
name: u_narrow_auto_partial
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: m0, clock_domain: main, protocol: axi4, data_width: 32, address_width: 16, id_width: 2,
     len_width: 8, max_outstanding: 4}
  - {name: m1, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8,
     max_outstanding: 4}
  - {name: m2, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8,
     max_outstanding: 4}
  - {name: m_apb, clock_domain: main, protocol: apb4, data_width: 32}
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 5, len_width: 8,
     attributes: amba, flows: 2, max_outstanding: 2,
     mappings: [{base: '0x00008000', size: '0x00010000', flow: 0},
                {base: '0x00008000', size: '0x00004000', flow: 1},
                {base: '0x0000c000', size: '0x00004000', flow: 1}]}
  - {name: t2, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8,
     attributes: amba, max_outstanding: 2}
  - {name: t3, clock_domain: main, protocol: axi4, data_width: 32, id_width: 4, len_width: 8,
     attributes: amba, max_outstanding: 2}
address_stripes:
  - {name: s0, base: '0x00000000', size: '0x00002000', stripe_bytes: 256,
     members: [{target: t2}, {target: t3}]}
error_logging:
  registers: {name: csr, base: '0x00040000', size: '0x00001000', clock_domain: main}
  logs: [{name: l0, watch: [t2, t3], loggers: [{offset: '0x0'}]}]
connectivity:
  m0: [{target: t0, target_path: 0}, t2, t3]
  m1: [{target: t0, target_path: 1}, t2, t3]
  m2: [{target: t0, target_path: 0}]
  m_apb: [csr]
output: {backend: verilog, language: verilog_2001}
)",
               "m0", "t2", true, 0x00000000ULL, 0x100ULL, 0x00000000ULL, 0xFFULL);
  }
}
