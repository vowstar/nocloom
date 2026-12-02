#include <catch2/catch_test_macros.hpp>
#include <nocloom/config.hpp>
#include <nocloom/traffic.hpp>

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
