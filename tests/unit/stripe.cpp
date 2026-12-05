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
