#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <fstream>
#include <nocloom/config.hpp>
#include <nocloom/traffic.hpp>
#include <sstream>
#include <tuple>

using namespace nocloom;
namespace {
TrafficMatrix matrix(const std::string &text) {
  auto parsed = config::parse_traffic(text, "test.traffic.yaml");
  if (!parsed)
    FAIL(parsed.diagnostics().front().field + ": " + parsed.diagnostics().front().message);
  return parsed.value().matrix;
}
// The first diagnostic of a text that must not parse, as "code field".
std::string rejected(const std::string &text) {
  const auto parsed = config::parse_traffic(text, "test.traffic.yaml");
  REQUIRE_FALSE(parsed);
  REQUIRE(parsed.diagnostics().front().location);
  return parsed.diagnostics().front().code + " " + parsed.diagnostics().front().field;
}
const std::string one_flow = "traffic_version: 1\nflows:\n  - {name: f, initiator: cpu, "
                             "direction: read, bytes: 64, alignment: 64, addresses: [{base: 0x0, "
                             "size: 0x1000}], rate: ";
} // namespace

TEST_CASE("fractions print exactly and as nine digits", "[traffic]") {
  CHECK(fraction_text({6, 8}) == "3/4");
  CHECK(fraction_text({12, 1}) == "12");
  CHECK(decimal_text({0, 1}) == "0");
  CHECK(decimal_text({3, 4}) == "0.75");
  CHECK(decimal_text({1, 3}) == "0.333333333");
  CHECK(decimal_text({2, 3}) == "0.666666667");
  CHECK(decimal_text({1, 300}) == "0.00333333333");
  CHECK(decimal_text({9999999995ULL, 10000000000ULL}) == "1");
  CHECK(decimal_text({99999999950ULL, 1000000000000ULL}) == "0.1");
  CHECK(decimal_text({12345678949ULL, 10}) == "1234567890");
  CHECK(decimal_text({1234567895, 1}) == "1234567900");
  CHECK(decimal_text({2000000000000ULL, 1}) == "2000000000000");
  const RationalWord wide = ~RationalWord{0};
  CHECK(decimal_text({wide, wide - 1}) == "1");
  CHECK(decimal_text({wide - 1, wide}) == "1");
  CHECK(decimal_text({wide, 1}) == "340282367000000000000000000000000000000");
}

TEST_CASE("the traffic parser reads every field", "[traffic]") {
  const auto m = matrix(R"(traffic_version: 1
flows:
  - name: cpu_reads
    initiator: cpu
    route_class: 0
    ids: {first: 0, last: 3}
    direction: read
    address_space: virtual
    rate: 2.5 GB/s
    bytes: 64
    alignment: 64
    burst: incr
    beat_bytes: 8
    exclusive: false
    addresses:
      - {base: 0x8000_0000, size: 0x4000_0000, weight: 3}
      - {base: 3221225472, size: '0x10000000'}
targets:
  - {name: ddr0, occupancy_ns: 120, responses: contiguous}
  - {name: ddr1, occupancy_ns: 7/2}
clocks:
  - {clock_domain: main, period_ps: 1000}
cuts:
  - {name: left, graph: response, nodes: [a, b]}
caches:
  - {name: llc, front: llc_in, back: llc_out, read_hit: 0.75, fill_bytes: 64, write: through,
     miss_occupancy_ns: 150}
)");
  REQUIRE(m.flows.size() == 1);
  const auto &f = m.flows.front();
  CHECK(f.name == "cpu_reads");
  CHECK(f.direction == TrafficDirection::Read);
  CHECK(f.address_space == TrafficAddressSpace::Virtual);
  CHECK(f.rate == Rational{2500000000ULL, 1});
  CHECK(f.rate_unit == TrafficRateUnit::Bytes);
  CHECK(f.route_class == 0U);
  CHECK(f.ids == TrafficIds{0, 3});
  CHECK(f.beat_bytes == 8U);
  CHECK(f.addresses == std::vector<TrafficRange>{{0x80000000ULL, 0x40000000ULL, 3},
                                                 {0xc0000000ULL, 0x10000000, 1}});
  CHECK(m.targets.at(0).responses == TrafficResponses::Contiguous);
  CHECK(m.targets.at(1).responses == TrafficResponses::Gaps);
  CHECK(m.targets.at(1).occupancy_ns == Rational{7, 2});
  CHECK(m.clocks == std::vector<TrafficClock>{{"main", 1000}});
  CHECK(m.cuts.front().graph == LinkGraph::Response);
  CHECK(m.cuts.front().nodes == std::vector<std::string>{"a", "b"});
  CHECK(m.caches.front().read_hit == Rational{3, 4});
  CHECK(m.caches.front().write_through);
  CHECK(m.caches.front().miss_occupancy_ns == Rational{150, 1});
}

TEST_CASE("a rate needs a byte or transaction unit", "[traffic]") {
  const std::pair<const char *, Rational> transactions[] = {{"7 /s", {7, 1}},
                                                            {"7k/s", {7000, 1}},
                                                            {"0.5 M/s", {500000, 1}},
                                                            {"400 M/s", {400000000, 1}},
                                                            {"2 G/s", {2000000000, 1}}};
  for (const auto &[text, rate] : transactions) {
    const auto f = matrix(one_flow + text + "}\n").flows.front();
    CHECK(f.rate == rate);
    CHECK(f.rate_unit == TrafficRateUnit::Transactions);
  }
  const std::pair<const char *, Rational> bytes[] = {{"8 B/s", {8, 1}},
                                                     {"8 kB/s", {8000, 1}},
                                                     {"8 MB/s", {8000000, 1}},
                                                     {"8 GB/s", {8000000000ULL, 1}},
                                                     {"2 TB/s", {2000000000000ULL, 1}}};
  for (const auto &[text, rate] : bytes) {
    const auto f = matrix(one_flow + text + "}\n").flows.front();
    CHECK(f.rate == rate);
    CHECK(f.rate_unit == TrafficRateUnit::Bytes);
  }
  // Bits are never taken as bytes.
  for (const char *text : {"400", "8 b/s", "8 Gb/s", "8 Gbps", "8 Mbps", "8 MiB/s", "8 /h"})
    CHECK(rejected(one_flow + text + "}\n") == "NCL_TRAFFIC_UNIT flows[0].rate");
  CHECK(rejected(one_flow + "1.2.3 M/s}\n") == "NCL_SCHEMA_TYPE flows[0].rate");
  CHECK(rejected(one_flow + "1" + std::string(40, '0') + " G/s}\n") ==
        "NCL_TRAFFIC_RANGE flows[0].rate");
}

TEST_CASE("the traffic parser rejects a wrong form", "[traffic]") {
  const std::string flows = one_flow + "1 /s}\n";
  CHECK(rejected("flows: []\n") == "NCL_SCHEMA_MISSING_FIELD traffic_version");
  CHECK(rejected("traffic_version: 2\nflows: []\n") == "NCL_SCHEMA_VERSION traffic_version");
  CHECK(rejected(flows + "extra: 1\n") == "NCL_SCHEMA_UNKNOWN_FIELD extra");
  CHECK(rejected("traffic_version: 1\nflows:\n  - {name: f}\n") ==
        "NCL_SCHEMA_MISSING_FIELD flows[0].initiator");
  CHECK(rejected(flows + "targets:\n  - {name: t, responses: late}\n") ==
        "NCL_SCHEMA_TYPE targets[0].responses");
  CHECK(rejected(flows + "targets:\n  - {name: t, occupancy_ns: -1}\n") ==
        "NCL_SCHEMA_TYPE targets[0].occupancy_ns");
  CHECK(rejected(flows + "clocks:\n  - {clock_domain: main, period_ps: 1e3}\n") ==
        "NCL_SCHEMA_TYPE clocks[0].period_ps");
  CHECK(rejected(flows + "cuts:\n  - {name: c, graph: both, nodes: [a]}\n") ==
        "NCL_SCHEMA_TYPE cuts[0].graph");
  // A rate has no sign, and an underscore stands only between two digits.
  CHECK(rejected(one_flow + "-100 M/s}\n") == "NCL_TRAFFIC_RANGE flows[0].rate");
  const auto base = [](const char *text) {
    return "traffic_version: 1\nflows:\n  - {name: f, initiator: cpu, direction: read, bytes: "
           "64, alignment: 64, rate: 1 /s, addresses: [{base: " +
           std::string(text) + ", size: 0x1000}]}\n";
  };
  for (const char *text : {"0_x40", "_64", "64_", "0x_40", "6__4", "0x40_"})
    CHECK(rejected(base(text)) == "NCL_SCHEMA_TYPE flows[0].addresses[0].base");
  CHECK(matrix(base("6_4")).flows.front().addresses.front().base == 64);
  CHECK(matrix(base("0x4_0")).flows.front().addresses.front().base == 64);
  // A hit ratio alone gives no back bytes.
  CHECK(rejected(flows + "caches:\n  - {name: c, front: a, back: b, read_hit: 3/4}\n") ==
        "NCL_TRAFFIC_CACHE caches[0].fill_bytes");
  CHECK(rejected(flows + "caches:\n  - {name: c, front: a, back: b, read_hit: 3/0, "
                         "fill_bytes: 64}\n") == "NCL_SCHEMA_TYPE caches[0].read_hit");
}

