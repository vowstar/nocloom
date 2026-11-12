#include "core/dependency_graph.hpp"
#include "core/exchange_composition.hpp"
#include "core/network_plan.hpp"
#include "core/network_plan_profiles.hpp"
#include "core/register_bank.hpp"
#include "nocloom/config.hpp"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <sstream>

using namespace nocloom;
using namespace nocloom::detail;

namespace {
Definition definition(const std::string &extra_initiators = "",
                      const std::string &log_bank_options = "") {
  const auto text =
      "schema_version: 10\nname: s\naddress_width: 32\nreset_ports: [{name: reset_n}]\n"
      "test_ports: [{name: test}]\nclock_domains: [{name: main, clock_port: clk, reset_port: "
      "reset_n, test_port: test}]\ninitiators:\n"
      "  - {name: cfg, clock_domain: main, protocol: apb4, data_width: 32}\n"
      "  - {name: data, clock_domain: main, protocol: apb4, data_width: 32}\n" +
      extra_initiators +
      "targets:\n  - {name: ram, clock_domain: main, protocol: apb4, data_width: 32, attributes: "
      "amba, mappings: [{base: '0x0', size: '0x1000'}]}\n"
      "  - {name: log_csr, clock_domain: main, protocol: apb4, data_width: 32, attributes: amba, " +
      log_bank_options + "mappings: [{base: '0x100000', size: '0x100000'}]}\n" +
      "output: {backend: verilog, language: verilog_2001}\n";
  auto parsed = config::parse(text);
  REQUIRE(parsed);
  return parsed.value().definition;
}
InternalNetwork logger() {
  InternalNetwork internal;
  internal.log_bank_targets["log_csr"] =
      error_logger_bank("logger", ErrorRecordShape{3, 32, 0, 0, 2, 0});
  return internal;
}
std::string rejection(const Result<NetworkPlan> &plan) {
  REQUIRE_FALSE(plan);
  return plan.diagnostics().front().message;
}
} // namespace

TEST_CASE("A log bank target takes the numbers an APB4 target of its shape takes", "[log-bank]") {
  const auto d = definition();
  const auto plain = build_network_plan(d);
  const auto served = build_network_plan(d, logger());
  REQUIRE(plain);
  REQUIRE(served);
  CHECK(plain.value().route_index.target_ids == served.value().route_index.target_ids);
  // log_csr, then ram by name, each of one flow; the data and configuration sources number apart.
  const auto &ids = served.value().route_index.target_ids;
  CHECK(ids.targets.at("log_csr") == 0);
  CHECK(ids.targets.at("ram") == 1);
  CHECK(served.value().target("log_csr").log_bank.has_value());
  CHECK_FALSE(plain.value().target("log_csr").log_bank.has_value());
}

TEST_CASE("A log bank outlet carries its target mapping", "[log-bank]") {
  auto d = definition();
  const auto local = GENERATE(0, 0x1000);
  d.targets.back().mappings.front().local_address = local;
  SECTION("an unobstructed mapping") {}
  SECTION("a smaller target covers the first page") {
    d.targets.front().mappings = {{0x100000, 0x1000}};
  }
  SECTION("smaller targets split the mapping") {
    d.targets.front().mappings = {{0x100000, 0x1000}, {0x108000, 0x1000}};
  }
  auto internal = logger();
  const auto plan = build_network_plan(d, internal);
  REQUIRE(plan);
  const auto &p = plan.value();
  const auto index = p.target_index("log_csr");
  const auto profile = log_bank_outlet_profile(p, index);
  CHECK(profile.mapping == d.targets.back().mappings.front());
  CHECK(profile.key == 0);
  CHECK(lower_log_bank_outlet(profile));
  // A key past the five bits of a header, or a bank past its 16 words, is no outlet.
  auto wide = profile;
  wide.key = 1U << register_key_bits;
  CHECK_FALSE(lower_log_bank_outlet(wide));
  wide = profile;
  wide.bank_bits = register_index_bits + 3;
  CHECK_FALSE(lower_log_bank_outlet(wide));
  // The window of 1 MiB has 20 offset bits; larger windows fit within transport_address_bits.
  CHECK(profile.window_bits == 20);
  wide = profile;
  wide.window_bits = 22;
  CHECK(lower_log_bank_outlet(wide));
  wide.window_bits = wide.transport_address_bits + 1;
  CHECK_FALSE(lower_log_bank_outlet(wide));
}

