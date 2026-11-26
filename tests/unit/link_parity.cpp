#include "core/link_parity.hpp"
#include "../public_artifacts.hpp"
#include "core/exchange_composition.hpp"
#include "core/network_plan_profiles.hpp"
#include "core/width_adapter.hpp"
#include <catch2/catch_test_macros.hpp>
#include <nocloom/config.hpp>
#include <nocloom/generation.hpp>
using namespace nocloom;
namespace {
// One source and one target over a two-switch graph; the internal links carry mode.
Definition parity_profile(LinkPipeline mode, LinkParity parity = {true, true}) {
  Definition d;
  d.name = "parity_public";
  d.connectivity = Connectivity{.all = true};
  d.reset_ports = {{"reset_n"}};
  d.test_ports = {{"test"}};
  d.clock_domains = {{"main", "clk_main", "reset_n", "test"}};
  if (parity.enabled())
    d.clock_domains[0].parity_error_port = "parity_main";
  d.transport = TransportOptions{};
  d.transport->link_parity = parity;
  d.initiators = {{"s", "main"}};
  d.targets = {{"t", "main", {{0, 4096}}}};
  d.initiators[0].protocol = Protocol::Axi4;
  d.initiators[0].data_width = 64;
  d.targets[0].protocol = Protocol::Axi4;
  d.targets[0].attributes = TargetAttributes::amba();
  d.targets[0].data_width = 32;
  d.topology = ExchangeTopology{
      {{{"a"}, {"b"}}, {{"a", "b", std::nullopt, mode}}, {{"s", "a"}}, {{"t", "b"}}},
      {{{"a"}, {"b"}}, {{"b", "a", std::nullopt, mode}}, {{"t", "b"}}, {{"s", "a"}}}};
  return d;
}
detail::ExchangeHardware lowered(const Definition &d) {
  REQUIRE(validate(d));
  auto plan = detail::build_network_plan(d);
  REQUIRE(plan);
  auto result = detail::lower_axi4_exchange_composition(plan.value());
  REQUIRE(result);
  return result.value();
}
unsigned keeps(const detail::HardwareIR &ir) {
  return static_cast<unsigned>(std::ranges::count(ir.values, detail::Op::Keep, &detail::Value::op));
}
bool codes(const Result<Plan> &result, const std::string &code, const std::string &field) {
  return !result && std::ranges::any_of(result.diagnostics(), [&](const Diagnostic &d) {
    return d.code == code && d.field == field;
  });
}
} // namespace
TEST_CASE("Every fragment field is the header or one payload lane", "[link-parity]") {
  using namespace detail;
  for (const bool response : {false, true})
    for (unsigned word : {4U, 8U, 16U, 32U, 64U}) {
      BurstProfile burst;
      burst.data_user_bits_per_byte = 2;
      std::vector<unsigned> lane_fields(word / parity_lane_bytes);
      unsigned header = 0;
      for (const auto &[name, width] : fragment_fields(response, word, 1, burst))
        if (const auto lane = payload_lane(name))
          ++lane_fields.at(*lane);
        else
          header += width;
      CHECK(header > 0);
      // Data and data user bits, and byte enables on requests.
      for (const auto count : lane_fields)
        CHECK(count == (response ? 2U : 3U));
      const auto fields = link_parity_fields({true, true}, word, false);
      REQUIRE(fields.size() == 2);
      CHECK(fields[0] == std::pair<std::string, unsigned>{"header_parity", 1});
      CHECK(fields[1] == std::pair<std::string, unsigned>{"payload_parity", word / 4});
      CHECK(link_parity_fields({true, false}, word, false).size() == 1);
      CHECK(link_parity_fields({false, true}, word, false).front().first == "payload_parity");
      CHECK(link_parity_fields({}, word, false).empty());
      // A link with decode miss answers adds the count bit to a protected header.
      const auto counted = link_parity_fields({true, true}, word, true);
      REQUIRE(counted.size() == 3);
      CHECK(counted[1] == std::pair<std::string, unsigned>{"count_parity", 1});
      CHECK(link_parity_fields({true, false}, word, true).size() == 2);
      CHECK(link_parity_fields({false, true}, word, true).size() == 1);
      CHECK(link_parity_fields({}, word, true).empty());
    }
  CHECK_FALSE(detail::payload_lane("data"));
  CHECK_FALSE(detail::payload_lane("best"));
  CHECK(detail::payload_lane("data_user12") == 12U);
}
TEST_CASE("Link parity checks every link end and adapter input", "[link-parity]") {
  using namespace detail;
  const auto off = lowered(parity_profile({PipeSlice::Full}, {}));
  CHECK(off.parity_checks.empty());
  CHECK(keeps(off.ir) == 0);
  CHECK(std::ranges::none_of(off.bindings,
                             [](const auto &b) { return b.first.starts_with("parity/"); }));
  CHECK(
      std::ranges::none_of(off.ir.ports, [](const Port &p) { return p.signal == "parity_error"; }));

  const auto on = lowered(parity_profile({PipeSlice::Full}));
  std::map<std::string, unsigned> ends, adapters;
  for (const auto &check : on.parity_checks) {
    ++(check.adapter ? adapters : ends)[check.link];
    CHECK(check.domain == "main");
    CHECK(on.bindings.contains(check.id + ".blocked"));
    CHECK(on.bindings.contains(check.id + ".header_event"));
    CHECK(on.bindings.contains(check.id + ".payload_event"));
  }
  // Every link has one end checker; the 64-bit source and the 32-bit target links adapt.
  CHECK(ends.size() == on.plan.links.size());
  CHECK(std::ranges::all_of(ends, [](const auto &e) { return e.second == 1; }));
  CHECK_FALSE(adapters.empty());
  // A full pipe registers every path: the switch link launches without keep cells, a stage-free
  // attachment through them.
  for (const auto &check : on.parity_checks)
    if (check.link == "req/req_node0>req_node1" || check.link == "rsp/rsp_node1>rsp_node0")
      CHECK_FALSE(check.kept);
    else if (!check.adapter)
      CHECK(check.kept);
  CHECK(keeps(on.ir) > 0);
  const auto port = std::ranges::find(on.ir.ports, std::string("parity_main"), &Port::name);
  REQUIRE(port != on.ir.ports.end());
  CHECK((!port->input && port->width == 1 && port->endpoint == "parity:main"));

  // A backward pipe leaves a direct path: that link launches through keep cells too.
  const auto backward = lowered(parity_profile({PipeSlice::Backward}));
  for (const auto &check : backward.parity_checks)
    if (check.link == "req/req_node0>req_node1")
      CHECK(check.kept);
  // A bypass port can open a forward slot.
  const auto bypassed = lowered(parity_profile({PipeSlice::Forward, "bypass"}));
  for (const auto &check : bypassed.parity_checks)
    if (check.link == "req/req_node0>req_node1")
      CHECK(check.kept);
}
TEST_CASE("Link pipes and the map hold the parity bits", "[link-parity]") {
  const auto x = public_artifacts(parity_profile({PipeSlice::Full}));
  for (const auto &r : x.map["network"]["resources"])
    if (r["role"] == "link_pipeline") {
      const auto name = r["name"].get<std::string>();
      CHECK(x.storage_bits(name, "payload") == 2 * r["payload_bits"].get<unsigned>());
    }
  const auto &parity = x.map["network"]["link_parity"];
  CHECK(parity["header"] == true);
  CHECK(parity["payload"] == true);
  CHECK(parity["domains"].size() == 1);
  CHECK(parity["domains"][0]["port"] == "parity_main");
  CHECK(x.map["definition"]["parity_error_port"] == "parity_main");
  CHECK(x.map["definition"]["transport"]["link_parity"]["payload"] == true);
  const auto plain = public_artifacts(parity_profile({PipeSlice::Full}, {}));
  CHECK_FALSE(plain.map["network"].contains("link_parity"));
  CHECK_FALSE(plain.map["definition"]["transport"].contains("link_parity"));
  // Payload parity alone carries one bit per lane and no header bit.
  const auto lanes = public_artifacts(parity_profile({PipeSlice::Full}, {false, true}));
  const auto header = public_artifacts(parity_profile({PipeSlice::Full}, {true, false}));
  for (const auto &r : plain.map["network"]["resources"])
    if (r["role"] == "link_pipeline") {
      const auto name = r["name"].get<std::string>();
      const auto bits = r["payload_bits"].get<unsigned>();
      const auto at = [&](const PublicArtifacts &a) {
        const auto &rows = a.map["network"]["resources"];
        const auto row =
            std::ranges::find_if(rows, [&](const auto &s) { return s["name"] == name; });
        return row == rows.end() ? 0U : (*row)["payload_bits"].get<unsigned>();
      };
      // The internal links carry 4-byte words: one lane. A protected header adds the count bit
      // of decode miss answers on the response link.
      CHECK(at(lanes) == bits + 1);
      CHECK(at(header) == bits + (name.starts_with("pipeline/rsp/") ? 2 : 1));
    }
}
TEST_CASE("Link parity names one error port per domain with link ends", "[link-parity]") {
  auto d = parity_profile({});
  d.clock_domains[0].parity_error_port.reset();
  CHECK(codes(make_plan(d), "NCL_LINK_PARITY", "clock_domains[0].parity_error_port"));
  d = parity_profile({}, {});
  d.clock_domains[0].parity_error_port = "parity_main";
  CHECK(codes(make_plan(d), "NCL_LINK_PARITY", "clock_domains[0].parity_error_port"));
  d = parity_profile({});
  d.clock_domains.push_back({"spare", "clk_spare", "reset_n", "test"});
  d.clock_domains[1].parity_error_port = "parity_spare";
  d.topology->request.nodes[0].clock_domain = d.topology->request.nodes[1].clock_domain = "main";
  d.topology->response.nodes[0].clock_domain = d.topology->response.nodes[1].clock_domain = "main";
  CHECK(codes(make_plan(d), "NCL_LINK_PARITY", "clock_domains[1].parity_error_port"));
  d = parity_profile({});
  d.clock_domains[0].parity_error_port = "clk_main";
  CHECK(codes(make_plan(d), "NCL_NAME_COLLISION", "clock_domains[0].parity_error_port"));
  d.clock_domains[0].parity_error_port = "9bad";
  CHECK_FALSE(make_plan(d));
}
TEST_CASE("YAML link parity fields", "[link-parity]") {
  const std::string base = R"(schema_version: 10
name: p
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk, reset_port: reset_n, test_port: test, PORT}]
initiators: [{name: s, clock_domain: main, protocol: axi4, data_width: 32}]
targets: [{name: t, clock_domain: main, protocol: axi4, data_width: 32, attributes: amba,
           mappings: [{base: "0x0", size: "0x1000"}]}]