TEST_CASE("a traffic file is one bounded YAML document", "[traffic]") {
  const std::string empty = "traffic_version: 1\nflows: []\n";
  CHECK(matrix(empty).flows.empty());
  for (const auto &[input, code] : std::vector<std::pair<std::string, std::string>>{
           {empty + "---\n" + empty, "NCL_SCHEMA_YAML_FEATURE "},
           {empty + "flows: []\n", "NCL_SCHEMA_DUPLICATE_KEY flows"},
           {"traffic_version: &version 1\nflows: []\n", "NCL_SCHEMA_YAML_FEATURE "},
           {"traffic_version: !!int 1\nflows: []\n", "NCL_SCHEMA_YAML_FEATURE "},
           {"traffic_version: null\nflows: []\n", "NCL_SCHEMA_TYPE "},
           {empty + "<<: {}\n", "NCL_SCHEMA_YAML_FEATURE "},
           {"traffic_version: 1\nflows: {}\n", "NCL_SCHEMA_TYPE flows"},
           {"traffic_version: 1\nflows: [\n", "NCL_SCHEMA_SYNTAX "},
           {std::string(config::max_depth + 1, '[') + std::string(config::max_depth + 1, ']'),
            "NCL_RESOURCE_LIMIT "},
       }) {
    CAPTURE(input);
    CHECK(rejected(input) == code);
  }
  const auto too_large = config::parse_traffic(std::string(config::max_input_bytes + 1, ' '));
  REQUIRE_FALSE(too_large);
  CHECK(too_large.diagnostics().front().code == "NCL_RESOURCE_LIMIT");
}

namespace {
std::string file_text(const std::string &name) {
  std::ifstream input(std::string(NOCLOOM_SOURCE_DIR) + "/examples/" + name);
  REQUIRE(input);
  std::stringstream text;
  text << input.rdbuf();
  return text.str();
}
Result<LoadReport> loads(const std::string &definition, const std::string &traffic) {
  auto parsed = config::parse(definition, "test.yaml");
  if (!parsed)
    FAIL(parsed.diagnostics().front().field + ": " + parsed.diagnostics().front().message);
  auto plan = make_plan(parsed.value().definition);
  if (!plan)
    FAIL(plan.diagnostics().front().field + ": " + plan.diagnostics().front().message);
  return link_loads(plan.value(), matrix(traffic));
}
LoadReport report_of(const std::string &definition, const std::string &traffic) {
  auto report = loads(definition, traffic);
  if (!report)
    FAIL(report.diagnostics().front().field + ": " + report.diagnostics().front().message);
  return report.value();
}
LoadReport example(const std::string &name) {
  return report_of(file_text("link_loads/" + name + ".yaml"),
                   file_text("link_loads/" + name + ".traffic.yaml"));
}
// The first diagnostic of a matrix that the plan must reject, as "code field".
std::string refused(const std::string &definition, const std::string &traffic) {
  const auto report = loads(definition, traffic);
  REQUIRE_FALSE(report);
  return report.diagnostics().front().code + " " + report.diagnostics().front().field;
}
const PositionLoad &position(const LoadReport &report, const std::string &link,
                             const std::string &side, unsigned index) {
  const auto row = std::ranges::find(report.links, link, &LinkLoad::link);
  REQUIRE(row != report.links.end());
  const auto at = std::ranges::find_if(
      row->positions, [&](const PositionLoad &p) { return p.side == side && p.index == index; });
  REQUIRE(at != row->positions.end());
  return *at;
}
std::string text(const LoadValue &v) {
  if (v.status == LoadStatus::Unknown)
    return "unknown";
  const auto low = v.low ? fraction_text(*v.low) : "-",
             high = v.high ? fraction_text(*v.high) : "-";
  return v.status == LoadStatus::Exact ? low : low + ".." + high;
}
std::string replaced(std::string source, const std::string &from, const std::string &to) {
  const auto at = source.find(from);
  REQUIRE(at != std::string::npos);
  return source.replace(at, from.size(), to);
}
std::string single() { return file_text("link_loads/single.yaml"); }
std::string single_traffic() { return file_text("link_loads/single.traffic.yaml"); }
// One flow of the single example with one field changed.
std::string flow_with(const std::string &extra) {
  return "traffic_version: 1\nflows:\n  - {name: f, initiator: cpu, direction: read, rate: 1 "
         "M/s, bytes: 64, alignment: 64, addresses: [{base: 0x0, size: 0x1000}]" +
         extra + "}\n";
}
} // namespace

// 100 M/s reads and 50 M/s writes of 64 bytes on 8-byte words at 1 GHz. A read is one request
// transfer and eight response transfers. A write is eight request transfers and one response.
TEST_CASE("a single link carries requests and responses", "[traffic]") {
  const auto report = example("single");
  for (const char *link : {"req/cpu>req_node0", "req/req_node0>req_node1", "req/req_node1>mem"})
    for (const char *side : {"sender", "receiver"}) {
      const auto &p = position(report, link, side, 0);
      CHECK(text(p.transfers) == "500000000");
      CHECK(text(p.read_transfers) == "100000000");
      CHECK(text(p.write_transfers) == "400000000");
      CHECK(text(p.useful_bytes) == "3200000000");
      CHECK(text(p.wasted_bytes) == "800000000");
      CHECK(text(p.capacity) == "1000000000");
      CHECK(text(p.byte_capacity) == "8000000000");
      CHECK(text(p.load) == "1/2");
    }
  // Response traffic is counted: a report without it has load 0 here.
  for (const char *link : {"rsp/mem>rsp_node0", "rsp/rsp_node0>rsp_node1", "rsp/rsp_node1>cpu"}) {
    const auto &p = position(report, link, "sender", 0);
    CHECK(text(p.transfers) == "850000000");
    CHECK(text(p.read_transfers) == "800000000");
    CHECK(text(p.write_transfers) == "50000000");
    CHECK(text(p.useful_bytes) == "6400000000");
    CHECK(text(p.load) == "17/20");
  }
  CHECK(report.peak_link == "rsp/mem>rsp_node0");
  CHECK(text(report.peak_load) == "17/20");
  const auto &p = position(report, "req/req_node0>req_node1", "sender", 0);
  REQUIRE(p.contributors.size() == 2);
  CHECK(p.contributors[0].name == "cpu_writes");
  CHECK(p.contributors[1].name == "cpu_reads");
  // Entries by Little's law: 150 M/s bursts held for 20 ns and six pipe cycles of 1 ns.
  CHECK(text(report.initiators.at(0).entries) == "39/10..-");
  CHECK(text(report.targets.at(0).entries) == "3");
  CHECK(report.targets.at(0).limit == 1);
  CHECK(text(report.targets.at(0).byte_limit) == "3200000000");
  CHECK(report.targets.at(0).response_storage.status == LoadStatus::Unknown);
}

TEST_CASE("untranslated flow load follows the planned translation window", "[traffic]") {
  const std::string base = R"(schema_version: 10
name: mmu_load
address_width: 40
reset_ports: [{name: reset_n}]
clock_domains: [{name: main, clock_port: clk, reset_port: reset_n}]
clock_gating: false
initiators:
  - {name: dma, clock_domain: main, protocol: axi5, data_width: 64, id_width: 4,
     len_width: 8, max_outstanding: 4, translation_target: smmu_a,
     axi5: {untranslated: v1}}
targets:
  - {name: smmu_a, clock_domain: main, protocol: axi5, data_width: 64,
     id_width: 6, len_width: 8, max_outstanding: 4, attributes: amba,
     mappings: [{base: '0x0', size: '0x10000'}], axi5: {untranslated: v4}}
  - {name: smmu_b, clock_domain: main, protocol: axi5, data_width: 64,
     id_width: 6, len_width: 8, max_outstanding: 4, attributes: amba,
     mappings: [{base: '0x10000', size: '0x10000'}], axi5: {untranslated: v4}}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";
  const auto traffic = [](const std::string &address, const std::string &extra) {
    return "traffic_version: 1\nflows:\n  - {name: translated, initiator: dma, direction: read, "
           "rate: 1 M/s, bytes: 64, alignment: 64, addresses: [{base: " +
           address + ", size: 0x1000}]" + extra + "}\n";
  };
  const auto requests = [](const LoadReport &report, const std::string &target) {
    const auto row = std::ranges::find_if(report.links, [&](const LinkLoad &link) {
      return link.link.starts_with("req/") && link.link.ends_with(">" + target);
    });
    REQUIRE(row != report.links.end());
    return text(row->positions.front().transfers);
  };
  for (const std::string version : {"v1", "v2", "v3", "v4"}) {
    CAPTURE(version);
    const auto definition = replaced(base, "untranslated: v1", "untranslated: " + version);
    const bool fixed = version == "v1" || version == "v2";
    for (const std::string address : {"0x10000", "0x1000020000"}) {
      CAPTURE(address);
      const auto translated =
          report_of(definition, traffic(address, fixed ? "" : ", address_space: virtual"));
      CHECK(requests(translated, "smmu_a") == "1000000");
      CHECK(requests(translated, "smmu_b") == "0");
    }
    if (fixed) {
      CHECK(refused(definition, traffic("0x10000", ", address_space: physical")) ==
            "NCL_TRAFFIC_UNSUPPORTED flows[0].address_space");
      const auto mapped = replaced(definition, " translation_target: smmu_a,", "");
      CHECK(requests(report_of(mapped, traffic("0x10000", "")), "smmu_b") == "1000000");
    } else {
      CHECK(requests(report_of(definition, traffic("0x10000", "")), "smmu_b") == "1000000");
      CHECK(requests(report_of(definition, traffic("0x10000", ", address_space: physical")),
                     "smmu_b") == "1000000");
      CHECK(refused(definition, traffic("0x1000020000", ", address_space: physical")) ==
            "NCL_TRAFFIC_ADDRESS flows[0].addresses[0]");
    }
  }
  CHECK(refused(single(), flow_with(", address_space: virtual")) ==
        "NCL_TRAFFIC_UNSUPPORTED flows[0].address_space");
}