TEST_CASE("A register window retains every bank address bit", "[log-bank]") {
  auto d = definition();
  const auto size = GENERATE(0x3000U, 0x5000U, 0x8000U);
  const auto local = GENERATE(0U, 0x1000U);
  d.targets.back().mappings = {{size * 257ULL, size, local}};
  d.targets.back().log_registers = true;
  d.error_logging.logs = {
      {"errors", {"ram"}, std::nullopt, false, {{.offset = local}, {.offset = size - 64}}}};
  const auto plan = build_network_plan(d);
  REQUIRE(plan);
  const auto profile = log_bank_outlet_profile(plan.value(), plan.value().target_index("log_csr"));
  CHECK(profile.window_bits == (size == 0x3000 ? 14 : 15));
  CHECK(profile.places.back().base == size - 64);
  // The two loggers of the one log: each bank's key is its place in the chain, on branch 0.
  REQUIRE(profile.places.size() == 2);
  for (unsigned place = 0; place < 2; ++place) {
    CHECK(profile.places[place].key == place);
    CHECK(profile.places[place].branch == 0);
  }
  CHECK(profile.bank_bits == error_log_bank_address_bits);
  CHECK(lower_log_bank_outlet(profile));
}

TEST_CASE("A log bank target serves one packet from APB4 sources", "[log-bank]") {
  auto cases = logger();
  SECTION("an unknown name") {
    InternalNetwork other;
    other.log_bank_targets["nothing"] = cases.log_bank_targets.at("log_csr");
    CHECK(rejection(build_network_plan(definition(), other)) == "No such target");
  }
  SECTION("an AXI source reaching it") {
    const auto extra = "  - {name: cpu, clock_domain: main, protocol: axi4, data_width: 32, "
                       "id_width: 2, len_width: 8}\n";
    CHECK(rejection(build_network_plan(definition(extra), cases)) ==
          "Only 32-bit APB4 sources reach a window");
  }
  SECTION("an AXI4-Lite source reaching it") {
    const auto extra =
        "  - {name: lite, clock_domain: main, protocol: axi4_lite, data_width: 32}\n";
    CHECK(rejection(build_network_plan(definition(extra), cases)) ==
          "Only 32-bit APB4 sources reach a window");
  }
  SECTION("a target with options") {
    CHECK(rejection(build_network_plan(definition("", "access: read_only, "), cases)) ==
          "A window has one packet, one flow and no options");
  }
  SECTION("two log bank targets") {
    cases.log_bank_targets["ram"] = cases.log_bank_targets.at("log_csr");
    CHECK(rejection(build_network_plan(definition(), cases)) == "Expected one window of registers");
  }
  SECTION("a bank larger than the window") {
    auto d = definition();
    d.targets.back().mappings = {{0x100000, 0x20}};
    CHECK(rejection(build_network_plan(d, cases)).starts_with("A window holds its banks"));
    // The 64 bytes of a bank are a window.
    d.targets.back().mappings = {{0x100000, 0x40}};
    CHECK(build_network_plan(d, cases));
  }
}

TEST_CASE("APB sources need no direction field in transaction identities", "[log-bank]") {
  auto d = definition();
  d.targets.front().protocol = Protocol::Axi4;
  d.targets.front().len_width = 8;
  d.targets.front().id_width = 4;
  d.targets.front().max_outstanding = 4;
  for (const auto &window :
       {nocloom::AddressMapping{0x10000000, 0x10000000}, nocloom::AddressMapping{0x0, 0x1000}}) {
    d.targets.front().mappings = {window};
    d.targets.back().mappings = {{0x100000, 0x100000}};
    const auto plan = build_network_plan(d, logger());
    REQUIRE(plan);
    CHECK(plan.value().route_index.target_ids.direction_bits == 0);
  }
}

TEST_CASE("A log bank target is one head with the bank as its environment", "[log-bank]") {
  const auto plan = build_network_plan(definition(), logger());
  REQUIRE(plan);
  auto graph = plan.value().dependency;
  const auto bank = std::ranges::find_if(graph.nodes, [](const DependencyNode &n) {
    return n.kind == "env.bank_done" && n.key == "log_csr";
  });
  REQUIRE(bank != graph.nodes.end());
  const auto index = static_cast<std::uint32_t>(bank - graph.nodes.begin());
  CHECK(std::ranges::none_of(graph.edges, [&](const DependencyEdge &e) { return e.to == index; }));
  CHECK(std::ranges::any_of(graph.edges, [&](const DependencyEdge &e) {
    return e.from == index && graph.nodes[e.to].kind == "target.head";
  }));
  CHECK(std::ranges::none_of(graph.nodes, [](const DependencyNode &n) {
    return (n.kind == "env.target_request" || n.kind == "env.target_response") &&
           n.key == "log_csr";
  }));
  CHECK(plan.value().dependency_report.findings.empty());
  CHECK(plan.value().dependency_report.cycle_sets == 0);
}

TEST_CASE("A network with a log bank target lowers and passes its composition checks",
          "[log-bank]") {
  const auto plan = build_network_plan(definition(), logger());
  REQUIRE(plan);
  const auto hardware = lower_axi4_exchange_composition(plan.value());
  REQUIRE(hardware);
  CHECK(verify_axi4_exchange_composition(hardware.value()));
  CHECK(std::ranges::none_of(hardware.value().ir.ports, [](const Port &port) {
    return port.name.starts_with("nl_t_log_csr_");
  }));
}