connectivity: all
transport: {PARITY}
output: {backend: verilog, language: verilog_2001}
)";
  const auto text = [&](const std::string &port, const std::string &parity) {
    auto s = base;
    s.replace(s.find("PORT"), 4, port);
    s.replace(s.find("PARITY"), 6, parity);
    return s;
  };
  const auto parsed =
      config::parse(text("parity_error_port: perr", "link_parity: {header: true, payload: false}"));
  REQUIRE(parsed);
  CHECK(parsed.value().definition.transport->link_parity == LinkParity{true, false});
  CHECK(parsed.value().definition.clock_domains[0].parity_error_port == "perr");
  const auto has = [](const auto &result, const std::string &code) {
    return !result && std::ranges::any_of(result.diagnostics(),
                                          [&](const Diagnostic &d) { return d.code == code; });
  };
  CHECK(has(config::parse(text("gated: true", "link_parity: {header: 1}")), "NCL_SCHEMA_TYPE"));
  CHECK(has(config::parse(text("gated: true", "link_parity: {lanes: true}")),
            "NCL_SCHEMA_UNKNOWN_FIELD"));
  CHECK(has(config::parse(text("parity_error_port: 3", "max_outstanding: 1")), "NCL_SCHEMA_TYPE"));
}

TEST_CASE("Parity boundary files cannot claim a network name", "[link-parity]") {
  for (const auto *name : {"parity_keep", "Parity_Keep"}) {
    for (const bool enabled : {false, true}) {
      auto d = parity_profile({PipeSlice::None}, {enabled, enabled});
      d.name = name;
      REQUIRE(validate(d));
      const auto artifacts = generate(d);
      REQUIRE(artifacts);
      const auto &files = artifacts.value();
      const auto top = "nocloom_" + d.name + ".v";
      REQUIRE(std::ranges::find(files, top, &Artifact::path) != files.end());
      const auto cell = std::ranges::find(files, "_nocloom_parity_keep.v", &Artifact::path);
      CHECK((cell != files.end()) == enabled);
    }
  }
}