TEST_CASE("physical traffic fits both the initiator and network address widths", "[traffic]") {
  const std::string definition = R"(schema_version: 10
name: mixed_address_widths
address_width: 40
reset_ports: [{name: reset_n}]
clock_domains: [{name: main, clock_port: clk, reset_port: reset_n}]
clock_gating: false
initiators:
  - {name: dma, clock_domain: main, protocol: axi4, data_width: 64, address_width: 36, id_width: 2}
  - {name: cpu, clock_domain: main, protocol: axi4, data_width: 64, address_width: 40, id_width: 2}
targets:
  - {name: mem, clock_domain: main, protocol: axi4, data_width: 64, id_width: 3, attributes: amba,
     mappings: [{base: '0xffffff000', size: '0x2000'}]}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";
  const std::string traffic = R"(traffic_version: 1
flows:
  - {name: dma_read, initiator: dma, direction: read, address_space: physical,
     rate: 1 M/s, bytes: 64, alignment: 64, addresses: [{base: 0xfffffffc0, size: 0x40}]}
  - {name: cpu_read, initiator: cpu, direction: read,
     rate: 2 M/s, bytes: 64, alignment: 64, addresses: [{base: 0x1000000000, size: 0x40}]}
)";
  const auto report = report_of(definition, traffic);
  REQUIRE(report.flows.size() == 2);
  CHECK(report.flows[0].name == "cpu_read");
  CHECK(text(report.flows[0].packets) == "2000000");
  CHECK(report.flows[1].name == "dma_read");
  CHECK(text(report.flows[1].packets) == "1000000");
  for (const std::string range :
       {"base: 0x1000000000, size: 0x40", "base: 0xfffffffc0, size: 0x80"}) {
    CAPTURE(range);
    CHECK(refused(definition, replaced(traffic, "base: 0xfffffffc0, size: 0x40", range)) ==
          "NCL_TRAFFIC_ADDRESS flows[0].addresses[0]");
  }
  CHECK(refused(definition, replaced(traffic, "base: 0x1000000000", "base: 0x10000000000")) ==
        "NCL_TRAFFIC_ADDRESS flows[1].addresses[0]");
}

// A period that no input gives is unknown: never zero and never infinite.
TEST_CASE("an unknown clock period gives an unknown capacity", "[traffic]") {
  const auto report =
      report_of(single(), replaced(single_traffic(),
                                   "clocks:\n  - {clock_domain: main, period_ps: 1000}\n", ""));
  const auto &p = position(report, "req/req_node0>req_node1", "sender", 0);
  CHECK(text(p.transfers) == "500000000");
  CHECK(p.capacity.status == LoadStatus::Unknown);
  CHECK_FALSE(p.capacity.low);
  CHECK(p.load.status == LoadStatus::Unknown);
  CHECK(report.peak_link.empty());
  CHECK(report.peak_load.status == LoadStatus::Unknown);
  CHECK(report.initiators.at(0).entries.status == LoadStatus::Unknown);
  const auto json = link_loads_json(report);
  CHECK(json.find("\"value\": null") != std::string::npos);
}

// Two initiators send 600 M transfers each into one link of 1 G transfers per second.
TEST_CASE("two sources overload a shared link", "[traffic]") {
  const auto report = example("shared");
  CHECK(text(position(report, "req/cpu0>req_node0", "sender", 0).load) == "3/5");
  CHECK(text(position(report, "req/cpu1>req_node0", "sender", 0).load) == "3/5");
  CHECK(text(position(report, "req/req_node0>req_node1", "sender", 0).load) == "6/5");
  CHECK(report.peak_link == "req/req_node0>req_node1");
  const auto output =
      std::ranges::find(report.outputs, "req/req_node0>req_node1", &OutputLoad::link);
  REQUIRE(output != report.outputs.end());
  CHECK(output->node == "a");
  CHECK(output->shared);
  REQUIRE(output->inputs.size() == 2);
  CHECK(output->inputs[0].name == "req/cpu0>req_node0");
  CHECK(text(output->inputs[0].transfers) == "600000000");
  CHECK(text(output->inputs[1].transfers) == "600000000");
  const auto exit = std::ranges::find(report.outputs, "req/req_node1>mem", &OutputLoad::link);
  CHECK_FALSE(exit->shared);
  // The cut around switch a: both flows must leave it over the one link.
  auto traffic = file_text("link_loads/shared.traffic.yaml");
  traffic += "cuts:\n  - {name: left, graph: request, nodes: [a]}\n";
  const auto cut = report_of(file_text("link_loads/shared.yaml"), traffic).cuts.at(0);
  CHECK(cut.links == std::vector<std::string>{"req/req_node0>req_node1"});
  CHECK(cut.word_bytes == 8);
  CHECK(text(cut.demand) == "1200000000");
  CHECK(text(cut.routed) == "1200000000");
  CHECK(text(cut.capacity) == "1000000000");
  CHECK(text(cut.load) == "6/5");
}

// Responses of 400 M transfers per second cross from the 625 MHz domain to the 1 GHz domain.
TEST_CASE("unequal clocks limit a crossing", "[traffic]") {
  const auto report = example("clocks");
  CHECK(text(position(report, "rsp/rsp_node0>rsp_node1", "sender", 0).capacity) == "625000000");
  CHECK(text(position(report, "rsp/rsp_node0>rsp_node1", "sender", 0).load) == "16/25");
  CHECK(text(position(report, "rsp/rsp_node0>rsp_node1", "receiver", 0).load) == "2/5");
  const auto link = std::ranges::find(report.links, "rsp/rsp_node0>rsp_node1", &LinkLoad::link);
  REQUIRE(link->crossing);
  CHECK(link->crossing->kind == "async");
  CHECK(text(link->crossing->capacity) == "-..625000000");
  CHECK(text(link->load) == "16/25..-");
  CHECK(link->peak == "crossing");
  // The matrix can give another period: 2000 ps on the slow side halves the capacity there.
  const auto slower = report_of(file_text("link_loads/clocks.yaml"),
                                file_text("link_loads/clocks.traffic.yaml") +
                                    "clocks:\n  - {clock_domain: slow, period_ps: "
                                    "2000}\n");
  CHECK(text(position(slower, "rsp/rsp_node0>rsp_node1", "sender", 0).load) == "4/5");
  // A shallow FIFO still uses the slower clock for its upper capacity bound.
  const auto shallow = report_of(
      replaced(file_text("link_loads/clocks.yaml"), "initiators:",
               "clock_crossings:\n  - {from_domain: slow, to_domain: main, depth: 2}\ninitiators:"),
      file_text("link_loads/clocks.traffic.yaml"));
  const auto narrow = std::ranges::find(shallow.links, "rsp/rsp_node0>rsp_node1", &LinkLoad::link);
  REQUIRE(narrow->crossing);
  CHECK(narrow->crossing->depth == 2);
  CHECK(text(narrow->crossing->capacity) == "-..625000000");
  CHECK(text(narrow->crossing->load) == "16/25..-");
  CHECK(narrow->peak == "crossing");
}

// A half-rate pipe at the receiving switch takes one transfer in two cycles.
TEST_CASE("a half-rate pipe halves the capacity of its position", "[traffic]") {
  const auto report = example("half");
  const auto &sender = position(report, "req/req_node0>req_node1", "sender", 0);
  const auto &receiver = position(report, "req/req_node0>req_node1", "receiver", 0);
  CHECK_FALSE(sender.half_rate);
  CHECK(receiver.half_rate);
  CHECK(text(sender.load) == "2/5");
  CHECK(text(receiver.capacity) == "500000000");
  CHECK(text(receiver.load) == "4/5");
  CHECK(report.peak_link == "req/req_node0>req_node1");
}

TEST_CASE("a cut uses the upper capacity bound to test for overload", "[traffic]") {
  const auto half =
      replaced(file_text("link_loads/half.yaml"), "{from: a, to: b, pipeline: {slice: half}}",
               "{from: a, to: b, pipeline: {slice: half, bypass_port: bypass}}");
  auto traffic = replaced(file_text("link_loads/half.traffic.yaml"), "50 M/s", "96 M/s");
  traffic += "cuts:\n  - {name: left, graph: request, nodes: [a]}\n";
  const auto bypass = report_of(half, traffic);
  const auto &receiver = position(bypass, "req/req_node0>req_node1", "receiver", 0);
  CHECK(text(receiver.load) == "96/125..192/125");
  CHECK(text(bypass.cuts.at(0).capacity) == "500000000..1000000000");
  CHECK(text(bypass.cuts.at(0).load) == "96/125..192/125");

  auto clocks = replaced(file_text("link_loads/clocks.yaml"), "period_ps: 1600", "period_ps: 1000");
  clocks = replaced(clocks, "initiators:",
                    "clock_crossings:\n  - {from_domain: slow, to_domain: main, depth: 2}\n"
                    "initiators:");
  traffic = replaced(file_text("link_loads/clocks.traffic.yaml"), "50 M/s", "45 M/s");
  traffic += "cuts:\n  - {name: left, graph: response, nodes: [x]}\n";
  const auto shallow = report_of(clocks, traffic);
  CHECK(text(shallow.cuts.at(0).capacity) == "-..1000000000");
  CHECK(text(shallow.cuts.at(0).load) == "9/25..-");
}

// Unaligned 64-byte bursts on 8, 16 and 32-byte words: a wider word takes fewer transfers, and
// read data that can have gaps is bounded where a link gathers target words.
TEST_CASE("wider words carry a burst in fewer transfers", "[traffic]") {
  const auto traffic = file_text("link_loads/wide.traffic.yaml");
  const auto gaps = report_of(file_text("link_loads/wide.yaml"), traffic);
  const auto exact = report_of(file_text("link_loads/wide.yaml"),
                               replaced(traffic, "responses: gaps", "responses: contiguous"));
  // 505 start offsets. On 32-byte words 64 bytes take 2 transfers from 127 of them and 3 from
  // the others: 50 M/s times (127 * 2 + 378 * 3) / 505, and 100 M/s read requests.
  const auto &request = position(exact, "req/req_node0>req_node1", "receiver", 2);
  CHECK(request.word_bytes == 32);
  CHECK(text(request.write_transfers) == "13880000000/101");
  CHECK(text(request.read_transfers) == "100000000");
  const auto &response = position(exact, "rsp/rsp_node0>rsp_node1", "receiver", 1);
  CHECK(text(response.read_transfers) == "27760000000/101");
  CHECK(response.transfers.status == LoadStatus::Exact);
  const auto &bounded = position(gaps, "rsp/rsp_node0>rsp_node1", "receiver", 1);
  CHECK(bounded.transfers.status == LoadStatus::Bounded);
  CHECK(text(bounded.read_transfers) == "27760000000/101..800000000");
  CHECK(text(bounded.load) == "3281/10100..17/20");
  // The target word itself is exact with gaps too.
  CHECK(position(gaps, "rsp/mem>rsp_node0", "sender", 0).transfers.status == LoadStatus::Exact);
}

TEST_CASE("separate paths keep reads and writes on their own links", "[traffic]") {
  const auto report =
      report_of(replaced(single(), "connectivity: all", "connectivity: all\nread_write: separate"),
                single_traffic());
  const auto &writes = position(report, "wreq/wreq_node0>wreq_node1", "sender", 0);
  const auto &reads = position(report, "rreq/rreq_node0>rreq_node1", "sender", 0);
  CHECK(text(writes.transfers) == "400000000");
  CHECK(text(writes.read_transfers) == "0");
  CHECK(text(reads.transfers) == "100000000");
  CHECK(text(reads.write_transfers) == "0");
  CHECK(text(position(report, "rrsp/rrsp_node0>rrsp_node1", "sender", 0).transfers) == "800000000");
  CHECK(text(position(report, "wrsp/wrsp_node0>wrsp_node1", "sender", 0).transfers) == "50000000");
  CHECK(std::ranges::find(report.links, "rreq/rreq_node0>rreq_node1", &LinkLoad::link)->carries ==
        "reads");
  CHECK(report.peak_link == "rrsp/mem>rrsp_node0");
  // Mixed paths: one link with separate paths in a shared network.
  const auto mixed = report_of(replaced(single(), "{from: a, to: b, pipeline",
                                        "{from: a, to: b, read_write: separate, pipeline"),
                               single_traffic());
  CHECK(text(position(mixed, "req/req_node0>req_node1", "sender", 0).transfers) == "400000000");
  CHECK(text(position(mixed, "req/req_node0>req_node1/read", "sender", 0).transfers) ==
        "100000000");
  CHECK(text(position(mixed, "req/req_node1>mem", "sender", 0).transfers) == "500000000");
}

// A 128-bit target answers a 32-bit initiator with one transfer for each initiator beat. No link
// gathers these beats. Requests gather into the target word as on any link.
TEST_CASE("a wider target answers each initiator beat alone", "[traffic]") {
  const auto definition =
      replaced(replaced(single(), "name: cpu, clock_domain: main, protocol: axi4, data_width: 64",
                        "name: cpu, clock_domain: main, protocol: axi4, data_width: 32"),
               "name: mem, clock_domain: main, protocol: axi4, data_width: 64",
               "name: mem, clock_domain: main, protocol: axi4, data_width: 128");
  const auto report =
      report_of(definition, flow_with("") + "targets:\n  - {name: mem, responses: contiguous}\n");
  const auto &target_word = position(report, "rsp/mem>rsp_node0", "sender", 0);
  CHECK(target_word.word_bytes == 16);
  CHECK(text(target_word.transfers) == "16000000");
  CHECK(text(position(report, "rsp/rsp_node1>cpu", "receiver", 0).transfers) == "16000000");
  const auto writes =
      report_of(definition, replaced(flow_with(""), "direction: read", "direction: write"));
  const auto &row = *std::ranges::find(writes.links, "req/req_node1>mem", &LinkLoad::link);
  CHECK(row.positions.back().word_bytes == 16);
  CHECK(text(row.positions.back().transfers) == "4000000");
  CHECK(text(row.positions.front().transfers) == "16000000");
}

// A target with a 4-bit length takes packets of 16 words, 128 bytes. A 256-byte burst is two
// packets: two read requests, or two write responses.
TEST_CASE("a burst above the packet limit is cut into packets", "[traffic]") {
  const auto definition = replaced(single(), "data_width: 64, len_width: 8, mappings",
                                   "data_width: 64, len_width: 4, mappings");
  const auto traffic =
      replaced(replaced(flow_with(""), "bytes: 64", "bytes: 256"), "alignment: 64", "alignment: 8");
  const auto reads = report_of(definition, traffic);
  CHECK(text(reads.flows.at(0).transactions) == "1000000");
  CHECK(text(reads.flows.at(0).packets) == "2000000");
  CHECK(text(position(reads, "req/req_node0>req_node1", "sender", 0).transfers) == "2000000");
  CHECK(text(position(reads, "rsp/rsp_node0>rsp_node1", "sender", 0).transfers) == "32000000");
  const auto writes =
      report_of(definition, replaced(traffic, "direction: read", "direction: write"));
  CHECK(text(position(writes, "req/req_node0>req_node1", "sender", 0).transfers) == "32000000");
  CHECK(text(position(writes, "rsp/rsp_node0>rsp_node1", "sender", 0).transfers) == "2000000");
}

// Route classes by AXI ID and target flows: each pair of them has its own route. Of initiator i0,
// IDs 0 and 2 take class 0 and IDs 1 and 3 take class 1. To flow 0 of t1, class 0 passes the
// link from qc to qb and class 1 passes the link from qb to qc.
TEST_CASE("a flow splits over the route classes of its IDs", "[traffic]") {
  const auto definition = file_text("explicit_routes_target_paths.yaml");
  const auto flow = [](const std::string &extra, const char *base = "0x2000") {
    return "traffic_version: 1\nflows:\n  - {name: f, initiator: i0, direction: write, rate: 100 "
           "M/s, bytes: 4, alignment: 4, addresses: [{base: " +
           std::string(base) + ", size: 0x1000}]" + extra + "}\n";
  };
  const auto loads_of = [&](const std::string &traffic) {
    const auto report = report_of(definition, traffic);
    return text(position(report, "req/req_node2>req_node1", "sender", 0).transfers) + " " +
           text(position(report, "req/req_node1>req_node2", "sender", 0).transfers);
  };
  CHECK(loads_of(flow("")) == "50000000 50000000");
  CHECK(loads_of(flow(", ids: {first: 0, last: 0}")) == "100000000 0");
  CHECK(loads_of(flow(", ids: {first: 1, last: 3}")) == "100000000/3 200000000/3");
  CHECK(loads_of(flow(", route_class: 1")) == "0 100000000");
  // Flow 1 of t1 takes routes that pass neither link.
  CHECK(loads_of(flow("", "0x3000")) == "0 0");
  CHECK(refused(definition, flow(", route_class: 1, ids: {first: 0, last: 0}")) ==
        "NCL_TRAFFIC_NAME flows[0].route_class");
  // The APB target t0 is outside the supported traffic.
  CHECK(refused(definition, flow("", "0x0")) == "NCL_TRAFFIC_UNSUPPORTED flows[0].addresses[0]");
}

TEST_CASE("regular AXI5 traffic uses whole transaction alignment", "[traffic]") {
  const auto definition = replaced(
      file_text("link_loads/wide.yaml"),
      "protocol: axi4, data_width: 64, len_width: 8, id_width: 2",
      "protocol: axi5, data_width: 64, len_width: 8, id_width: 2, axi5: {regular_only: true}");
  const auto loose = replaced(flow_with(""), "alignment: 64", "alignment: 8");
  CHECK(refused(definition, replaced(loose, "bytes: 64", "bytes: 24")) ==
        "NCL_TRAFFIC_UNSUPPORTED flows[0].bytes");
  CHECK(refused(definition, replaced(loose, "bytes: 64", "bytes: 256")) ==
        "NCL_TRAFFIC_UNSUPPORTED flows[0].bytes");
  CHECK(refused(definition, replaced(loose, "base: 0x0, size: 0x1000", "base: 0x8, size: 0x40")) ==
        "NCL_TRAFFIC_ADDRESS flows[0].addresses[0]");
  const auto writes = replaced(loose, "direction: read", "direction: write");
  CHECK(report_of(definition, writes) ==
        report_of(definition, replaced(writes, "alignment: 8", "alignment: 64")));
  CHECK(report_of(definition, loose) == report_of(definition, flow_with("")));
  CHECK(text(report_of(definition, replaced(loose, "bytes: 64", "bytes: 128"))
                 .flows.front()
                 .transactions) == "1000000");
}

TEST_CASE("a matrix outside the supported traffic is rejected", "[traffic]") {
  const auto d = single();
  CHECK(refused(d, flow_with(", burst: wrap")) == "NCL_TRAFFIC_UNSUPPORTED flows[0].burst");
  CHECK(refused(d, flow_with(", burst: fixed")) == "NCL_TRAFFIC_UNSUPPORTED flows[0].burst");
  CHECK(refused(d, flow_with(", beat_bytes: 4")) == "NCL_TRAFFIC_UNSUPPORTED flows[0].beat_bytes");
  CHECK(refused(d, flow_with(", exclusive: true")) == "NCL_TRAFFIC_UNSUPPORTED flows[0].exclusive");
  CHECK(refused(d, replaced(flow_with(""), "bytes: 64", "bytes: 60")) ==
        "NCL_TRAFFIC_UNSUPPORTED flows[0].bytes");
  CHECK(refused(d, replaced(flow_with(""), "alignment: 64", "alignment: 4")) ==
        "NCL_TRAFFIC_UNSUPPORTED flows[0].alignment");
  CHECK(refused(d, replaced(flow_with(""), "alignment: 64", "alignment: 48")) ==
        "NCL_TRAFFIC_RANGE flows[0].alignment");
  CHECK(refused(d, replaced(flow_with(""), "bytes: 64", "bytes: 8192")) ==
        "NCL_TRAFFIC_RANGE flows[0].bytes");
  CHECK(refused(d, replaced(flow_with(""), "initiator: cpu", "initiator: gpu")) ==
        "NCL_TRAFFIC_NAME flows[0].initiator");
  CHECK(refused(d, flow_with(", route_class: 1")) == "NCL_TRAFFIC_NAME flows[0].route_class");
  CHECK(refused(d, flow_with(", ids: {first: 0, last: 4}")) == "NCL_TRAFFIC_RANGE flows[0].ids");
  CHECK(refused(d, replaced(flow_with(""), "size: 0x1000", "size: 0x20000")) ==
        "NCL_TRAFFIC_ADDRESS flows[0].addresses[0]");
  CHECK(refused(d, replaced(flow_with(""), "base: 0x0", "base: 0x20")) ==
        "NCL_TRAFFIC_ADDRESS flows[0].addresses[0]");
  CHECK(refused(d, flow_with("") + "targets:\n  - {name: ram}\n") ==
        "NCL_TRAFFIC_NAME targets[0].name");
  CHECK(refused(d, flow_with("") + "clocks:\n  - {clock_domain: side, period_ps: 1}\n") ==
        "NCL_TRAFFIC_NAME clocks[0].clock_domain");
  CHECK(refused(d, flow_with("") + "cuts:\n  - {name: c, graph: request, nodes: [x]}\n") ==
        "NCL_TRAFFIC_NAME cuts[0].nodes[0]");
  // Arithmetic beyond 128 bits.
  CHECK(refused(d,
                replaced(flow_with(""), "rate: 1 M/s", "rate: 0." + std::string(34, '0') + "1 /s") +
                    "clocks:\n  - {clock_domain: main, period_ps: 999999999999999999}\n")
            .starts_with("NCL_TRAFFIC_RANGE"));
  // Only full AXI endpoints without read side effects.
  CHECK(refused(replaced(d,
                         "{name: cpu, clock_domain: main, protocol: axi4, data_width: 64, "
                         "len_width: 8, id_width: 2}",
                         "{name: cpu, clock_domain: main, protocol: axi4_lite, data_width: 64}"),
                replaced(flow_with(""), "bytes: 64", "bytes: 8")) ==
        "NCL_TRAFFIC_UNSUPPORTED flows[0].initiator");
  CHECK(refused(replaced(d, "attributes: amba}", "attributes: amba, read_side_effects: true}"),
                flow_with("")) == "NCL_TRAFFIC_UNSUPPORTED flows[0].addresses[0]");
}

TEST_CASE("traffic declarations keep their numeric and naming bounds", "[traffic]") {
  const auto d = single();
  const auto f = flow_with(", beat_bytes: 8, exclusive: false, burst: incr, "
                           "ids: {first: 0, last: 3}, route_class: 0");
  const auto valid = replaced(f, "size: 0x1000", "size: 0x1000, weight: 4294967296");
  CHECK(text(report_of(d, valid).flows[0].transactions) == "1000000");
  for (const auto &[from, to, code] :
       std::vector<std::tuple<std::string, std::string, std::string>>{
           {"bytes: 64", "bytes: 0", "NCL_TRAFFIC_RANGE flows[0].bytes"},
           {"alignment: 64", "alignment: 8192", "NCL_TRAFFIC_RANGE flows[0].alignment"},
           {"weight: 4294967296", "weight: 4294967297",
            "NCL_TRAFFIC_RANGE flows[0].addresses[0].weight"},
           {"weight: 4294967296", "weight: 0", "NCL_TRAFFIC_RANGE flows[0].addresses[0].weight"},
           {"size: 0x1000", "size: 0", "NCL_TRAFFIC_ADDRESS flows[0].addresses[0]"},
           {"size: 0x1000", "size: 0x1008", "NCL_TRAFFIC_ADDRESS flows[0].addresses[0]"},
           {"first: 0, last: 3", "first: 3, last: 0", "NCL_TRAFFIC_RANGE flows[0].ids"},
       }) {
    CAPTURE(to);
    CHECK(refused(d, replaced(valid, from, to)) == code);
  }
  CHECK(refused(d, f + "clocks:\n  - {clock_domain: main, period_ps: 0}\n") ==
        "NCL_TRAFFIC_RANGE clocks[0].period_ps");
  CHECK(refused(d, f + "clocks:\n  - {clock_domain: main, period_ps: 1}\n"
                       "  - {clock_domain: main, period_ps: 2}\n") ==
        "NCL_TRAFFIC_NAME clocks[1].clock_domain");
  CHECK(refused(d, f + "targets:\n  - {name: mem}\n  - {name: mem}\n") ==
        "NCL_TRAFFIC_NAME targets[1].name");
  CHECK(refused(d, f + "cuts:\n  - {name: c, graph: request, nodes: []}\n") ==
        "NCL_TRAFFIC_NAME cuts[0].nodes");
  CHECK(refused(d, f + "cuts:\n  - {name: c, graph: request, nodes: [a, a]}\n") ==
        "NCL_TRAFFIC_NAME cuts[0].nodes[1]");
  CHECK(refused(d, f + "cuts:\n  - {name: c, graph: request, nodes: [a]}\n"
                       "  - {name: c, graph: response, nodes: [x]}\n") ==
        "NCL_TRAFFIC_NAME cuts[1].name");
  CHECK(refused(d, f + f.substr(f.find("  - "))) == "NCL_TRAFFIC_NAME flows[1].name");
  CHECK(refused(d, "traffic_version: 1\nflows:\n"
                   "  - {name: f, initiator: cpu, direction: read, rate: 1 /s, bytes: 8, "
                   "alignment: 8, addresses: []}\n") == "NCL_TRAFFIC_ADDRESS flows[0].addresses");
  CHECK(refused(d, replaced(f, "base: 0x0", "base: 0x10000")) ==
        "NCL_TRAFFIC_ADDRESS flows[0].addresses[0]");
}

TEST_CASE("the traffic model uses the endpoint and plan admission constraints", "[traffic]") {
  const auto d = single();
  const auto input = "name: cpu, clock_domain: main, protocol: axi4, data_width: 64, len_width: 8";
  const auto axi3 = replaced(
      d, input, "name: cpu, clock_domain: main, protocol: axi3, data_width: 64, len_width: 4");
  const auto f = flow_with("");
  CHECK(text(report_of(axi3, replaced(f, "bytes: 64", "bytes: 128")).flows[0].packets) ==
        "1000000");
  CHECK(refused(axi3, replaced(f, "bytes: 64", "bytes: 136")) ==
        "NCL_TRAFFIC_UNSUPPORTED flows[0].bytes");
  auto marked = file_text("axi4_qos_profiles.yaml");
  const auto s0 = replaced(f, "initiator: cpu", "initiator: s0");
  const auto s2 = replaced(f, "initiator: cpu", "initiator: s2");
  CHECK(refused(marked, s2) == "NCL_TRAFFIC_UNSUPPORTED flows");
  auto unmarked = replaced(
      marked, ",\n          marker: {under_level: 3, over_level: 0, threshold_percent: 50}", "");
  CHECK(text(report_of(unmarked, s2).flows[0].packets) == "1000000");
  CHECK(refused(unmarked, s0) == "NCL_TRAFFIC_UNSUPPORTED flows[0].initiator");
  const auto conditional = file_text("mode_remap.yaml");
  const auto remapped = replaced(f, "initiator: cpu", "initiator: a0");
  CHECK(refused(conditional, remapped) == "NCL_TRAFFIC_UNSUPPORTED flows[0].initiator");
}

// A 32-bit initiator writes 64 bytes to a 64-bit target over 8-byte links. When the target width
// differs from the network data width, the target merges narrow bursts, and a write is eight
// transfers. On a 64-bit network the request adapters send each 4-byte beat alone: 16 transfers.
TEST_CASE("write beats that the target does not merge travel alone", "[traffic]") {
  const auto definition =
      replaced(single(), "name: cpu, clock_domain: main, protocol: axi4, data_width: 64",
               "name: cpu, clock_domain: main, protocol: axi4, data_width: 32");
  const auto writes = replaced(replaced(flow_with(""), "direction: read", "direction: write"),
                               "alignment: 64", "alignment: 4");
  const auto merged = report_of(replaced(definition, "transport: {max_outstanding: 1}",
                                         "transport: {max_outstanding: 1, "
                                         "transport_word_bytes: 8}"),
                                writes);
  const auto alone = report_of(replaced(definition, "transport: {max_outstanding: 1}",
                                        "transport: {data_width: 64, max_outstanding: 1}"),
                               writes);
  for (const auto *report : {&merged, &alone})
    CHECK(position(*report, "req/req_node0>req_node1", "sender", 0).word_bytes == 8);
  CHECK(text(position(alone, "req/req_node0>req_node1", "sender", 0).transfers) == "16000000");
  CHECK(text(position(alone, "req/req_node1>mem", "receiver", 0).transfers) == "16000000");
  CHECK(text(position(alone, "req/cpu>req_node0", "sender", 0).transfers) == "16000000");
  CHECK(text(position(merged, "req/req_node0>req_node1", "sender", 0).transfers) ==
        "8576000000/1009");
  // Reads are one request transfer either way.
  const auto reads = report_of(replaced(definition, "transport: {max_outstanding: 1}",
                                        "transport: {data_width: 64, max_outstanding: 1}"),
                               flow_with(""));
  CHECK(text(position(reads, "req/req_node0>req_node1", "sender", 0).transfers) == "1000000");
}

// The load of a link lies between the largest lower bound and the largest upper bound of its
// places. On the last response link the first place is bounded, a later one exact at the same
// upper bound: the link load is exact there.
TEST_CASE("the load of a link joins the bounds of its places", "[traffic]") {
  const auto report = example("wide");
  const auto link = std::ranges::find(report.links, "rsp/rsp_node1>cpu", &LinkLoad::link);
  REQUIRE(link != report.links.end());
  CHECK(text(link->positions.front().load) == "3281/10100..17/20");
  CHECK(text(link->load) == "17/20");
  CHECK(link->peak == "sender/2");
  CHECK(text(report.peak_load) == "17/20");
  // A half pipe at the 32-byte place: its bounds pass the exact 8-byte places above and below.
  const auto half =
      report_of(replaced(file_text("link_loads/wide.yaml"),
                         "sender_pipeline: {slice: forward}, pipeline: "
                         "{slice: full}}",
                         "sender_pipeline: {slice: forward}, pipeline: {slice: half}}"),
                file_text("link_loads/wide.traffic.yaml"));
  const auto joined = std::ranges::find(half.links, "rsp/rsp_node0>rsp_node1", &LinkLoad::link);
  REQUIRE(joined != half.links.end());
  CHECK(text(joined->positions.back().load) == "3281/5050..17/10");
  CHECK(text(joined->load) == "17/20..17/10");
  CHECK(joined->peak == "receiver/1");
  CHECK(joined->peak_load == joined->positions.back().load);
  CHECK(half.peak_link == joined->link);
  CHECK(half.peak_link_load == joined->load);
  CHECK(half.peak_position == joined->peak);
  CHECK(half.peak_position_load == joined->peak_load);
}

// A target that reads blocks of two words ends a read packet that starts inside a block at the
// block top: 252 of the 505 start addresses give two packets. Writes are not cut.
TEST_CASE("a read block ends a read packet", "[traffic]") {
  const std::string automatic = R"(schema_version: 10
name: loads_blocks
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators: [{name: cpu, clock_domain: main, protocol: axi4, data_width: 64, len_width: 8, id_width: 2}]
targets:
  - {name: mem, clock_domain: main, protocol: axi4, data_width: 64, len_width: 8,
     mappings: [{base: '0x0', size: '0x10000'}], attributes: amba}
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";
  const auto blocks =
      replaced(automatic, "len_width: 8,\n", "len_width: 8, read_block_words: 2,\n");
  const auto traffic = replaced(flow_with(""), "alignment: 64", "alignment: 8");
  CHECK(text(report_of(blocks, traffic).flows.at(0).packets) == "151400000/101");
  CHECK(text(report_of(automatic, traffic).flows.at(0).packets) == "1000000");
  CHECK(text(report_of(blocks, replaced(traffic, "direction: read", "direction: write"))
                 .flows.at(0)
                 .packets) == "1000000");
}

// A packet limit of 64 bytes with a boundary every 32 bytes: a 32-byte read that starts inside a
// 32-byte block is two packets.
TEST_CASE("a packet boundary below the packet limit cuts a burst", "[traffic]") {
  const auto definition = replaced(single(), "transport: {max_outstanding: 1}",
                                   "transport:\n  max_outstanding: 1\n  packet_limits:\n    - "
                                   "{source: cpu, target: mem, max_bytes: 64, boundary_bytes: 32}");
  const auto traffic =
      replaced(replaced(flow_with(""), "bytes: 64", "bytes: 32"), "alignment: 64", "alignment: 8");
  CHECK(text(report_of(definition, traffic).flows.at(0).packets) == "890000000/509");
  CHECK(text(report_of(single(), traffic).flows.at(0).packets) == "1000000");
}

// Domains of one root at 1 GHz and 500 MHz with related crossings of two slots: without fast, two
// A matrix period of a divided domain moves its root and the crossing's capacity ceiling.
TEST_CASE("a related crossing uses the slower side for its capacity bound", "[traffic]") {
  const auto definition = replaced(
      file_text("link_loads/clocks.yaml"),
      "clock_domains:\n"
      "  - {name: main, clock_port: clk_main, reset_port: reset_n, test_port: test, period_ps: "
      "1000}\n"
      "  - {name: slow, clock_port: clk_slow, reset_port: reset_n, test_port: test, period_ps: "
      "1600}\n",
      "clock_roots: [{name: root, clock_port: clk, period_ps: 1000}]\n"
      "clock_domains:\n"
      "  - {name: main, clock_port: clk, clock_root: root, reset_port: reset_n, test_port: test,\n"
      "     period_ps: 1000}\n"
      "  - {name: slow, clock_port: clk, clock_root: root, ratio: 2, edge_parent: main,\n"
      "     reset_port: reset_n, test_port: test, period_ps: 2000}\n"
      "clock_crossings:\n"
      "  - {from_domain: main, to_domain: slow, kind: related, depth: 2}\n"
      "  - {from_domain: slow, to_domain: main, kind: related, depth: 2}\n");
  const auto traffic = file_text("link_loads/clocks.traffic.yaml");
  const auto crossing = [](const LoadReport &report) {
    const auto link = std::ranges::find(report.links, "rsp/rsp_node0>rsp_node1", &LinkLoad::link);
    REQUIRE(link->crossing);
    CHECK(link->crossing->kind == "related");
    return text(link->crossing->capacity);
  };
  CHECK(crossing(report_of(definition, traffic)) == "-..500000000");
  const auto faster =
      report_of(definition, traffic + "clocks:\n  - {clock_domain: main, period_ps: 500}\n");
  CHECK(crossing(faster) == "-..1000000000");
  CHECK(text(position(faster, "rsp/rsp_node0>rsp_node1", "sender", 0).capacity) == "1000000000");
  const auto divided_override =
      report_of(definition, traffic + "clocks:\n  - {clock_domain: slow, period_ps: 1000}\n");
  CHECK(crossing(divided_override) == crossing(faster));
  CHECK(refused(definition, traffic + "clocks:\n  - {clock_domain: main, period_ps: 500}\n"
                                      "  - {clock_domain: slow, period_ps: 2000}\n") ==
        "NCL_TRAFFIC_RANGE clocks[1].period_ps");
}

TEST_CASE("qualified traffic clocks keep the root and ancestor period bounds", "[traffic]") {
  auto definition = replaced(
      file_text("link_loads/clocks.yaml"),
      "clock_domains:\n"
      "  - {name: main, clock_port: clk_main, reset_port: reset_n, test_port: test, period_ps: "
      "1000}\n"
      "  - {name: slow, clock_port: clk_slow, reset_port: reset_n, test_port: test, period_ps: "
      "1600}\n",
      "enable_ports: [{name: en_outer}, {name: en_inner}]\n"
      "clock_roots: [{name: root, clock_port: clk, period_ps: 1000}]\n"
      "clock_domains:\n"
      "  - {name: main, clock_port: clk, clock_root: root, reset_port: reset_n, test_port: test}\n"
      "  - {name: outer, clock_port: clk, clock_root: root, edge_parent: main, "
      "enable_port: en_outer, reset_port: reset_n, test_port: test, period_ps: 1600}\n"
      "  - {name: inner, clock_port: clk, clock_root: root, edge_parent: outer, "
      "enable_port: en_inner, reset_port: reset_n, test_port: test}\n"
      "  - {name: slow, clock_port: clk, clock_root: root, edge_parent: inner, ratio: 2, "
      "reset_port: reset_n, test_port: test}\n"
      "clock_crossings:\n"
      "  - {from_domain: main, to_domain: outer, synchronizer_stages: 2, depth: 4}\n"
      "  - {from_domain: outer, to_domain: inner, synchronizer_stages: 2, depth: 4}\n"
      "  - {from_domain: inner, to_domain: slow, synchronizer_stages: 2, depth: 4}\n"
      "  - {from_domain: slow, to_domain: main, kind: related, depth: 2}\n");
  definition = replaced(definition, "name: a, clock_domain: main", "name: a, clock_domain: outer");
  definition = replaced(definition, "name: b, clock_domain: slow", "name: b, clock_domain: inner");
  const auto traffic = file_text("link_loads/clocks.traffic.yaml") + "clocks:\n";
  CHECK(refused(definition, traffic + "  - {clock_domain: outer, period_ps: 200}\n") ==
        "NCL_TRAFFIC_RANGE clocks[0].period_ps");
  CHECK(refused(definition, traffic + "  - {clock_domain: slow, period_ps: 3199}\n") ==
        "NCL_TRAFFIC_RANGE clocks[0].period_ps");
  auto report = report_of(definition, traffic + "  - {clock_domain: slow, period_ps: 3200}\n");
  CHECK(text(position(report, "rsp/mem>rsp_node0", "sender", 0).capacity) == "312500000");

  const auto outer_changed = traffic + "  - {clock_domain: outer, period_ps: 2000}\n";
  CHECK(refused(definition, outer_changed + "  - {clock_domain: slow, period_ps: 3999}\n") ==
        "NCL_TRAFFIC_RANGE clocks[1].period_ps");
  report = report_of(definition, outer_changed + "  - {clock_domain: slow, period_ps: 4000}\n");
  CHECK(text(position(report, "rsp/mem>rsp_node0", "sender", 0).capacity) == "250000000");
}

// t1 lies inside the window of t0. A burst that starts below t1 and reaches into it is cut at
// its window edge, and its tail is a packet of t1.
TEST_CASE("a burst that enters an inner window is cut at its edge", "[traffic]") {
  const auto definition = replaced(
      single(),
      "  - {name: mem, clock_domain: main, protocol: axi4, data_width: 64, len_width: 8, mappings: "
      "[{base: '0x0', size: '0x10000'}], attributes: amba}\n",
      "  - {name: mem, clock_domain: main, protocol: axi4, data_width: 64, len_width: 8, mappings: "
      "[{base: '0x0', size: '0x4000'}], attributes: amba}\n"
      "  - {name: t1, clock_domain: main, protocol: axi4, data_width: 64, len_width: 8, mappings: "
      "[{base: '0x1400', size: '0x400'}], attributes: amba}\n");
  const auto topology = replaced(
      replaced(definition, "      - {endpoint: mem, node: b, pipeline: {slice: forward}}\n",
               "      - {endpoint: mem, node: b, pipeline: {slice: forward}}\n"
               "      - {endpoint: t1, node: b}\n"),
      "      - {endpoint: mem, node: x, pipeline: {slice: forward}}\n",
      "      - {endpoint: mem, node: x, pipeline: {slice: forward}}\n"
      "      - {endpoint: t1, node: x}\n");
  const auto report =
      report_of(topology, replaced(replaced(flow_with(""), "alignment: 64", "alignment: 32"),
                                   "size: 0x1000", "size: 0x2000"));
  // A read packet is one request transfer.
  CHECK(text(position(report, "req/req_node1>t1", "receiver", 0).transfers) == "16500000/127");
  CHECK(text(report.flows.at(0).packets) == "130000000/127");
}

// A flow of rate zero adds no contributor: the switch output stays unshared.
TEST_CASE("a flow of rate zero contributes nothing", "[traffic]") {
  const auto report = report_of(
      file_text("link_loads/shared.yaml"),
      replaced(file_text("link_loads/shared.traffic.yaml"), "rate: 4.8 GB/s", "rate: 0 GB/s"));
  const auto output =
      std::ranges::find(report.outputs, "req/req_node0>req_node1", &OutputLoad::link);
  REQUIRE(output != report.outputs.end());
  CHECK_FALSE(output->shared);
  CHECK(output->inputs.size() == 1);
  CHECK(position(report, "req/req_node0>req_node1", "sender", 0).contributors.size() == 1);
  const auto idle = report_of(single(), replaced(flow_with(""), "rate: 1 M/s", "rate: 0 M/s"));
  CHECK(text(idle.peak_load) == "0");
  CHECK_FALSE(idle.links[0].positions[0].capacity.low);
  CHECK(text(idle.initiators[0].entries) == "0");
  CHECK(idle.initiators[0].byte_limit.status == LoadStatus::Unknown);
  const auto active = report_of(single(), flow_with(""));
  CHECK(active.initiators[0].entries.status == LoadStatus::Unknown);
  CHECK(text(idle.targets[0].entries) == "0");
}

// The four flows of one target port share its link: they give no gain over one flow.
TEST_CASE("four target flows of one port give no gain", "[traffic]") {
  const auto four = replaced(
      single(),
      "data_width: 64, len_width: 8, mappings: [{base: '0x0', size: '0x10000'}], attributes: "
      "amba}",
      "data_width: 64, len_width: 8, id_width: 4, flows: 4, attributes: amba,\n"
      "     mappings: [{base: '0x0', size: '0x4000'}, {base: '0x4000', size: '0x4000', flow: 1},\n"
      "                {base: '0x8000', size: '0x4000', flow: 2}, {base: '0xc000', size: "
      "'0x4000', flow: 3}]}");
  const auto traffic = replaced(single_traffic(), "size: 0x1000", "size: 0x10000");
  const auto one = report_of(single(), traffic), several = report_of(four, traffic);
  REQUIRE(one.links.size() == several.links.size());
  for (std::size_t i = 0; i < one.links.size(); ++i) {
    CHECK(one.links[i].link == several.links[i].link);
    CHECK(text(one.links[i].load) == text(several.links[i].load));
  }
  CHECK(text(one.peak_load) == text(several.peak_load));
}

// Four 8-byte reads of one line with one 64-byte fill: the back bytes are twice the front bytes
// that miss. A hit ratio of requests alone would give a quarter of the front bytes.
TEST_CASE("a cache stage gives the back bytes from its fill size", "[traffic]") {
  const auto definition =
      replaced(file_text("external_bridge.yaml"), "bridge_out: [uart]", "bridge_out: [ram, uart]");
  const std::string front =
      "traffic_version: 1\nflows:\n  - {name: demand, initiator: cpu, direction: read, rate: 100 "
      "M/s, bytes: 8, alignment: 8, addresses: [{base: 0x10000, size: 0x1000}]}\n";
  const std::string cache = "caches:\n  - {name: llc, front: bridge_in, back: bridge_out, "
                            "read_hit: 3/4, fill_bytes: 64, miss_occupancy_ns: 150}\n";
  const auto fill = [](const char *rate) {
    return std::string("  - {name: fills, initiator: bridge_out, direction: read, rate: ") + rate +
           ", bytes: 64, alignment: 64, addresses: [{base: 0x0, size: 0x1000}]}\n";
  };
  const auto derived = report_of(definition, front + cache).caches.at(0);
  CHECK(text(derived.front_reads) == "100000000");
  CHECK(text(derived.fills) == "25000000");
  CHECK(text(derived.read_bytes) == "1600000000");
  CHECK(text(derived.entries) == "15/4");
  CHECK_FALSE(derived.listed);
  const auto no_misses =
      replaced(replaced(cache, "read_hit: 3/4", "read_hit: 1"), ", miss_occupancy_ns: 150", "");
  CHECK(text(report_of(definition, front + no_misses).caches.at(0).entries) == "0");
  CHECK(report_of(definition, front + fill("25 M/s") + cache).caches.at(0).listed);
  CHECK(refused(definition, front + fill("200 MB/s") + cache) ==
        "NCL_TRAFFIC_CACHE caches[0].back");
  CHECK(refused(definition, front + fill("25.000001 M/s") + cache) ==
        "NCL_TRAFFIC_CACHE caches[0].back");
  CHECK(refused(definition, front + replaced(cache, "back: bridge_out", "back: cpu")) ==
        "NCL_TRAFFIC_CACHE caches[0]");
  const auto duplicate =
      cache + replaced(cache.substr(cache.find("\n") + 1), "name: llc,", "name: second,");
  CHECK(refused(definition, front + duplicate) == "NCL_TRAFFIC_CACHE caches[1].front");
  auto direct = matrix(front + cache);
  direct.caches.front().fill_bytes.reset();
  auto parsed = config::parse(definition, "test.yaml");
  const auto plan = make_plan(parsed.value().definition);
  const auto report = link_loads(plan.value(), direct);
  REQUIRE_FALSE(report);
  CHECK(report.diagnostics().front().code == "NCL_TRAFFIC_CACHE");
  auto zero = matrix(front + cache);
  zero.caches.front().miss_occupancy_ns = Rational{1, 0};
  const auto broken = link_loads(plan.value(), zero);
  REQUIRE_FALSE(broken);
  CHECK(broken.diagnostics().front().code + " " + broken.diagnostics().front().field ==
        "NCL_TRAFFIC_RANGE caches[0].miss_occupancy_ns");
  // With write: through the back writes carry the front write bytes.
  const std::string stores =
      "  - {name: stores, initiator: cpu, direction: write, rate: 50 M/s, "
      "bytes: 8, alignment: 8, addresses: [{base: 0x10000, size: 0x1000}]}\n";
  const auto through = replaced(cache, "fill_bytes: 64,", "fill_bytes: 64, write: through,");
  const auto copies = [](const char *rate) {
    return std::string("  - {name: copies, initiator: bridge_out, direction: write, rate: ") +
           rate + ", bytes: 8, alignment: 8, addresses: [{base: 0x0, size: 0x1000}]}\n";
  };
  CHECK(text(report_of(definition, front + stores + through).caches.at(0).write_bytes) ==
        "400000000");
  CHECK(report_of(definition, front + stores + fill("25 M/s") + copies("400 MB/s") + through)
            .caches.at(0)
            .listed);
  CHECK(refused(definition, front + stores + fill("25 M/s") + copies("300 MB/s") + through) ==
        "NCL_TRAFFIC_CACHE caches[0].back");
}

// The cut around a has a 16-byte and a 32-byte link. Each link counts its routes at its own word:
// 32-byte writes are two transfers on the 16-byte link and one on the 32-byte link.
TEST_CASE("a cut counts each routed link at its own word", "[traffic]") {
  const std::string definition = R"(schema_version: 10
name: loads_cut
address_width: 32
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators: [{name: cpu, clock_domain: main, protocol: axi4, data_width: 64, len_width: 8, id_width: 2}]
targets:
  - {name: t0, clock_domain: main, protocol: axi4, data_width: 64, len_width: 8,
     mappings: [{base: '0x0', size: '0x4000'}], attributes: amba}
  - {name: t1, clock_domain: main, protocol: axi4, data_width: 64, len_width: 8,
     mappings: [{base: '0x4000', size: '0x4000'}], attributes: amba}
connectivity: all
topology:
  request:
    nodes:
      - {name: a, clock_domain: main, transport_word_bytes: 16}
      - {name: b0, clock_domain: main, transport_word_bytes: 16}
      - {name: b1, clock_domain: main, transport_word_bytes: 32}
    links: [{from: a, to: b0}, {from: a, to: b1}]
    entries: [{endpoint: cpu, node: a}]
    exits: [{endpoint: t0, node: b0}, {endpoint: t1, node: b1}]
  response:
    nodes: [{name: ra, clock_domain: main}]
    links: []
    entries: [{endpoint: t0, node: ra}, {endpoint: t1, node: ra}]
    exits: [{endpoint: cpu, node: ra}]
output: {backend: verilog, language: verilog_2001}
)";
  const auto traffic =
      "traffic_version: 1\nflows:\n"
      "  - {name: w0, initiator: cpu, direction: write, rate: 100 M/s, bytes: 32, alignment: 32, "
      "addresses: [{base: 0x0, size: 0x1000}]}\n"
      "  - {name: w1, initiator: cpu, direction: write, rate: 100 M/s, bytes: 32, alignment: 32, "
      "addresses: [{base: 0x4000, size: 0x1000}]}\n"
      "clocks:\n  - {clock_domain: main, period_ps: 1000}\n"
      "cuts:\n  - {name: c0, graph: request, nodes: [a]}\n";
  const auto cut = report_of(definition, traffic).cuts.at(0);
  CHECK(cut.carries == "both");
  CHECK(cut.word_bytes == 32);
  CHECK(text(cut.demand) == "200000000");
  CHECK(text(cut.routed) == "300000000");
}

// Separate paths: a cut keeps read and write links apart. 200 M/s writes of 64 bytes are 1.6 G
// transfers on the write link alone.
TEST_CASE("a cut of separate paths has a row for reads and one for writes", "[traffic]") {
  const auto definition =
      replaced(single(), "connectivity: all", "connectivity: all\nread_write: separate");
  const auto traffic = replaced(replaced(flow_with(""), "direction: read", "direction: write"),
                                "rate: 1 M/s", "rate: 200 M/s") +
                       "clocks:\n  - {clock_domain: main, period_ps: 1000}\n"
                       "cuts:\n  - {name: c, graph: request, nodes: [a]}\n";
  const auto report = report_of(definition, traffic);
  REQUIRE(report.cuts.size() == 2);
  const auto &reads = report.cuts[0], &writes = report.cuts[1];
  CHECK(reads.carries == "reads");
  CHECK(reads.links == std::vector<std::string>{"rreq/rreq_node0>rreq_node1"});
  CHECK(text(reads.demand) == "0");
  CHECK(writes.carries == "writes");
  CHECK(writes.links == std::vector<std::string>{"wreq/wreq_node0>wreq_node1"});
  CHECK(text(writes.demand) == "1600000000");
  CHECK(text(writes.capacity) == "1000000000");
  CHECK(text(writes.load) == "8/5");
}

// Entries of an initiator count the pipes that hold a word on the way out: a backward pipe holds
// none, and a pipe with a bypass port can pass a word in its own cycle.
TEST_CASE("only forward pipes without a bypass add time to the entries", "[traffic]") {
  const auto with = [&](const std::string &pipe) {
    auto d = single();
    for (const char *link :
         {"{from: a, to: b, pipeline: {slice: full}}", "{from: x, to: y, pipeline: {slice: full}}"})
      d = replaced(d, link,
                   std::string(link).replace(std::string(link).find("{slice: full}"), 13, pipe));
    return report_of(d, single_traffic()).initiators.at(0).entries;
  };
  // 150 M/s bursts held for 20 ns, the endpoint pipes and the link pipes of 1 ns.
  CHECK(text(with("{slice: full}")) == "39/10..-");
  CHECK(text(with("{slice: backward}")) == "18/5..-");
  CHECK(text(with("{slice: half, bypass_port: bypass}")) == "18/5..-");
  CHECK(text(with("{slice: half}")) == "39/10..-");
}

// A burst from 0x3e0 reaches t0 and t1. It holds its entry until the later of the two answers:
// the 30 ns of t1.
TEST_CASE("a burst over two targets waits for the slower one", "[traffic]") {
  const auto definition = replaced(
      single(),
      "  - {name: mem, clock_domain: main, protocol: axi4, data_width: 64, len_width: 8, mappings: "
      "[{base: '0x0', size: '0x10000'}], attributes: amba}\n",
      "  - {name: mem, clock_domain: main, protocol: axi4, data_width: 64, len_width: 8, mappings: "
      "[{base: '0x0', size: '0x400'}], attributes: amba}\n"
      "  - {name: t1, clock_domain: main, protocol: axi4, data_width: 64, len_width: 8, mappings: "
      "[{base: '0x400', size: '0x400'}], attributes: amba}\n");
  const auto topology = replaced(
      replaced(definition, "      - {endpoint: mem, node: b, pipeline: {slice: forward}}\n",
               "      - {endpoint: mem, node: b, pipeline: {slice: forward}}\n"
               "      - {endpoint: t1, node: b, pipeline: {slice: forward}}\n"),
      "      - {endpoint: mem, node: x, pipeline: {slice: forward}}\n",
      "      - {endpoint: mem, node: x, pipeline: {slice: forward}}\n"
      "      - {endpoint: t1, node: x, pipeline: {slice: forward}}\n");
  const std::string traffic =
      "traffic_version: 1\nflows:\n"
      "  - {name: f, initiator: cpu, direction: read, rate: 100 M/s, bytes: 64, alignment: 32, "
      "addresses: [{base: 0x3e0, size: 0x40}]}\n"
      "targets:\n  - {name: mem, occupancy_ns: 10}\n  - {name: t1, occupancy_ns: 30}\n"
      "clocks:\n  - {clock_domain: main, period_ps: 1000}\n";
  const auto report = report_of(topology, traffic);
  CHECK(text(report.flows.at(0).packets) == "200000000");
  // 100 M/s times 30 ns and six pipe cycles.
  CHECK(text(report.initiators.at(0).entries) == "18/5..-");
}

// Two corner initiators of the 3 by 3 mesh write 16 bytes to row 0: four request transfers and
// one response transfer each. With X before Y their request routes share no link. With Y before
// X the lower one climbs column 0 and joins the upper one on row 0.
TEST_CASE("the order of mesh routes changes the peak link load", "[traffic]") {
  const std::string traffic =
      "traffic_version: 1\nflows:\n"
      "  - {name: upper, initiator: i00, direction: write, rate: 0.4 G/s, bytes: 16, alignment: "
      "16, addresses: [{base: 8192, size: 4096}]}\n"
      "  - {name: lower, initiator: i20, direction: write, rate: 0.4 G/s, bytes: 16, alignment: "
      "16, addresses: [{base: 4096, size: 4096}]}\n"
      "clocks:\n  - {clock_domain: main, period_ps: 1000}\n"
      "cuts:\n  - {name: column0, graph: request, nodes: [mesh_r0_c0, mesh_r1_c0, mesh_r2_c0]}\n";
  const auto x_first = report_of(file_text("mesh_axi.yaml"), traffic);
  const auto y_first = report_of(file_text("mesh_axi_yx.yaml"), traffic);
  CHECK(text(x_first.peak_load) == "8/5");
  CHECK(text(y_first.peak_load) == "16/5");
  CHECK(y_first.peak_link == "req/req_node0>req_node1");
  // No order helps the cut: 3.2 G transfers per second must leave column 0. The mesh keeps only
  // the links that a route uses, two of them with X first and three with Y first.
  const auto &x_cut = x_first.cuts.at(0), &y_cut = y_first.cuts.at(0);
  CHECK(text(x_cut.demand) == "3200000000");
  CHECK(text(y_cut.demand) == "3200000000");
  CHECK(text(x_cut.routed) == "3200000000");
  CHECK(text(y_cut.routed) == "3200000000");
  CHECK(x_cut.links.size() == 2);
  CHECK(y_cut.links.size() == 3);
  CHECK(text(x_cut.load) == "8/5");
  CHECK(text(y_cut.load) == "16/15");
}

// The CSV file lists a crossing between the sender and the receiver positions of its link.
TEST_CASE("the CSV file lists crossings", "[traffic]") {
  const auto csv = link_loads_csv(example("clocks"));
  CHECK(csv.find("rsp/rsp_node0>rsp_node1,response,both,switch_link,sender,0,8,slow,false,") !=
        std::string::npos);
  const auto crossing = csv.find("rsp/rsp_node0>rsp_node1,response,both,switch_link,crossing,0,8,"
                                 ",false,400000000,400000000,400000000,400000000,0,0,"
                                 "3200000000,0,0,,,0.64,,bounded\n");
  CHECK(crossing != std::string::npos);
  CHECK(crossing < csv.find("rsp/rsp_node0>rsp_node1,response,both,switch_link,receiver,0,"));
}

TEST_CASE("the report text does not depend on the order of the flows", "[traffic]") {
  auto parsed = config::parse(single(), "test.yaml");
  const auto plan = make_plan(parsed.value().definition);
  auto m = matrix(single_traffic());
  const auto first = link_loads(plan.value(), m);
  std::ranges::reverse(m.flows);
  const auto second = link_loads(plan.value(), m);
  REQUIRE(first);
  REQUIRE(second);
  CHECK(link_loads_json(first.value()) == link_loads_json(second.value()));
  CHECK(link_loads_csv(first.value()) == link_loads_csv(second.value()));
  CHECK(link_loads_json(first.value(), 1).find("\"contributors_total\": 2") != std::string::npos);
  CHECK(
      link_loads_csv(first.value())
          .find("req/req_node0>req_node1,request,both,switch_link,sender,0,8,main,false,500000000,"
                "500000000,100000000,100000000,400000000,400000000,3200000000,800000000,800000000,"
                "1000000000,8000000000,0.5,0.5,exact\n") != std::string::npos);
}
