// Multiple outstanding bursts: public definition, YAML, validation and map
// contract; the initiator slot and ID tables, the Weft tag and the
// destination decode; the multi-burst AXI4 outlet. Transaction behavior is checked by
// run_multi_outstanding.py.
#include "../endpoint_ports.hpp"
#include "../public_artifacts.hpp"
#include "core/ahb_outlet.hpp"
#include "core/axi4_initiator.hpp"
#include "core/axi4_outlet.hpp"
#include "core/axi4_upsize.hpp"
#include "core/exchange_composition.hpp"
#include "core/ir_cone.hpp"
#include "core/message.hpp"
#include "core/network_plan_profiles.hpp"
#include "core/qos_budget.hpp"
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>
#include <nocloom/config.hpp>
#include <nocloom/generation.hpp>
#include <numeric>

using namespace nocloom;
using namespace nocloom::detail;

namespace {
// One owner flag per source, its value the source's position: an exclusive access names its owner.
void owner_flag(nocloom::Definition &d, nocloom::Target &t) {
  using nocloom::AttributeSource;
  d.transport->user_flags = {"owner"};
  for (std::size_t i = 0; i < d.initiators.size(); ++i)
    d.initiators[i].user_flags["owner"] = {i % 2 ? AttributeSource::One : AttributeSource::Zero};
  t.exclusive_owner_flags = {"owner"};
}
} // namespace

namespace {
Definition funnel() {
  Definition d;
  d.schema_version = 10;
  d.connectivity = nocloom::Connectivity{.all = true};
  d.name = "queued";
  d.arbitration = ArbitrationPolicy::RoundRobin;
  d.reset_ports = {{"reset_n"}};
  d.test_ports = {{"test"}};
  d.clock_domains = {{"main", "clk_main", "reset_n", "test"}};
  d.initiators = {{"cpu0", "main"}, {"cpu1", "main"}};
  d.targets = {{"bank0", "main", {{0, 4096}}}, {"bank1", "main", {{4096, 4096}}}};
  for (auto &i : d.initiators) {
    i.protocol = Protocol::Axi4;
    i.data_width = 32;
  }
  for (auto &t : d.targets) {
    t.protocol = Protocol::Axi4;
    t.data_width = 32;
  }
  d.transport = TransportOptions{.max_outstanding = 1, .transport_word_bytes = 4};
  endpoint_ports(d, 2, 8);
  return d;
}
// Two AXI4 sources (two AxID bits, four bursts each) and two AXI4 targets at
// 0x10000 and 0x20000 over one switch per direction, or two-level graphs.
Definition queued(bool two_level) {
  auto d = funnel();
  d.initiators = {{"s0", "main"}, {"s1", "main"}};
  d.targets = {{"t0", "main", {{0x10000, 0x10000}}}, {"t1", "main", {{0x20000, 0x10000}}}};
  for (auto &i : d.initiators) {
    i.protocol = Protocol::Axi4;
    i.data_width = 32;
  }
  for (auto &t : d.targets) {
    t.protocol = Protocol::Axi4;
    t.data_width = 32;
  }
  endpoint_ports(d, 2, 8);
  d.transport->max_outstanding = 4;
  ExchangeTopology topology;
  if (two_level) {
    topology.request = {{{"a"}, {"b"}, {"m"}},
                        {{"a", "m"}, {"b", "m"}},
                        {{"s0", "a"}, {"s1", "b"}},
                        {{"t0", "m"}, {"t1", "m"}}};
    topology.response = {{{"x"}, {"y"}, {"n"}},
                         {{"x", "n"}, {"y", "n"}},
                         {{"t0", "x"}, {"t1", "y"}},
                         {{"s0", "n"}, {"s1", "n"}}};
  } else {
    topology.request = {{{"q"}}, {}, {}, {}};
    topology.response = {{{"p"}}, {}, {}, {}};
    for (const auto &i : d.initiators) {
      topology.request.entries.push_back({i.name, "q"});
      topology.response.exits.push_back({i.name, "p"});
    }
    for (const auto &t : d.targets) {
      topology.request.exits.push_back({t.name, "q"});
      topology.response.entries.push_back({t.name, "p"});
    }
  }
  d.topology = topology;
  return d;
}
// Sources and the request switch in "near", targets and the response switch in "far".
Definition near_far(Definition d) {
  d.reset_ports = {{"reset_n"}};
  d.test_ports = {{"test"}};
  d.clock_domains = {{"near", "clk_near", "reset_n", "test"},
                     {"far", "clk_far", "reset_n", "test"}};
  for (auto &i : d.initiators)
    i.clock_domain = "near";
  for (auto &t : d.targets)
    t.clock_domain = "far";
  for (auto &n : d.topology->request.nodes)
    n.clock_domain = "near";
  for (auto &n : d.topology->response.nodes)
    n.clock_domain = "far";
  return d;
}
template <typename T> void rejected(const Result<T> &r, const char *code, const char *field) {
  REQUIRE_FALSE(r);
  for (const auto &d : r.diagnostics())
    UNSCOPED_INFO(d.code << " " << d.field);
  REQUIRE(std::ranges::any_of(r.diagnostics(),
                              [&](const auto &d) { return d.code == code && d.field == field; }));
}
nlohmann::json map_of(const ArtifactSet &artifacts) {
  const auto it =
      std::ranges::find_if(artifacts, [](const auto &a) { return a.path.ends_with(".map.json"); });
  REQUIRE(it != artifacts.end());
  return nlohmann::json::parse(it->text);
}
unsigned port_width(const nlohmann::json &map, const std::string &name) {
  const auto &ports = map["ports"];
  const auto it = std::find_if(ports.begin(), ports.end(),
                               [&](const auto &port) { return port["name"] == name; });
  REQUIRE(it != ports.end());
  return (*it)["width"].get<unsigned>();
}
} // namespace

TEST_CASE("Outstanding capacities are explicit in the definition and the map",
          "[multi-outstanding]") {
  auto d = funnel();
  d.initiators[0].max_outstanding = 4;
  d.targets[1].max_outstanding = 2;
  auto artifacts = generate(d);
  REQUIRE(artifacts);
  const auto map = map_of(artifacts.value());
  const auto &definition = map["definition"];
  CHECK(definition["transport"]["max_outstanding"] == 1);
  CHECK(definition["outstanding"]["initiators"] == nlohmann::json({{"cpu0", 4}, {"cpu1", 1}}));
  CHECK(definition["outstanding"]["targets"] == nlohmann::json({{"bank0", 1}, {"bank1", 2}}));
  CHECK(definition["contract"]["capacity"] == "source_capacity_shared_by_reads_and_writes_target_"
                                              "bursts_shared_by_reads_and_writes_see_outstanding");
  // A decode miss answers DECERR from the default target.
  CHECK(definition["contract"]["ordering"]["decode_miss"] ==
        "DECERR_without_bus_access_local_at_listed_sources_else_from_default_target");
  // bank1's default ID port has room for the two AxID bits and the source; bank0 keeps the default
  // 4-bit ID port.
  CHECK(definition["target_id_bits"] == nlohmann::json({{"bank1", 3}}));
  for (const auto *signal : {"awid", "bid", "arid", "rid"}) {
    CHECK(port_width(map, std::string("nl_t_bank1_") + signal) == 3);
    CHECK(port_width(map, std::string("nl_t_bank0_") + signal) == 4);
    CHECK(port_width(map, std::string("nl_i_cpu0_") + signal) == 2);
  }
  // The global value is the default of every AXI4 source.
  auto global = funnel();
  global.transport->max_outstanding = 3;
  global.initiators[1].max_outstanding = 1;
  auto planned = generate(global);
  REQUIRE(planned);
  CHECK(map_of(planned.value())["definition"]["outstanding"]["initiators"] ==
        nlohmann::json({{"cpu0", 3}, {"cpu1", 1}}));
  // Writing capacity one explicitly keeps the single-outstanding bytes.
  auto explicit_one = funnel();
  for (auto &i : explicit_one.initiators)
    i.max_outstanding = 1;
  for (auto &t : explicit_one.targets)
    t.max_outstanding = 1;
  CHECK(generate(explicit_one).value() == generate(funnel()).value());
}

TEST_CASE("Outstanding capacities parse from YAML like the direct API", "[multi-outstanding]") {
  const std::string yaml = R"(schema_version: 10
connectivity: all
name: queued
address_width: 32
arbitration: {policy: round_robin}
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: cpu0, clock_domain: main, protocol: axi4, data_width: 32, max_outstanding: 4, len_width: 8, id_width: 2}
  - {name: cpu1, clock_domain: main, protocol: axi4, data_width: 32, len_width: 8, id_width: 2}
targets:
  - {name: bank0, clock_domain: main, protocol: axi4, data_width: 32, mappings: [{base: '0x0', size: '0x1000'}], len_width: 8, attributes: amba}
  - {name: bank1, clock_domain: main, protocol: axi4, data_width: 32, mappings: [{base: '0x1000', size: '0x1000'}], max_outstanding: 2, len_width: 8, attributes: amba}
transport: {max_outstanding: 1, transport_word_bytes: 4}
output: {backend: verilog, language: verilog_2001}
)";
  auto parsed = config::parse(yaml);
  REQUIRE(parsed);
  const auto &d = parsed.value().definition;
  CHECK(d.initiators[0].max_outstanding == 4U);
  CHECK_FALSE(d.initiators[1].max_outstanding);
  CHECK(d.targets[1].max_outstanding == 2U);
  auto api = funnel();
  api.initiators[0].max_outstanding = 4;
  api.targets[1].max_outstanding = 2;
  REQUIRE(generate(d).value() == generate(api).value());
  // A queued target's ID port may be narrower than the default (3 bits here): requests share its
  // IDs. A target ID holds the flow number, so a single flow takes any width.
  const auto with_bank1 = [&](const std::string &fields) {
    auto text = yaml;
    text.insert(text.find("max_outstanding: 2, len_width: 8"), fields);
    auto out = config::parse(text, "queued.yaml");
    REQUIRE(out);
    return out;
  };
  CHECK(make_plan(with_bank1("id_width: 0, ").value().definition));
  CHECK(make_plan(with_bank1("id_width: 2, ").value().definition));
  CHECK(make_plan(with_bank1("id_width: 3, ").value().definition));
  // A valid ID width beside an invalid length names the length.
  auto bad_len = with_bank1("id_width: 3, ").value().definition;
  bad_len.targets[1].len_width = 9;
  rejected(make_plan(bad_len), "NCL_ENDPOINT_TRANSACTION_WIDTH", "targets[1].len_width");
  bad_len.targets[1].id_width = 32;
  rejected(make_plan(bad_len), "NCL_ENDPOINT_TRANSACTION_WIDTH", "targets[1].id_width");
}

TEST_CASE("Outstanding capacities reject unsupported combinations with their field",
          "[multi-outstanding]") {
  {
    auto d = funnel();
    d.initiators[0].max_outstanding = 65;
    rejected(make_plan(d), "NCL_AXI4_CAPACITY", "initiators[0].max_outstanding");
  }
  {
    auto d = funnel();
    d.targets[0].max_outstanding = 17;
    rejected(make_plan(d), "NCL_AXI4_CAPACITY", "targets[0].max_outstanding");
  }
  {
    // A Lite source inherits a global capacity above one (one ordering key,
    // lite_outstanding.cpp) or keeps one by its own value.
    auto d = funnel();
    d.transport->max_outstanding = 2;
    set_protocol(d.initiators[1], Protocol::Axi4Lite);
    REQUIRE(make_plan(d));
    d.initiators[1].max_outstanding = 1;
    REQUIRE(make_plan(d));
    REQUIRE(generate(d));
  }
  {
    auto d = funnel();
    d.initiators[0].max_outstanding = 2;
    REQUIRE(make_plan(d));
    REQUIRE(generate(d));
  }
  {
    auto d = funnel();
    for (auto &i : d.initiators)
      i.data_width = 128;
    d.initiators[0].max_outstanding = 2;
    REQUIRE(make_plan(d));
    REQUIRE(generate(d));
  }
  {
    auto d = funnel();
    set_protocol(d.targets[0], Protocol::Apb4);
    d.targets[0].max_outstanding = 2;
    rejected(make_plan(d), "NCL_AXI4_CAPACITY_COMBINATION", "targets[0].max_outstanding");
  }
  {
    // One watchdog serves every burst in flight at the target.
    auto d = funnel();
    d.targets[0].max_outstanding = 2;
    d.targets[0].timeout = TargetTimeout{1024};
    REQUIRE(make_plan(d));
    REQUIRE(generate(d));
  }
  {
    // An AXI4-Lite source (AxID 0) may reach a multi-burst target, with one or
    // several transfers, and so may a source converted to the target width.
    auto lite = funnel();
    lite.targets[0].max_outstanding = 2;
    set_protocol(lite.initiators[1], Protocol::Axi4Lite);
    REQUIRE(make_plan(lite));
    lite.initiators[1].max_outstanding = 4;
    REQUIRE(generate(lite));
    auto converted = funnel();
    converted.initiators[1].data_width = 64;
    converted.targets[0].max_outstanding = 2;
    REQUIRE(make_plan(converted));
    REQUIRE(generate(converted));
    // An 8-bit APB target elsewhere gives bank0 no width merge of its own.
    set_protocol(converted.targets[1], Protocol::Apb4);
    converted.targets[1].data_width = 8;
    REQUIRE(generate(converted));
  }
  {
    auto d = funnel();
    d.targets[0].max_outstanding = 0;
    rejected(make_plan(d), "NCL_AXI4_CAPACITY", "targets[0].max_outstanding");
  }
  {
    // A multi-burst source records one of at most 256 routing windows per burst: 256 pass, 257
    // are rejected at the capacity that asks for the table, before generation.
    auto d = funnel();
    d.targets[1].mappings.clear();
    for (std::uint64_t k = 1; k < 256; ++k)
      d.targets[1].mappings.push_back({k * 8192, 4096});
    d.initiators[0].max_outstanding = 2;
    REQUIRE(generate(d));
    d.targets[1].mappings.push_back({256 * 8192, 4096});
    rejected(make_plan(d), "NCL_AXI4_CAPACITY_COMBINATION", "initiators[0].max_outstanding");
    rejected(validate(d), "NCL_AXI4_CAPACITY_COMBINATION", "initiators[0].max_outstanding");
    d.initiators[0].max_outstanding.reset();
    REQUIRE(generate(d));
    d.transport->max_outstanding = 4;
    set_protocol(d.initiators[1], Protocol::Axi4Lite);
    rejected(make_plan(d), "NCL_AXI4_CAPACITY_COMBINATION", "transport.max_outstanding");
  }
  {
    // A target at the network width is not a per-target width.
    auto d = funnel();
    d.targets[0].data_width = 32;
    d.targets[0].max_outstanding = 2;
    d.initiators[0].max_outstanding = 4;
    REQUIRE(make_plan(d));
  }
}

TEST_CASE("Bounded packets keep independent target capacity and source burst credits",
          "[multi-outstanding]") {
  for (const auto capacity : {2U, 4U, 16U}) {
    auto d = funnel();
    d.initiators[0].max_outstanding = 4;
    d.initiators[0].narrow_bursts = NarrowBursts::MergeModifiable;
    d.targets[0].max_outstanding = capacity;
    auto generated = generate(d);
    REQUIRE(generated);
    const auto map = map_of(generated.value());
    CHECK(map["definition"]["outstanding"]["targets"]["bank0"] == capacity);
    CHECK(map["definition"]["outstanding"]["initiators"]["cpu0"] == 4);
    CHECK(map["definition"]["contract"]["target_outstanding"]["packets"] ==
          "each_packet_uses_one_pool_entry_same_source_tag_keeps_separate_ordered_contexts_"
          "source_burst_capacity_and_four_packet_splitter_limit_are_independent");
    // Per-target mode also equips the equal-width target with a merge.
    d.targets[1].data_width = 64;
    REQUIRE(generate(d));
    d.targets[1].data_width = 32;
    // A read-only target keeps its pool for reads; writes answer locally.
    d.targets[0].access = Access::ReadOnly;
    REQUIRE(generate(d));
  }
}

TEST_CASE("A dedicated AXI4-Lite target pipelines packets of one direction",
          "[multi-outstanding]") {
  {
    auto d = funnel();
    set_protocol(d.targets[0], Protocol::Axi4Lite);
    d.targets[0].max_outstanding = 4;
    d.initiators[0].max_outstanding = 4;
    auto generated = generate(d);
    REQUIRE(generated);
    const auto map = map_of(generated.value());
    CHECK(map["definition"]["outstanding"]["targets"]["bank0"] == 4);
    CHECK(map["definition"]["contract"]["target_outstanding"]["dedicated_lite"] ==
          "packets_of_one_direction_in_flight_up_to_the_capacity_words_of_a_burst_issue_back_"
          "to_back_without_waiting_for_B_or_R_a_direction_change_waits_for_every_earlier_"
          "packet_response_one_B_after_the_last_words_B");
    // No ID port widens for a dedicated Lite target.
    const auto &definition = map["definition"];
    CHECK((!definition.contains("target_id_bits") ||
           !definition["target_id_bits"].contains("bank0")));
  }
  {
    auto d = funnel();
    set_protocol(d.targets[0], Protocol::Axi4Lite);
    // Generate through the exchange at the count-width boundary and the
    // capacity ceiling, not only through the plan.
    d.targets[0].max_outstanding = 8;
    REQUIRE(generate(d));
    d.targets[0].max_outstanding = 256;
    REQUIRE(make_plan(d));
    REQUIRE(generate(d));
    d.targets[0].max_outstanding = 257;
    rejected(make_plan(d), "NCL_AXI4_CAPACITY", "targets[0].max_outstanding");
    d.targets[0].max_outstanding = 0;
    rejected(make_plan(d), "NCL_AXI4_CAPACITY", "targets[0].max_outstanding");
  }
  {
    // Capacity above one takes a timer; a read-only target answers its
    // writes locally, and a network monitor combines with it.
    auto d = funnel();
    set_protocol(d.targets[0], Protocol::Axi4Lite);
    d.targets[0].max_outstanding = 2;
    d.targets[0].timeout = TargetTimeout{1024};
    REQUIRE(make_plan(d));
    REQUIRE(generate(d));
    d.targets[0].timeout.reset();
    d.targets[0].access = Access::ReadOnly;
    REQUIRE(generate(d));
    d.targets[0].access.reset();
    d.targets[0].exclusive = ExclusiveAccess::Network;
    owner_flag(d, d.targets[0]);
    REQUIRE(generate(d));
  }
}

TEST_CASE("The queued initiator validates its destination decode", "[multi-outstanding]") {
  Axi4InitiatorProfile p;
  p.name = "q";
  p.id_bits = 2;
  p.source_bits = 2;
  p.transport_address_bits = 32;
  p.address_bits = 32;
  p.max_outstanding = 4;
  auto code = [](const Result<NodeHardware> &r) {
    REQUIRE_FALSE(r);
    return r.diagnostics().front().code;
  };
  CHECK(code(lower_axi4_initiator(p)) == "NCL_AXI4_INITIATOR_CAPACITY"); // no destinations
  p.destinations = {{0, 4096}, {4096, 4096}};
  CHECK(code(lower_axi4_initiator(p)) == "NCL_AXI4_INITIATOR_CAPACITY"); // no miss rule
  p.miss_destination = 0;
  auto lowered = lower_axi4_initiator(p);
  REQUIRE(lowered);
  for (const auto *name : {"wr.s3.id", "wr.s3.poison", "rr.s0.dest", "rr.s3.valid", "rr.beat",
                           "wr.b_full", "wr.rsp_id", "rr.rsp_id", "wr.tag", "rr.tag"})
    CHECK(lowered.value().bindings.contains(name));
  CHECK_FALSE(lowered.value().bindings.contains("wr.i0.count"));
  auto bounded = p;
  bounded.bound_ids = 2;
  const auto bounded_lowered = lower_axi4_initiator(bounded);
  REQUIRE(bounded_lowered);
  CHECK(bounded_lowered.value().bindings.contains("wr.i1.count"));
  CHECK(bounded_lowered.value().bindings.contains("rr.i0.dest"));
  CHECK_FALSE(bounded_lowered.value().bindings.contains("wr.i2.count"));
  // A Lite face has no AXI ID: its table holds one entry.
  auto lite = p;
  lite.lite = true;
  const auto lite_lowered = lower_axi4_initiator(lite);
  REQUIRE(lite_lowered);
  CHECK(lite_lowered.value().bindings.contains("wr.i0.count"));
  CHECK_FALSE(lite_lowered.value().bindings.contains("wr.i1.count"));
  auto both = p;
  both.admitted_windows = std::vector<AddressWindow>{{0, 4096}};
  CHECK(code(lower_axi4_initiator(both)) == "NCL_AXI4_INITIATOR_CAPACITY");
  p.max_outstanding = 65;
  CHECK(code(lower_axi4_initiator(p)) == "NCL_AXI4_INITIATOR_CAPACITY");
}

TEST_CASE("The multi-burst outlet widens its ID and counts its tables", "[multi-outstanding]") {
  Axi4OutletProfile p{
      "t", 32, 2, 8, 2, true, std::vector<nocloom::AddressMapping>{{0x10000, 0x10000}}};
  p.max_outstanding = 4;
  p.id_sources = {0, 1};
  CHECK(axi4_outlet_id_bits(p) == 3);
  auto lowered = lower_axi4_outlet(p);
  REQUIRE(lowered);
  unsigned id_ports = 0;
  for (const auto &port : lowered.value().ir.ports)
    if (port.endpoint == "axi" && (port.signal == "awid" || port.signal == "bid" ||
                                   port.signal == "arid" || port.signal == "rid")) {
      CHECK(port.width == 3);
      ++id_ports;
    }
  CHECK(id_ports == 4);
  // The planned payload equals the lowered tables (flags, counters and
  // pointers are control).
  const auto bits = axi4_outlet_outstanding_bits(p);
  // Composed: two reaching sources with two AxID bits need three target ID bits.
  {
    auto composed = queued(false);
    composed.transport->max_outstanding = 1;
    composed.targets[0].max_outstanding = 4;
    const auto a = public_artifacts(composed);
    CHECK(a.port_width("nl_t_t0_awid") == 3);
  }
  CHECK(bits.first > 0);
  CHECK(bits.second > 0);
  // One source reaching it keeps the AxID width.
  auto single = p;
  single.id_sources = {1};
  CHECK(axi4_outlet_id_bits(single) == 2);
  REQUIRE(lower_axi4_outlet(single));
  auto timed = p;
  timed.timeout_cycles = 1024;
  REQUIRE(lower_axi4_outlet(timed));
  auto unsourced = p;
  unsourced.id_sources.clear();
  CHECK_FALSE(lower_axi4_outlet(unsourced));
  auto large = p;
  large.max_outstanding = 17;
  CHECK_FALSE(lower_axi4_outlet(large));
}

TEST_CASE("The network destination check evaluates the switches' own selection",
          "[multi-outstanding]") {
  // The generator checks every queued source's decode against the switches' own selection.
  for (const bool two_level : {false, true})
    REQUIRE(generate(queued(two_level)));
}

TEST_CASE("A multi-burst outlet answers a source's writes in their order", "[multi-outstanding]") {
  Axi4OutletProfile p{
      "t", 32, 2, 8, 2, true, std::vector<nocloom::AddressMapping>{{0x10000, 0x10000}}};
  p.max_outstanding = 4;
  p.id_sources = {0, 1};
  auto lowered = lower_axi4_outlet(p);
  REQUIRE(lowered);
  const auto &n = lowered.value();
  auto state = [&](const std::string &key) {
    return n.ir.values.at(n.bindings.at(key).index).state.index;
  };
  auto port = [&](const std::string &name) {
    return static_cast<std::size_t>(std::ranges::find(n.ir.ports, name, &Port::name) -
                                    n.ir.ports.begin());
  };
  auto driven = [&](const std::string &name) {
    const auto at = port(name);
    return std::ranges::find_if(n.ir.drivers, [&](const auto &d) { return d.port.index == at; })
        ->value.index;
  };
  // Slot 0: a network write of source 0 (stamp 0, AxID 1); slot 1: a local
  // completion of the same source behind it. The B names slot 0's target ID, 1.
  const std::map<std::size_t, std::uint64_t> inputs{
      {port("nl_reset_n"), 1}, {port("nl_axi_bvalid"), 1}, {port("nl_axi_bid"), 0b001}};
  auto with = [&](std::uint64_t local_ahead) {
    return std::map<std::size_t, std::uint64_t>{
        {state("w.slot0.valid"), 1}, {state("w.slot0.id"), 1},
        {state("w.slot1.valid"), 1}, {state("w.slot1.local"), 1},
        {state("w.slot1.id"), 1},    {state("w.slot1.ahead"), local_ahead}};
  };
  const auto local_fire = n.bindings.at("w.local_fire").index;
  // Behind the network write the local slot waits and the B is taken.
  CHECK(evaluate_cone(n.ir, local_fire, with(1), inputs) == 0U);
  CHECK(evaluate_cone(n.ir, driven("nl_axi_bready"), with(1), inputs) == 1U);
  // A local slot whose turn has come completes first; BREADY waits.
  CHECK(evaluate_cone(n.ir, local_fire, with(0), inputs) == 1U);
  CHECK(evaluate_cone(n.ir, driven("nl_axi_bready"), with(0), inputs) == 0U);
  // A B naming no write in flight (another source's target ID) waits.
  auto other = inputs;
  other[port("nl_axi_bid")] = 0b011;
  CHECK(evaluate_cone(n.ir, driven("nl_axi_bready"), with(1), other) == 0U);
  // Responses leave through two entries: a B is taken while the first
  // waits for the network and only a full spare entry holds BREADY low.
  auto staged = with(1);
  staged[state("w.response_full")] = 1;
  CHECK(evaluate_cone(n.ir, driven("nl_axi_bready"), staged, inputs) == 1U);
  staged[state("w.response_spare")] = 1;
  CHECK(evaluate_cone(n.ir, driven("nl_axi_bready"), staged, inputs) == 0U);
  auto local = with(0);
  local[state("w.response_spare")] = 1;
  CHECK(evaluate_cone(n.ir, local_fire, local, inputs) == 0U);
}

TEST_CASE("Behind the response merger an outlet's BREADY and RREADY read only registers",
          "[multi-outstanding]") {
  Axi4OutletProfile p{
      "t", 32, 2, 8, 2, true, std::vector<nocloom::AddressMapping>{{0x10000, 0x10000}}};
  p.max_outstanding = 4;
  p.id_sources = {0, 1};
  p.merger_hints = true;
  auto lowered = lower_axi4_outlet(p);
  REQUIRE(lowered);
  const auto &n = lowered.value();
  auto state = [&](const std::string &key) {
    return n.ir.values.at(n.bindings.at(key).index).state.index;
  };
  auto port = [&](const std::string &name) {
    return static_cast<std::size_t>(std::ranges::find(n.ir.ports, name, &Port::name) -
                                    n.ir.ports.begin());
  };
  auto driven = [&](const std::string &name) {
    const auto at = port(name);
    return std::ranges::find_if(n.ir.drivers, [&](const auto &d) { return d.port.index == at; })
        ->value.index;
  };
  // Slot 0: a network write of source 0 with AxID 1, target ID 1; read entry 0 issued to the
  // target.
  const std::map<std::size_t, std::uint64_t> base{{state("w.slot0.valid"), 1},
                                                  {state("w.slot0.id"), 1},
                                                  {state("r.slot0.valid"), 1},
                                                  {state("r.slot0.issued"), 1}};
  auto inputs = [&](std::uint64_t bid, std::uint64_t write_picked, std::uint64_t read_picked) {
    return std::map<std::size_t, std::uint64_t>{{port("nl_reset_n"), 1},
                                                {port("nl_axi_bvalid"), 1},
                                                {port("nl_axi_bid"), bid},
                                                {port("nl_hint_write_picked"), write_picked},
                                                {port("nl_hint_read_picked"), read_picked}};
  };
  const auto bready = driven("nl_axi_bready"), rready = driven("nl_axi_rready");
  const auto fire = n.bindings.at("w.b_fire").index;
  // BREADY reads no BID: a B naming slot 0 is taken, one naming no write is taken and parked.
  CHECK(evaluate_cone(n.ir, bready, base, inputs(0b001, 0, 0)) == 1U);
  CHECK(evaluate_cone(n.ir, fire, base, inputs(0b001, 0, 0)) == 1U);
  CHECK(evaluate_cone(n.ir, bready, base, inputs(0b011, 0, 0)) == 1U);
  CHECK(evaluate_cone(n.ir, fire, base, inputs(0b011, 0, 0)) == 0U);
  // A parked B holds BREADY low and keeps its ID as the port carried it.
  auto parked = base;
  parked[state("w.b_parked")] = 1;
  parked[state("w.b_parked_id")] = 0b001;
  CHECK(evaluate_cone(n.ir, bready, parked, inputs(0b011, 0, 0)) == 0U);
  CHECK(evaluate_cone(n.ir, fire, parked, inputs(0b011, 0, 0)) == 1U);
  parked[state("w.b_parked_id")] = 0b011;
  CHECK(evaluate_cone(n.ir, fire, parked, inputs(0b001, 0, 0)) == 0U);
  // A staged B the merger does not offer holds BREADY low; offered (taken or not) it does not.
  auto staged = base;
  staged[state("w.response_full")] = 1;
  CHECK(evaluate_cone(n.ir, bready, staged, inputs(0b001, 0, 0)) == 0U);
  CHECK(evaluate_cone(n.ir, bready, staged, inputs(0b001, 1, 0)) == 1U);
  // Likewise a staged R beat the merger does not offer holds RREADY low.
  CHECK(evaluate_cone(n.ir, rready, base, inputs(0b001, 0, 0)) == 1U);
  auto beat = base;
  beat[state("r.full")] = 1;
  CHECK(evaluate_cone(n.ir, rready, beat, inputs(0b001, 0, 0)) == 0U);
  CHECK(evaluate_cone(n.ir, rready, beat, inputs(0b001, 0, 1)) == 1U);
}

TEST_CASE("A multi-burst outlet takes the next write head once its AW stage frees",
          "[multi-outstanding]") {
  Axi4OutletProfile p{
      "t", 32, 2, 8, 2, true, std::vector<nocloom::AddressMapping>{{0x10000, 0x10000}}};
  p.max_outstanding = 4;
  p.id_sources = {0, 1};
  auto lowered = lower_axi4_outlet(p);
  REQUIRE(lowered);
  const auto &n = lowered.value();
  auto state = [&](const std::string &key) {
    return n.ir.values.at(n.bindings.at(key).index).state.index;
  };
  auto port = [&](const std::string &name) {
    return static_cast<std::size_t>(std::ranges::find(n.ir.ports, name, &Port::name) -
                                    n.ir.ports.begin());
  };
  auto driven = [&](const std::string &name) {
    const auto at = port(name);
    return std::ranges::find_if(n.ir.drivers, [&](const auto &d) { return d.port.index == at; })
        ->value.index;
  };
  // A head of source 0, AxID 1 with AWREADY low and WREADY low: the W entry is empty in every
  // case below.
  std::map<std::size_t, std::uint64_t> head{{port("nl_reset_n"), 1},
                                            {port("nl_wreq_source"), 0},
                                            {port("nl_wreq_id"), 1},
                                            {port("nl_axi_awready"), 0},
                                            {port("nl_axi_wready"), 0}};
  const auto ready = driven("nl_wreq_ready");
  // Every state word is given and the request's source, AxID, AWREADY and WREADY besides the
  // reset: a known result in strict mode proves the ready reads no other port. The main burst
  // has every beat and still owes its AW: the head waits (its beat may enter the W entry first).
  std::map<std::size_t, std::uint64_t> main;
  for (std::size_t k = 0; k < n.ir.states.size(); ++k)
    main[k] = 0;
  main[state("w.busy")] = 1;
  main[state("w.done")] = 1;
  main[state("w.aw_pending")] = 1;
  main[state("w.descriptor.id")] = 1;
  main[state("w.descriptor.burst")] = 1;
  main[state("pool.count")] = 1;
  CHECK(evaluate_cone(n.ir, ready, main, head, {}, true) == 0U);
  // The main burst's AW is accepted in this cycle: the head takes the AW stage.
  auto accepted = head;
  accepted[port("nl_axi_awready")] = 1;
  CHECK(evaluate_cone(n.ir, ready, main, accepted, {}, true) == 1U);
  // While the main burst still collects beats the ready takes them.
  auto collecting = main;
  collecting[state("w.done")] = 0;
  collecting[state("w.remaining")] = 2;
  CHECK(evaluate_cone(n.ir, ready, collecting, head, {}, true) == 1U);
  // With its AW sent, another AxID of the source in the main entry or in a slot does not hold
  // the head back (writes of every target ID overlap).
  auto sent = main;
  sent[state("w.aw_pending")] = 0;
  CHECK(evaluate_cone(n.ir, ready, sent, head, {}, true) == 1U);
  auto clash = sent;
  clash[state("w.descriptor.id")] = 2;
  CHECK(evaluate_cone(n.ir, ready, clash, head, {}, true) == 1U);
  auto slot_clash = sent;
  slot_clash[state("w.descriptor.source")] = 2;
  slot_clash[state("w.slot0.valid")] = 1;
  slot_clash[state("w.slot0.source")] = 0;
  slot_clash[state("w.slot0.id")] = 2;
  slot_clash[state("pool.count")] = 2;
  CHECK(evaluate_cone(n.ir, ready, slot_clash, head, {}, true) == 1U);
  // A head needs the pool below the capacity: the three slotted writes and the main burst fill
  // it, unless its beat already entered (the pool admitted it then).
  auto one_free = sent;
  for (unsigned k = 0; k < 3; ++k) {
    one_free[state("w.slot" + std::to_string(k) + ".valid")] = 1;
    one_free[state("w.slot" + std::to_string(k) + ".source")] = 2;
  }
  one_free[state("pool.count")] = 4;
  CHECK(evaluate_cone(n.ir, ready, one_free, head, {}, true) == 0U);
  one_free[state("w.head_beat_in")] = 1;
  one_free[state("w.full")] = 1;
  CHECK(evaluate_cone(n.ir, ready, one_free, head, {}, true) == 1U);
}

TEST_CASE("Three sources number the target ID with unused index codes", "[multi-outstanding]") {
  // Three reaching sources contribute their flow indices to the fold.
  Axi4OutletProfile p{
      "t", 32, 2, 8, 3, true, std::vector<nocloom::AddressMapping>{{0x10000, 0x10000}}};
  p.max_outstanding = 4;
  p.id_sources = {0, 2, 3};
  auto &route = p.id_route.emplace();
  route.direction_bits = 1;
  for (const unsigned number : {0U, 1U, 2U})
    route.sources.push_back({{std::uint64_t{number} << 3}, {{}}, true});
  CHECK(axi4_outlet_id_bits(p) == 4);
  auto lowered = lower_axi4_outlet(p);
  REQUIRE(lowered);
  const auto &n = lowered.value();
  auto state = [&](const std::string &key) {
    return n.ir.values.at(n.bindings.at(key).index).state.index;
  };
  auto driven = [&](const std::string &name) {
    const auto at = static_cast<std::size_t>(std::ranges::find(n.ir.ports, name, &Port::name) -
                                             n.ir.ports.begin());
    return std::ranges::find_if(n.ir.drivers, [&](const auto &d) { return d.port.index == at; })
        ->value.index;
  };
  // The write words are 0b00011, 0b01011 and 0b10011. XOR their four-bit slices.
  for (const auto &[stamp, sequence] :
       std::vector<std::pair<std::uint64_t, std::uint64_t>>{{0, 3}, {4, 11}, {6, 2}})
    CHECK(evaluate_cone(n.ir, driven("nl_axi_awid"),
                        {{state("w.descriptor.source"), stamp}, {state("w.descriptor.id"), 1}}) ==
          sequence);
  // A composed three-source network: the default target ID width distinguishes
  // all three source indices and their AXI IDs, and the destination checks hold.
  auto three = queued(false);
  three.initiators.push_back(three.initiators[1]);
  three.initiators[2].name = "s2";
  three.topology->request.entries.push_back({"s2", "q"});
  three.topology->response.exits.push_back({"s2", "p"});
  three.transport->max_outstanding = 3;
  three.targets[0].max_outstanding = 4;
  CHECK(public_artifacts(three).port_width("nl_t_t0_awid") == 4);
}

// ---------------- per-ID tracking (several destinations in flight) ----------------

TEST_CASE("The ID table size is explicit, bounded and mapped", "[multi-outstanding]") {
  auto d = funnel();
  d.initiators[0].max_outstanding = 4;
  auto plain = generate(d);
  REQUIRE(plain);
  // Two AxID bits, two directions and four transactions: four entries by default, a table that
  // never fills, so none is built.
  CHECK(map_of(plain.value())["definition"]["outstanding"]["initiator_id_tables"] ==
        nlohmann::json({{"cpu0", 4}}));
  CHECK(map_of(plain.value())["definition"]["contract"]["ordering"]["id_table"].is_string());
  auto own = d;
  own.initiators[0].id_table_entries = 2;
  auto owned = generate(own);
  REQUIRE(owned);
  CHECK(map_of(owned.value())["definition"]["outstanding"]["initiator_id_tables"] ==
        nlohmann::json({{"cpu0", 2}}));
  CHECK(owned.value() != plain.value());
  auto global = d;
  global.transport->id_table_entries = 3;
  auto inherited = generate(global);
  REQUIRE(inherited);
  CHECK(map_of(inherited.value())["definition"]["outstanding"]["initiator_id_tables"] ==
        nlohmann::json({{"cpu0", 3}}));
  // The bound counts both directions: one AxID bit still allows four keys.
  auto narrow = d;
  narrow.initiators[0].id_width = 1;
  CHECK(map_of(generate(narrow).value())["definition"]["outstanding"]["initiator_id_tables"] ==
        nlohmann::json({{"cpu0", 4}}));
  narrow.initiators[0].id_table_entries = 3;
  REQUIRE(make_plan(narrow));
  // A one-way source has one direction.
  narrow.initiators[0].access = nocloom::Access::ReadOnly;
  rejected(make_plan(narrow), "NCL_AXI4_ID_CAPACITY", "initiators[0].id_table_entries");
  auto zero = d;
  zero.initiators[0].id_table_entries = 0;
  rejected(make_plan(zero), "NCL_AXI4_ID_CAPACITY", "initiators[0].id_table_entries");
  auto above = d;
  above.initiators[0].id_table_entries = 5;
  rejected(make_plan(above), "NCL_AXI4_ID_CAPACITY", "initiators[0].id_table_entries");
  auto global_above = d;
  global_above.transport->id_table_entries = 5;
  rejected(make_plan(global_above), "NCL_AXI4_ID_CAPACITY", "transport.id_table_entries");
  // A table belongs to a source with several bursts in flight.
  auto single = d;
  single.initiators[1].id_table_entries = 1;
  rejected(make_plan(single), "NCL_AXI4_ID_CAPACITY", "initiators[1].id_table_entries");
  auto unused = funnel();
  unused.transport->id_table_entries = 1;
  rejected(make_plan(unused), "NCL_AXI4_ID_CAPACITY", "transport.id_table_entries");
}

TEST_CASE("The ID table size parses from YAML like the direct API", "[multi-outstanding]") {
  const std::string yaml = R"(schema_version: 10
connectivity: all
name: queued
address_width: 32
arbitration: {policy: round_robin}
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]
initiators:
  - {name: cpu0, clock_domain: main, protocol: axi4, data_width: 32, max_outstanding: 4, id_table_entries: 2, len_width: 8, id_width: 2}
  - {name: cpu1, clock_domain: main, protocol: axi4, data_width: 32, max_outstanding: 2, len_width: 8, id_width: 2}
targets:
  - {name: bank0, clock_domain: main, protocol: axi4, data_width: 32, mappings: [{base: '0x0', size: '0x1000'}], len_width: 8, attributes: amba}
  - {name: bank1, clock_domain: main, protocol: axi4, data_width: 32, mappings: [{base: '0x1000', size: '0x1000'}], len_width: 8, attributes: amba}
transport: {max_outstanding: 1, id_table_entries: 1, transport_word_bytes: 4}
output: {backend: verilog, language: verilog_2001}
)";
  auto parsed = config::parse(yaml);
  REQUIRE(parsed);
  const auto &d = parsed.value().definition;
  CHECK(d.initiators[0].id_table_entries == 2U);
  CHECK(d.transport->id_table_entries == 1U);
  auto api = funnel();
  api.initiators[0].max_outstanding = 4;
  api.initiators[0].id_table_entries = 2;
  api.initiators[1].max_outstanding = 2;
  api.transport->id_table_entries = 1;
  const auto artifacts = generate(d);
  REQUIRE(artifacts);
  REQUIRE(artifacts.value() == generate(api).value());
  CHECK(map_of(artifacts.value())["definition"]["outstanding"]["initiator_id_tables"] ==
        nlohmann::json({{"cpu0", 2}, {"cpu1", 1}}));
}

TEST_CASE("The Weft tag exists only with several bursts in flight", "[multi-outstanding]") {
  // A crossing FIFO carries every request and response field, the tag included.
  auto crossed = [](unsigned global, std::map<std::string, unsigned> own) {
    auto d = queued(false);
    d.transport->max_outstanding = global;
    for (auto &i : d.initiators) {
      i.default_target = d.targets.front().name;
      if (own.contains(i.name))
        i.max_outstanding = own.at(i.name);
    }
    d.clock_domains.push_back({"far", "clk_far", "reset_n", "test"});
    for (auto &t : d.targets)
      t.clock_domain = "far";
    d.topology->request.nodes[0].clock_domain = "main";
    d.topology->response.nodes[0].clock_domain = "far";
    return public_artifacts(d);
  };
  // The payload bits of each crossing, by segment: the request and the response bundles.
  auto bits = [](const PublicArtifacts &a) {
    std::map<std::string, unsigned> out;
    for (const auto &cut : a.map["network"]["cdc"]["cuts"])
      out[cut["segment"]] = std::accumulate(
          cut["fields"].begin(), cut["fields"].end(), 0U,
          [](unsigned sum, const auto &f) { return sum + f["width"].template get<unsigned>(); });
    return out;
  };
  const auto single = crossed(1, {});
  CHECK(single.cut_field_widths("tag").empty());
  CHECK(crossed(2, {}).cut_field_widths("tag") == std::set<unsigned>{1});
  CHECK(crossed(1, {{"s1", 3}}).cut_field_widths("tag") == std::set<unsigned>{2});
  const auto wide = crossed(4, {{"s1", 64}});
  CHECK(wide.cut_field_widths("tag") == std::set<unsigned>{6});
  // Each control bundle grows by the tag, which precedes id (contract 12).
  const auto narrow = bits(single);
  REQUIRE(narrow.size() == 4);
  REQUIRE(narrow.contains("req/req_node0>t0"));
  REQUIRE(narrow.contains("rsp/rsp_node0>s0"));
  for (const auto &[segment, width] : bits(wide)) {
    INFO(segment);
    CHECK(width == narrow.at(segment) + 6);
  }
  BurstProfile profile{2, 8, true, 32};
  profile.tag_bits = 3;
  for (const auto &fields :
       {burst_request_fields(32, profile, 2), burst_response_fields(32, profile, 2)}) {
    const auto tag = std::ranges::find(fields, "tag", &std::pair<std::string, unsigned>::first);
    REQUIRE(tag != fields.end());
    CHECK(tag->second == 3);
    CHECK((tag + 1)->first == "id");
  }
  profile.tag_bits = 0;
  CHECK(std::ranges::none_of(burst_request_fields(32, profile, 2),
                             [](const auto &f) { return f.first == "tag"; }));
}

namespace {
// A standalone tracked initiator: four bursts, two AxID bits, two
// destinations, misses to the first target.
struct Tracked {
  NodeHardware n;
  std::size_t state(const std::string &key) const {
    return n.ir.values.at(n.bindings.at(key).index).state.index;
  }
  std::size_t port(const std::string &name) const {
    return static_cast<std::size_t>(std::ranges::find(n.ir.ports, name, &Port::name) -
                                    n.ir.ports.begin());
  }
  std::size_t driven(const std::string &name) const {
    const auto at = port(name);
    return std::ranges::find_if(n.ir.drivers, [&](const auto &d) { return d.port.index == at; })
        ->value.index;
  }
};
Tracked tracked(unsigned id_bits = 2) {
  Axi4InitiatorProfile p;
  p.name = "q";
  p.id_bits = id_bits;
  p.source_bits = 2;
  p.transport_address_bits = 32;
  p.address_bits = 32;
  p.max_outstanding = 4;
  p.bound_ids = 2;
  p.tag_bits = 3;
  p.destinations = {{0x10000, 0x10000}, {0x20000, 0x10000}};
  p.miss_destination = 0;
  auto lowered = lower_axi4_initiator(p);
  REQUIRE(lowered);
  return {lowered.value()};
}
} // namespace

TEST_CASE("The tracked initiator issues per AXI ID and destination", "[multi-outstanding]") {
  const auto t = tracked();
  const auto &n = t.n;
  for (const auto *prefix : {"wr", "rr"}) {
    const std::string p(prefix);
    const auto issue = n.bindings.at(p + ".issue").index;
    // A burst of ID 1 to the second target (address 0x20000).
    auto words = [&](std::uint64_t count0, std::uint64_t id0, std::uint64_t dest0,
                     std::uint64_t count1) {
      return std::map<std::size_t, std::uint64_t>{
          {t.state(p + ".state"), 1},         {t.state(p + ".desc.addr"), 0x20000},
          {t.state(p + ".desc.burst"), 1},    {t.state(p + ".desc.id"), 1},
          {t.state(p + ".i0.count"), count0}, {t.state(p + ".i0.id"), id0},
          {t.state(p + ".i0.dest"), dest0},   {t.state(p + ".i1.count"), count1},
          {t.state(p + ".i1.id"), 3}};
    };
    CHECK(evaluate_cone(n.ir, issue, words(0, 0, 0, 0)) == 1U); // idle ID, free entry
    CHECK(evaluate_cone(n.ir, issue, words(2, 1, 1, 0)) == 1U); // bound to its destination
    CHECK(evaluate_cone(n.ir, issue, words(2, 1, 0, 0)) == 0U); // bound elsewhere: waits
    CHECK(evaluate_cone(n.ir, issue, words(2, 2, 0, 0)) == 1U); // another ID elsewhere
    CHECK(evaluate_cone(n.ir, issue, words(1, 1, 1, 1)) == 1U); // bound here
    // A burst bound elsewhere shows as waiting to the request merger (with its W beat).
    const auto waiting = t.driven(p == "wr" ? "nl_hint_write_waiting" : "nl_hint_read_waiting");
    CHECK(evaluate_cone(n.ir, waiting, words(2, 1, 0, 0),
                        {{t.port("nl_reset_n"), 1}, {t.port("nl_axi_wvalid"), 1}}) == 1U);
    CHECK(evaluate_cone(n.ir, waiting, words(2, 1, 1, 0),
                        {{t.port("nl_reset_n"), 1}, {t.port("nl_axi_wvalid"), 1}}) == 0U);
    // A burst at the port of a fresh engine with every slot taken shows as waiting too: the merger
    // chooses it whatever the engine holds.
    std::map<std::size_t, std::uint64_t> taken;
    for (unsigned k = 0; k < 4; ++k)
      taken[t.state(p + ".s" + std::to_string(k) + ".valid")] = 1;
    const std::map<std::size_t, std::uint64_t> at_port{
        {t.port("nl_reset_n"), 1},
        {t.port("nl_axi_wvalid"), 1},
        {t.port(p == "wr" ? "nl_axi_awvalid" : "nl_axi_arvalid"), 1}};
    CHECK(evaluate_cone(n.ir, waiting, taken, at_port) == 1U);
    CHECK(evaluate_cone(n.ir, waiting, {}, at_port) == 0U);
  }
  // The request tag is the burst's slot, zero-extended to the field.
  CHECK(evaluate_cone(n.ir, t.driven("nl_rreq_tag"),
                      {{t.state("rr.tag"), 3}, {t.state("rr.state"), 1}}) == 3U);
  CHECK(evaluate_cone(n.ir, t.driven("nl_wreq_tag"),
                      {{t.state("wr.tag"), 2}, {t.state("wr.state"), 1}}) == 2U);
  // BID and RID come from the staged response's own ID, which the response packet carried back.
  for (const std::uint64_t id : {0U, 1U, 2U, 3U}) {
    std::map<std::size_t, std::uint64_t> b;
    b[t.state("wr.rsp_id")] = id;
    b[t.state("wr.b_full")] = 1;
    CHECK(evaluate_cone(n.ir, t.driven("nl_axi_bid"), b) == id);
    std::map<std::size_t, std::uint64_t> r;
    r[t.state("rr.rsp_id")] = id;
    r[t.state("rr.rsp_full")] = 1;
    CHECK(evaluate_cone(n.ir, t.driven("nl_axi_rid"), r) == id);
    // A local completion waiting in the issue stage answers with its descriptor's ID.
    std::map<std::size_t, std::uint64_t> local;
    local[t.state("rr.desc.id")] = id;
    local[t.state("rr.state")] = 3;
    CHECK(evaluate_cone(n.ir, t.driven("nl_axi_rid"), local) == id);
  }
  // The response staging takes a beat whatever the tables hold.
  std::map<std::size_t, std::uint64_t> busy{{t.state("rr.state"), 3}};
  for (unsigned k = 0; k < 4; ++k)
    busy[t.state("rr.s" + std::to_string(k) + ".valid")] = 1;
  CHECK(evaluate_cone(n.ir, t.driven("nl_rrsp_ready"), busy, {{t.port("nl_reset_n"), 1}}) == 1U);
  CHECK(evaluate_cone(n.ir, t.driven("nl_wrsp_ready"), {{t.state("wr.state"), 2}},
                      {{t.port("nl_reset_n"), 1}}) == 1U);
  // No address handshake without a free slot.
  auto full = busy;
  full[t.state("rr.state")] = 0;
  CHECK(evaluate_cone(n.ir, t.driven("nl_axi_arready"), full, {{t.port("nl_reset_n"), 1}}) == 0U);
  full[t.state("rr.s2.valid")] = 0;
  CHECK(evaluate_cone(n.ir, t.driven("nl_axi_arready"), full, {{t.port("nl_reset_n"), 1}}) == 1U);
}

TEST_CASE("The tracked initiator takes addresses on registers and B through one register",
          "[multi-outstanding]") {
  const auto t = tracked();
  const auto &n = t.n;
  // Every state word is given and only the common reset among the ports: a
  // known result in strict mode proves the cone reads no other port.
  std::map<std::size_t, std::uint64_t> words;
  for (std::size_t k = 0; k < n.ir.states.size(); ++k)
    words[k] = 0;
  const std::map<std::size_t, std::uint64_t> reset{{t.port("nl_reset_n"), 1}};
  for (const auto *prefix : {"wr", "rr"}) {
    const std::string p(prefix);
    const auto ready = t.driven(p == "wr" ? "nl_axi_awready" : "nl_axi_arready");
    // An idle engine with a free slot takes the next address; a burst in service holds it.
    CHECK(evaluate_cone(n.ir, ready, words, reset, {}, true) == 1U);
    auto busy = words;
    busy[t.state(p + ".state")] = 1;
    CHECK(evaluate_cone(n.ir, ready, busy, reset, {}, true) == 0U);
  }
  // The B register takes a response while it is empty or its B leaves in this cycle (BREADY).
  auto staged = words;
  auto held = reset;
  held[t.port("nl_axi_bready")] = 0;
  CHECK(evaluate_cone(n.ir, t.driven("nl_wrsp_ready"), staged, held, {}, true) == 1U);
  staged[t.state("wr.b_full")] = 1;
  CHECK(evaluate_cone(n.ir, t.driven("nl_wrsp_ready"), staged, held, {}, true) == 0U);
  auto leaving = held;
  leaving[t.port("nl_axi_bready")] = 1;
  CHECK(evaluate_cone(n.ir, t.driven("nl_wrsp_ready"), staged, leaving, {}, true) == 1U);
}

TEST_CASE("Every target engine returns the request tag", "[multi-outstanding]") {
  auto echoes = [](const NodeHardware &n, const std::string &face, const std::string &latch,
                   std::map<std::size_t, std::uint64_t> words = {}) {
    const auto at = static_cast<std::size_t>(
        std::ranges::find(n.ir.ports, "nl_" + face + "_tag", &Port::name) - n.ir.ports.begin());
    REQUIRE(at < n.ir.ports.size());
    const auto driver =
        std::ranges::find_if(n.ir.drivers, [&](const auto &d) { return d.port.index == at; });
    REQUIRE(driver != n.ir.drivers.end());
    words[n.ir.values.at(n.bindings.at(latch).index).state.index] = 5;
    CHECK(evaluate_cone(n.ir, driver->value.index, words) == 5U);
  };
  Axi4OutletProfile outlet{
      "t", 32, 2, 8, 2, true, std::vector<nocloom::AddressMapping>{{0x10000, 0x10000}}};
  outlet.tag_bits = 3;
  auto single = lower_axi4_outlet(outlet);
  REQUIRE(single);
  echoes(single.value(), "wrsp", "w.descriptor.tag");
  echoes(single.value(), "rrsp", "r.slot0.tag");
  outlet.max_outstanding = 4;
  outlet.id_sources = {0, 1};
  auto multi = lower_axi4_outlet(outlet);
  REQUIRE(multi);
  echoes(multi.value(), "wrsp", "w.rsp.tag");
  // The read queue head's tag (head pointer zero selects slot 0).
  echoes(multi.value(), "rrsp", "r.slot0.tag");
  AhbOutletProfile ahb{"a", 2, 8, 2, std::vector<nocloom::AddressMapping>{{0x10000, 0x1000}},
                       32,  32};
  ahb.tag_bits = 3;
  auto dedicated = lower_ahb_outlet(ahb);
  REQUIRE(dedicated);
  // Queued requests may already carry other tags while these responses wait (a waiting B is
  // the stored one).
  const auto &ah = dedicated.value();
  auto state = [&](const std::string &name) {
    return ah.ir.values.at(ah.bindings.at(name).index).state.index;
  };
  echoes(ah, "wrsp", "w.response.tag",
         {{state("w.response_full"), 1},
          {state("w.context0.descriptor.tag"), 2},
          {state("w.context1.descriptor.tag"), 3},
          {state("w.context2.descriptor.tag"), 4}});
  echoes(ah, "rrsp", "r.metadata0.tag",
         {{state("r.descriptor.tag"), 2}, {state("r.metadata1.tag"), 3}});
}

TEST_CASE("A tracked source composes with a converted single-burst source", "[multi-outstanding]") {
  // The converted source shares one burst slot across reads and writes and passes the tag.
  auto d = funnel();
  d.initiators[1].data_width = 128;
  d.initiators[0].max_outstanding = 4;
  d.initiators[0].data_width = 32;
  auto artifacts = generate(d);
  for (const auto &diagnostic : artifacts.diagnostics())
    UNSCOPED_INFO(diagnostic.code << " " << diagnostic.message);
  REQUIRE(artifacts);
}

TEST_CASE("Several bursts per source combine with per-target data widths", "[multi-outstanding]") {
  // A source attaches at its own width; the merge in front of each AXI4
  // target carries the tag. Only a clamp to a narrower target converts it.
  auto d = funnel();
  d.targets[1].data_width = 128;
  d.initiators[0].max_outstanding = 4;
  auto artifacts = generate(d);
  for (const auto &diagnostic : artifacts.diagnostics())
    UNSCOPED_INFO(diagnostic.code << " " << diagnostic.message);
  REQUIRE(artifacts);
  const auto map = map_of(artifacts.value());
  CHECK(map["definition"]["outstanding"]["initiators"]["cpu0"] == 4);
  CHECK(map["definition"]["target_data_widths"]["bank1"] == 128);
  // A wide source that reaches only the wide target is not clamped.
  auto wide = d;
  wide.initiators[0].data_width = 128;
  wide.connectivity =
      nocloom::Connectivity{.pairs = {{"cpu0", "bank1"}, {"cpu1", "bank0"}, {"cpu1", "bank1"}}};
  REQUIRE(generate(wide));
  // Reaching the 32-bit target clamps its bursts.
  auto clamp = d;
  clamp.initiators[0].data_width = 128;
  REQUIRE(make_plan(clamp));
  REQUIRE(generate(clamp));
  // Each accepted target packet retains its own merge context.
  auto target = d;
  target.targets[1].max_outstanding = 2;
  auto target_plan = make_plan(target);
  REQUIRE(target_plan);
  auto merged = generate(target);
  REQUIRE(merged);
  CHECK(map_of(merged.value())["definition"]["contract"]["target_outstanding"].contains(
      "merge_contexts"));
  // The merge: the read descriptor's tag goes down with the request and back
  // with every merged beat; without a tag the faces keep their fields.
  Axi4UpsizeProfile up;
  up.name = "t";
  up.id_bits = 2;
  up.source_bits = 2;
  up.data_bits = 128;
  up.tag_bits = 3;
  auto merge = lower_axi4_upsize(up);
  REQUIRE(merge);
  auto cone = [&](const std::string &port, const std::map<std::size_t, std::uint64_t> &words) {
    const auto &n = merge.value();
    const auto at = static_cast<std::size_t>(std::ranges::find(n.ir.ports, port, &Port::name) -
                                             n.ir.ports.begin());
    REQUIRE(at < n.ir.ports.size());
    const auto driver =
        std::ranges::find_if(n.ir.drivers, [&](const auto &x) { return x.port.index == at; });
    REQUIRE(driver != n.ir.drivers.end());
    return evaluate_cone(n.ir, driver->value.index, words);
  };
  auto state = [&](const char *name) {
    return merge.value().ir.values.at(merge.value().bindings.at(name).index).state.index;
  };
  CHECK(cone("nl_down_rreq_tag", {{state("r.descriptor.tag"), 5}}) == 5U);
  CHECK(cone("nl_up_rrsp_tag", {{state("r.descriptor.tag"), 5}, {state("r.mode"), 1}}) == 5U);
  up.tag_bits = 0;
  auto plain = lower_axi4_upsize(up);
  REQUIRE(plain);
  CHECK(std::ranges::none_of(plain.value().ir.ports,
                             [](const auto &port) { return port.name.ends_with("_tag"); }));
  up.tag_bits = 7;
  REQUIRE_FALSE(lower_axi4_upsize(up));
}

TEST_CASE("Several bursts per source combine with exclusive support", "[multi-outstanding]") {
  // The monitors key on the owner flags at the target; the source tracks
  // exclusive bursts like any other (exclusive.cpp checks the admission).
  for (const auto mode : {ExclusiveAccess::Network, ExclusiveAccess::Target}) {
    auto d = funnel();
    d.initiators[0].max_outstanding = 2;
    d.targets[0].exclusive = mode;
    owner_flag(d, d.targets[0]);
    auto artifacts = generate(d);
    REQUIRE(artifacts);
    const auto map = map_of(artifacts.value());
    CHECK(map["definition"]["outstanding"]["initiators"]["cpu0"] == 2);
    CHECK(map["definition"]["exclusive_targets"].contains("bank0"));
    CHECK(map["definition"]["contract"]["ordering"]["exclusive"] ==
          "monitors_key_on_owner_exclusive_bursts_follow_the_per_ID_order");
    CHECK_FALSE(map["definition"]["contract"]["ordering"].contains("crossings"));
    // Packet splitting serializes only bursts needing shared reassembly.
    REQUIRE(generate(d));
  }
  // A network monitor keeps several bursts in flight at an AXI4 target.
  auto d = funnel();
  d.initiators[0].max_outstanding = 2;
  d.targets[0].exclusive = ExclusiveAccess::Network;
  owner_flag(d, d.targets[0]);
  d.targets[0].max_outstanding = 2;
  REQUIRE(generate(d));
}

TEST_CASE("Clocked graphs carry the response tag through every crossing", "[multi-outstanding]") {
  // Sources and the request switch in one domain, targets and the response
  // switch in another: every request and response segment crosses once.
  auto d = near_far(queued(false));
  d.targets[0].max_outstanding = 2;
  const auto a = public_artifacts(d);
  CHECK(a.map["definition"]["outstanding"]["initiators"].size() == 2);
  CHECK(a.map["definition"]["outstanding"]["targets"]["t0"] == 2);
  const auto &cuts = a.map["network"]["cdc"]["cuts"];
  REQUIRE(cuts.size() == 4);
  for (const auto &c : cuts)
    CHECK(std::ranges::count_if(c["fields"], [](const auto &f) {
            return f["name"] == "tag" && f["width"] == 2;
          }) == 1);
  // Every resource, the slot tables and the multi-burst outlet included, has an owning domain.
  for (const auto &r : a.map["network"]["resources"])
    CHECK(r.contains("clock_domain"));
  CHECK((*a.resource("source/s0/read"))["clock_domain"] == "near");
  CHECK((*a.resource("burst_service/t0/read"))["clock_domain"] == "far");
}

TEST_CASE("The map echoes transport.id_table_entries only when written", "[multi-outstanding]") {
  auto d = funnel();
  d.initiators[0].max_outstanding = 4;
  CHECK_FALSE(map_of(generate(d).value())["definition"]["transport"].contains("id_table_entries"));
  d.transport->id_table_entries = 2;
  CHECK(map_of(generate(d).value())["definition"]["transport"]["id_table_entries"] == 2);
}

TEST_CASE("ID width extends values without extending outstanding tables", "[multi-outstanding]") {
  auto d = funnel();
  d.initiators[0].id_width = 16;
  d.initiators[0].max_outstanding = 4;
  d.initiators[0].id_table_entries = 2;
  d.initiators[1].id_width = 9;
  d.targets[0].max_outstanding = 4;
  auto artifacts = generate(d);
  REQUIRE(artifacts);
  const auto map = map_of(artifacts.value());
  CHECK(port_width(map, "nl_i_cpu0_awid") == 16);
  CHECK(port_width(map, "nl_i_cpu1_arid") == 9);
  CHECK(port_width(map, "nl_t_bank0_awid") == 17);
  CHECK(port_width(map, "nl_t_bank0_bid") == 17);
  for (unsigned bits : {8U, 16U}) {
    Axi4InitiatorProfile p;
    p.name = "id_table";
    p.id_bits = bits;
    p.max_outstanding = 4;
    p.destinations = {{0, 4096}, {4096, 4096}};
    p.miss_destination = 0;
    const auto h = lower_axi4_initiator(p);
    REQUIRE(h);
    REQUIRE(verify(h.value().ir));
    for (const auto *direction : {"wr", "rr"}) {
      CHECK(h.value().bindings.contains(std::string(direction) + ".s3.id"));
      CHECK(h.value().bindings.contains(std::string(direction) + ".s3.dest"));
      CHECK_FALSE(h.value().bindings.contains(std::string(direction) + ".i0.id"));
      CHECK(h.value().bindings.contains(std::string(direction) + ".s3.valid"));
      CHECK_FALSE(h.value().bindings.contains(std::string(direction) + ".s4.valid"));
      CHECK(h.value()
                .ir.values.at(h.value().bindings.at(std::string(direction) + ".s1.id").index)
                .width == bits);
    }
    p.bound_ids = 2;
    const auto bounded = lower_axi4_initiator(p);
    REQUIRE(bounded);
    REQUIRE(verify(bounded.value().ir));
    for (const auto *direction : {"wr", "rr"}) {
      CHECK(bounded.value().bindings.contains(std::string(direction) + ".i1.id"));
      CHECK_FALSE(bounded.value().bindings.contains(std::string(direction) + ".i2.id"));
      CHECK(bounded.value()
                .ir.values.at(bounded.value().bindings.at(std::string(direction) + ".i1.id").index)
                .width == bits);
    }
    p.bound_ids = 0;
    p.destinations = {{0, 4096}};
    const auto single = lower_axi4_initiator(p);
    REQUIRE(single);
    REQUIRE(verify(single.value().ir));
    for (const auto *direction : {"wr", "rr"}) {
      CHECK(single.value().bindings.contains(std::string(direction) + ".s3.id"));
      CHECK_FALSE(single.value().bindings.contains(std::string(direction) + ".s0.dest"));
      CHECK_FALSE(single.value().bindings.contains(std::string(direction) + ".i0.id"));
      CHECK(single.value().bindings.contains(std::string(direction) + ".s3.valid"));
    }
  }
}

TEST_CASE("Slot-direct ID tracker preserves per-ID local and multi-destination isolation",
          "[multi-outstanding][slot-direct]") {
  // Single-destination: a slow legal burst on ID 0 blocks same-ID local failures but admits
  // different-ID local failures without waiting.
  {
    Axi4InitiatorProfile p;
    p.name = "slot_single";
    p.id_bits = 4;
    p.max_outstanding = 4;
    p.destinations = {{0, 4096}};
    p.miss_destination = 0;
    const auto h = lower_axi4_initiator(p);
    REQUIRE(h);
    REQUIRE(verify(h.value().ir));
    const auto state = [&](const std::string &name) {
      const auto &v = h.value().ir.values.at(h.value().bindings.at(name).index);
      REQUIRE(v.op == Op::State);
      return v.state.index;
    };
    for (const auto *prefix : {"wr", "rr"}) {
      const std::string d(prefix);
      const auto hit = h.value().bindings.at(d + ".id_hit").index;
      const auto same = h.value().bindings.at(d + ".id_same").index;
      // Slot 0 holds an active issued network burst with ID 0; current arriving burst holds tag 1.
      std::map<std::size_t, std::uint64_t> base{
          {state(d + ".state"), 1},    {state(d + ".tag"), 1},       {state(d + ".s0.valid"), 1},
          {state(d + ".s0.id"), 0},    {state(d + ".s1.valid"), 1},  {state(d + ".s2.valid"), 0},
          {state(d + ".s3.valid"), 0}, {state(d + ".desc.addr"), 0}, {state(d + ".desc.size"), 2}};
      // Different-ID local failure (4 KiB crossing INCR on ID 1): no conflict.
      auto diff_local = base;
      diff_local[state(d + ".desc.id")] = 1;
      diff_local[state(d + ".desc.addr")] = 4092;
      diff_local[state(d + ".desc.burst")] = 1;
      diff_local[state(d + ".desc.len")] = 1;
      CHECK(evaluate_cone(h.value().ir, hit, diff_local) == 0U);
      // Same-ID local failure (4 KiB crossing INCR on ID 0): hits and conflicts.
      auto same_local = diff_local;
      same_local[state(d + ".desc.id")] = 0;
      CHECK(evaluate_cone(h.value().ir, hit, same_local) == 1U);
      CHECK(evaluate_cone(h.value().ir, same, same_local) == 0U);
      // Same-ID legal network burst on ID 0: hits and matches same destination.
      auto same_net = base;
      same_net[state(d + ".desc.id")] = 0;
      same_net[state(d + ".desc.burst")] = 1;
      same_net[state(d + ".desc.len")] = 0;
      CHECK(evaluate_cone(h.value().ir, hit, same_net) == 1U);
      CHECK(evaluate_cone(h.value().ir, same, same_net) == 1U);
    }
  }
  // Multi-destination: slot-direct checks per-slot (id, dest) against target and local failures.
  {
    Axi4InitiatorProfile p;
    p.name = "slot_multi";
    p.id_bits = 4;
    p.max_outstanding = 4;
    p.destinations = {{0, 4096}, {4096, 4096}};
    p.miss_destination = 0;
    const auto h = lower_axi4_initiator(p);
    REQUIRE(h);
    REQUIRE(verify(h.value().ir));
    const auto state = [&](const std::string &name) {
      const auto &v = h.value().ir.values.at(h.value().bindings.at(name).index);
      REQUIRE(v.op == Op::State);
      return v.state.index;
    };
    for (const auto *prefix : {"wr", "rr"}) {
      const std::string d(prefix);
      const auto hit = h.value().bindings.at(d + ".id_hit").index;
      const auto same = h.value().bindings.at(d + ".id_same").index;
      std::map<std::size_t, std::uint64_t> base{
          {state(d + ".state"), 1},      {state(d + ".tag"), 1},      {state(d + ".s0.valid"), 1},
          {state(d + ".s0.id"), 2},      {state(d + ".s0.dest"), 0},  {state(d + ".s1.valid"), 1},
          {state(d + ".s2.valid"), 0},   {state(d + ".s3.valid"), 0}, {state(d + ".desc.size"), 2},
          {state(d + ".desc.burst"), 1}, {state(d + ".desc.len"), 0}};
      // Same ID to same destination 0: admitted.
      auto s0 = base;
      s0[state(d + ".desc.id")] = 2;
      s0[state(d + ".desc.addr")] = 0;
      CHECK(evaluate_cone(h.value().ir, hit, s0) == 1U);
      CHECK(evaluate_cone(h.value().ir, same, s0) == 1U);
      // Same ID to other destination 1: blocked.
      auto s1 = base;
      s1[state(d + ".desc.id")] = 2;
      s1[state(d + ".desc.addr")] = 4096;
      CHECK(evaluate_cone(h.value().ir, hit, s1) == 1U);
      CHECK(evaluate_cone(h.value().ir, same, s1) == 0U);
      // Same ID to local failure: blocked.
      auto sloc = base;
      sloc[state(d + ".desc.id")] = 2;
      sloc[state(d + ".desc.addr")] = 4092;
      sloc[state(d + ".desc.len")] = 1;
      CHECK(evaluate_cone(h.value().ir, hit, sloc) == 1U);
      CHECK(evaluate_cone(h.value().ir, same, sloc) == 0U);
      // Different ID to local failure: admitted.
      auto dloc = sloc;
      dloc[state(d + ".desc.id")] = 3;
      CHECK(evaluate_cone(h.value().ir, hit, dloc) == 0U);
    }
  }
}

TEST_CASE("Lean held initiator registers match page beat width and pass stall-stability checks",
          "[multi-outstanding][slot-direct]") {
  Axi4InitiatorProfile p;
  p.name = "lean_held_check";
  p.id_bits = 4;
  p.max_outstanding = 4;
  p.port_pipes = true;
  p.destinations = {{0, 4096}, {4096, 4096}};
  p.miss_destination = 0;
  const auto h = lower_axi4_initiator(p);
  REQUIRE(h);
  REQUIRE(verify(h.value().ir));
  // Full AXI4 write beat address holds only the 12-bit 4 KiB page offset.
  CHECK(h.value().ir.values.at(h.value().bindings.at("wr.beat_addr").index).width == 12U);
  // Held multi-outstanding leaves AW/AR descriptor fields combinational except ID and read LEN.
  CHECK(h.value().ir.values.at(h.value().bindings.at("wr.desc.addr").index).op != Op::State);
  CHECK(h.value().ir.values.at(h.value().bindings.at("rr.desc.addr").index).op != Op::State);
  CHECK(h.value().ir.values.at(h.value().bindings.at("wr.desc.id").index).op == Op::State);
  CHECK(h.value().ir.values.at(h.value().bindings.at("rr.desc.id").index).op == Op::State);
  CHECK(h.value().ir.values.at(h.value().bindings.at("rr.desc.len").index).op == Op::State);
  // Every request pipe slice mode (including unpiped) passes composition stall-stability checks.
  for (const auto slice : {PipeSlice::None, PipeSlice::Forward, PipeSlice::Backward,
                           PipeSlice::Full, PipeSlice::Half}) {
    auto d = queued(false);
    d.initiators[0].pipes.request.slice = slice;
    const auto plan = build_network_plan(d);
    REQUIRE(plan);
    const auto hw = lower_axi4_exchange_composition(plan.value());
    REQUIRE(hw);
    CHECK(verify_axi4_exchange_composition(hw.value()));
    const auto wr_addr = hw.value().bindings.at("source/s0/wr.desc.addr");
    if (slice == PipeSlice::None || slice == PipeSlice::Backward) {
      CHECK(hw.value().ir.values.at(wr_addr.index).op != Op::State);
    } else {
      const auto pipe_it = std::ranges::find(hw.value().storage, std::string("source/s0/pipe/aw"),
                                             &CrossStorageBinding::resource);
      REQUIRE(pipe_it != hw.value().storage.end());
      CHECK(std::ranges::any_of(pipe_it->payload,
                                [&](ValueId q) { return q.index == wr_addr.index; }));
    }
    const auto wr_beat = hw.value().bindings.at("source/s0/wr.beat_addr");
    CHECK(hw.value().ir.values.at(wr_beat.index).width == 12U);
  }
  // Anchors wider than 64 bits (72 user flags) undergo full-width stall stability checks, and
  // verify_network_decode rejects leaked high bits, stall-unstable anchors, and decode mismatches.
  {
    auto wide = queued(false);
    wide.initiators[0].pipes.request.slice = PipeSlice::Full;
    for (auto &init : wide.initiators)
      init.user_width = 72;
    for (unsigned k = 0; k < 72; ++k) {
      const std::string flag = "u" + std::to_string(k);
      wide.transport->user_flags.push_back(flag);
      for (auto &init : wide.initiators)
        init.user_flags[flag] = {nocloom::AttributeSource::User, false, k};
    }
    const auto plan = build_network_plan(wide);
    REQUIRE(plan);
    const auto hw = lower_axi4_exchange_composition(plan.value());
    REQUIRE(hw);
    const auto user_anchor = hw.value().bindings.at("source/s0/wr.desc.user");
    REQUIRE(hw.value().ir.values.at(user_anchor.index).width == 72U);
    CHECK(verify_network_decode(hw.value()));
    // Negative 1: keep low 64 bits piped, leak only bits [71:64] from raw AWUSER.
    auto bad_wide = hw.value();
    const auto awuser_port = std::ranges::find_if(bad_wide.ir.ports, [](const Port &port) {
      return port.endpoint == "initiator:s0" && port.signal == "awuser";
    });
    REQUIRE(awuser_port != bad_wide.ir.ports.end());
    const auto raw_awuser = std::ranges::find_if(bad_wide.ir.values, [&](const Value &v) {
      return v.op == Op::Input &&
             v.input_port.index ==
                 static_cast<std::size_t>(awuser_port - bad_wide.ir.ports.begin());
    });
    REQUIRE(raw_awuser != bad_wide.ir.values.end());
    const ValueId raw_u{static_cast<std::size_t>(raw_awuser - bad_wide.ir.values.begin())};
    const ValueId c0{bad_wide.ir.values.size()};
    bad_wide.ir.values.push_back(Value{32, Op::Constant, {}, 0});
    const ValueId c64{bad_wide.ir.values.size()};
    bad_wide.ir.values.push_back(Value{32, Op::Constant, {}, 64});
    const ValueId lo64{bad_wide.ir.values.size()};
    bad_wide.ir.values.push_back(Value{64, Op::Slice, {user_anchor, c0, {}}});
    const ValueId hi8{bad_wide.ir.values.size()};
    bad_wide.ir.values.push_back(Value{8, Op::Slice, {raw_u, c64, {}}});
    const ValueId leaked{bad_wide.ir.values.size()};
    bad_wide.ir.values.push_back(Value{72, Op::Concat, {hi8, lo64, {}}});
    bad_wide.bindings.at("source/s0/wr.desc.user") = leaked;
    CHECK_FALSE(verify_network_decode(bad_wide));
    // Invert bit 71 of a held AWUSER or ARUSER anchor without introducing a live input.
    for (const auto *dir : {"wr", "rr"}) {
      auto stable_wrong = hw.value();
      auto &anchor = stable_wrong.bindings.at(std::string("source/s0/") + dir + ".desc.user");
      auto &values = stable_wrong.ir.values;
      const auto add = [&](Value val) {
        const ValueId id{values.size()};
        values.push_back(val);
        return id;
      };
      const auto top_bit = add(Value{8, Op::Constant, {}, 128});
      const auto zeros = add(Value{64, Op::Constant, {}, 0});
      const auto mask = add(Value{72, Op::Concat, {top_bit, zeros, {}}});
      anchor = add(Value{72, Op::BitXor, {anchor, mask, {}}});
      const auto status = verify_network_decode(stable_wrong);
      REQUIRE_FALSE(status);
      CHECK(status.diagnostics().front().message.find("user flags do not match the captured") !=
            std::string::npos);
    }
    // Negative 2: point wr.desc.addr directly at the raw AWADDR input port behind a pipe.
    auto bad_addr = hw.value();
    const auto awaddr_port = std::ranges::find_if(bad_addr.ir.ports, [](const Port &port) {
      return port.endpoint == "initiator:s0" && port.signal == "awaddr";
    });
    REQUIRE(awaddr_port != bad_addr.ir.ports.end());
    const auto raw_awaddr = std::ranges::find_if(bad_addr.ir.values, [&](const Value &v) {
      return v.op == Op::Input &&
             v.input_port.index ==
                 static_cast<std::size_t>(awaddr_port - bad_addr.ir.ports.begin());
    });
    REQUIRE(raw_awaddr != bad_addr.ir.values.end());
    bad_addr.bindings.at("source/s0/wr.desc.addr") =
        ValueId{static_cast<std::size_t>(raw_awaddr - bad_addr.ir.values.begin())};
    CHECK_FALSE(verify_network_decode(bad_addr));
    // Negative 3: XOR wr.desc.addr with 1 (remains stall-stable behind the pipe, passes pinned
    // decode, caught only by unpinned real-handshake descriptor consistency).
    auto bad_mismatch = hw.value();
    const auto old_addr = bad_mismatch.bindings.at("source/s0/wr.desc.addr");
    const auto addr_w = bad_mismatch.ir.values.at(old_addr.index).width;
    const ValueId c1{bad_mismatch.ir.values.size()};
    bad_mismatch.ir.values.push_back(Value{addr_w, Op::Constant, {}, 1});
    const ValueId skewed{bad_mismatch.ir.values.size()};
    bad_mismatch.ir.values.push_back(Value{addr_w, Op::BitXor, {old_addr, c1, {}}});
    bad_mismatch.bindings.at("source/s0/wr.desc.addr") = skewed;
    CHECK_FALSE(verify_network_decode(bad_mismatch));
    // Negative 4: leak raw AWADDR[0] into wr.dest (invisible when external inputs default to 0,
    // caught by unpinned decode with scrambled external inputs while stalled).
    auto bad_dest = hw.value();
    const auto old_dest = bad_dest.bindings.at("source/s0/wr.dest");
    const auto dest_w = bad_dest.ir.values.at(old_dest.index).width;
    const ValueId d0{bad_dest.ir.values.size()};
    bad_dest.ir.values.push_back(Value{32, Op::Constant, {}, 0});
    const ValueId raw_addr_id{static_cast<std::size_t>(
        std::ranges::find_if(bad_dest.ir.values,
                             [&](const Value &v) {
                               return v.op == Op::Input &&
                                      v.input_port.index ==
                                          static_cast<std::size_t>(awaddr_port -
                                                                   bad_addr.ir.ports.begin());
                             }) -
        bad_dest.ir.values.begin())};
    const ValueId raw_bit0{bad_dest.ir.values.size()};
    bad_dest.ir.values.push_back(Value{1, Op::Slice, {raw_addr_id, d0, {}}});
    const ValueId raw_ext{bad_dest.ir.values.size()};
    bad_dest.ir.values.push_back(Value{dest_w, Op::ZeroExtend, {raw_bit0, {}, {}}});
    const ValueId leaky_dest{bad_dest.ir.values.size()};
    bad_dest.ir.values.push_back(Value{dest_w, Op::BitXor, {old_dest, raw_ext, {}}});
    bad_dest.bindings.at("source/s0/wr.dest") = leaky_dest;
    CHECK_FALSE(verify_network_decode(bad_dest));
  }
}

TEST_CASE(
    "Slot-direct handles dual R/W allocation, dual release, full recycle, and attribute parity",
    "[multi-outstanding][slot-direct]") {
  auto make_profile = [](unsigned bound_ids) {
    Axi4InitiatorProfile p;
    p.name = "slot_equiv";
    p.id_bits = 4;
    p.max_outstanding = 4;
    p.bound_ids = bound_ids;
    p.port_pipes = true;
    p.tag_bits = 2;
    p.destinations = {{0x10000, 0x10000}, {0x20000, 0x10000}};
    p.miss_destination = 0;
    return p;
  };
  const auto sd_res = lower_axi4_initiator(make_profile(0));
  const auto cam_res = lower_axi4_initiator(make_profile(2));
  REQUIRE(sd_res);
  REQUIRE(cam_res);
  const Tracked sd{sd_res.value()};
  const Tracked cam{cam_res.value()};
  // Simultaneous read + write allocation in one cycle binds independent slots with ID and dest.
  {
    const std::map<std::size_t, std::uint64_t> ins{
        {sd.port("nl_reset_n"), 1},          {sd.port("nl_axi_awvalid"), 1},
        {sd.port("nl_axi_awaddr"), 0x20040}, {sd.port("nl_axi_awid"), 5},
        {sd.port("nl_axi_awlen"), 0},        {sd.port("nl_axi_awsize"), 2},
        {sd.port("nl_axi_awburst"), 1},      {sd.port("nl_axi_wvalid"), 1},
        {sd.port("nl_axi_wlast"), 1},        {sd.port("nl_wreq_ready"), 1},
        {sd.port("nl_axi_arvalid"), 1},      {sd.port("nl_axi_araddr"), 0x10080},
        {sd.port("nl_axi_arid"), 7},         {sd.port("nl_axi_arlen"), 2},
        {sd.port("nl_axi_arsize"), 2},       {sd.port("nl_axi_arburst"), 1},
        {sd.port("nl_rreq_ready"), 1}};
    CHECK(evaluate_cone(sd.n.ir, sd.n.ir.states.at(sd.state("wr.s0.valid")).next.index, {}, ins) ==
          1U);
    CHECK(evaluate_cone(sd.n.ir, sd.n.ir.states.at(sd.state("rr.s0.valid")).next.index, {}, ins) ==
          1U);
    CHECK(evaluate_cone(sd.n.ir, sd.n.ir.states.at(sd.state("wr.s0.id")).next.index, {}, ins) ==
          5U);
    CHECK(evaluate_cone(sd.n.ir, sd.n.ir.states.at(sd.state("rr.s0.id")).next.index, {}, ins) ==
          7U);
    CHECK(evaluate_cone(sd.n.ir, sd.n.ir.states.at(sd.state("wr.s0.dest")).next.index, {}, ins) ==
          1U);
    CHECK(evaluate_cone(sd.n.ir, sd.n.ir.states.at(sd.state("rr.s0.dest")).next.index, {}, ins) ==
          0U);
  }
  // Simultaneous network R last release on slot 0 and local R completion release on slot 1.
  {
    const std::map<std::size_t, std::uint64_t> st{
        {sd.state("rr.state"), 3},    {sd.state("rr.tag"), 1},   {sd.state("rr.desc.id"), 4},
        {sd.state("rr.desc.len"), 0}, {sd.state("rr.beat"), 0},  {sd.state("rr.rsp_full"), 0},
        {sd.state("rr.s0.valid"), 1}, {sd.state("rr.s0.id"), 1}, {sd.state("rr.s0.dest"), 0},
        {sd.state("rr.s1.valid"), 1}, {sd.state("rr.s1.id"), 4}, {sd.state("rr.s1.dest"), 0}};
    const std::map<std::size_t, std::uint64_t> ins{
        {sd.port("nl_reset_n"), 1},   {sd.port("nl_axi_rready"), 1}, {sd.port("nl_rrsp_valid"), 1},
        {sd.port("nl_rrsp_last"), 1}, {sd.port("nl_rrsp_tag"), 0},   {sd.port("nl_rrsp_id"), 1}};
    CHECK(evaluate_cone(sd.n.ir, sd.n.ir.states.at(sd.state("rr.s0.valid")).next.index, st, ins) ==
          0U);
    CHECK(evaluate_cone(sd.n.ir, sd.n.ir.states.at(sd.state("rr.s1.valid")).next.index, st, ins) ==
          0U);
  }
  // Write network release and local release each clear their target slot without disturbing peers.
  {
    const std::map<std::size_t, std::uint64_t> st{
        {sd.state("wr.state"), 2},    {sd.state("wr.tag"), 1},      {sd.state("wr.desc.id"), 6},
        {sd.state("wr.b_full"), 0},   {sd.state("wr.s0.valid"), 1}, {sd.state("wr.s0.id"), 2},
        {sd.state("wr.s1.valid"), 1}, {sd.state("wr.s1.id"), 6}};
    const std::map<std::size_t, std::uint64_t> net_b{{sd.port("nl_reset_n"), 1},
                                                     {sd.port("nl_wrsp_valid"), 1},
                                                     {sd.port("nl_wrsp_tag"), 0},
                                                     {sd.port("nl_wrsp_id"), 2}};
    CHECK(evaluate_cone(sd.n.ir, sd.n.ir.states.at(sd.state("wr.s0.valid")).next.index, st,
                        net_b) == 0U);
    CHECK(evaluate_cone(sd.n.ir, sd.n.ir.states.at(sd.state("wr.s1.valid")).next.index, st,
                        net_b) == 1U);
    const std::map<std::size_t, std::uint64_t> loc_b{{sd.port("nl_reset_n"), 1}};
    CHECK(evaluate_cone(sd.n.ir, sd.n.ir.states.at(sd.state("wr.s0.valid")).next.index, st,
                        loc_b) == 1U);
    CHECK(evaluate_cone(sd.n.ir, sd.n.ir.states.at(sd.state("wr.s1.valid")).next.index, st,
                        loc_b) == 0U);
  }
  // Full table blocks new allocation; freeing slot 2 recycles slot 2 with new ID and destination.
  for (const auto *prefix : {"wr", "rr"}) {
    const std::string p(prefix);
    const bool is_w = p == "wr";
    std::map<std::size_t, std::uint64_t> full;
    for (unsigned k = 0; k < 4; ++k) {
      full[sd.state(p + ".s" + std::to_string(k) + ".valid")] = 1;
      full[sd.state(p + ".s" + std::to_string(k) + ".id")] = k;
      full[sd.state(p + ".s" + std::to_string(k) + ".dest")] = 0;
    }
    const std::map<std::size_t, std::uint64_t> ins{
        {sd.port("nl_reset_n"), 1},
        {sd.port(is_w ? "nl_axi_awvalid" : "nl_axi_arvalid"), 1},
        {sd.port(is_w ? "nl_axi_awaddr" : "nl_axi_araddr"), 0x20000},
        {sd.port(is_w ? "nl_axi_awid" : "nl_axi_arid"), 9},
        {sd.port(is_w ? "nl_axi_awsize" : "nl_axi_arsize"), 2},
        {sd.port(is_w ? "nl_axi_awburst" : "nl_axi_arburst"), 1},
        {sd.port("nl_axi_wvalid"), 1},
        {sd.port("nl_axi_wlast"), 1},
        {sd.port(is_w ? "nl_wreq_ready" : "nl_rreq_ready"), 1}};
    CHECK(evaluate_cone(sd.n.ir, sd.driven(is_w ? "nl_wreq_valid" : "nl_rreq_valid"), full, ins) ==
          0U);
    auto freed = full;
    freed[sd.state(p + ".s2.valid")] = 0;
    CHECK(evaluate_cone(sd.n.ir, sd.n.ir.states.at(sd.state(p + ".s2.valid")).next.index, freed,
                        ins) == 1U);
    CHECK(evaluate_cone(sd.n.ir, sd.n.ir.states.at(sd.state(p + ".s2.id")).next.index, freed,
                        ins) == 9U);
    CHECK(evaluate_cone(sd.n.ir, sd.n.ir.states.at(sd.state(p + ".s2.dest")).next.index, freed,
                        ins) == 1U);
  }
  // Held AW/AR request descriptors and attributes match the bounded CAM initiator bit-for-bit.
  {
    auto eval_pair = [&](const Tracked &t, const std::string &out) {
      const std::map<std::size_t, std::uint64_t> ins{
          {t.port("nl_reset_n"), 1},          {t.port("nl_axi_awvalid"), 1},
          {t.port("nl_axi_awaddr"), 0x20124}, {t.port("nl_axi_awid"), 11},
          {t.port("nl_axi_awlen"), 3},        {t.port("nl_axi_awsize"), 2},
          {t.port("nl_axi_awburst"), 1},      {t.port("nl_axi_awcache"), 7},
          {t.port("nl_axi_awprot"), 5},       {t.port("nl_axi_wvalid"), 1},
          {t.port("nl_axi_arvalid"), 1},      {t.port("nl_axi_araddr"), 0x10348},
          {t.port("nl_axi_arid"), 6},         {t.port("nl_axi_arlen"), 3},
          {t.port("nl_axi_arsize"), 1},       {t.port("nl_axi_arburst"), 2},
          {t.port("nl_axi_arcache"), 3},      {t.port("nl_axi_arprot"), 2}};
      return evaluate_cone(t.n.ir, t.driven(out), {}, ins);
    };
    for (const auto *out : {"nl_wreq_valid", "nl_wreq_address", "nl_wreq_length", "nl_wreq_size",
                            "nl_wreq_burst", "nl_wreq_cache", "nl_wreq_protection", "nl_wreq_id",
                            "nl_rreq_valid", "nl_rreq_address", "nl_rreq_length", "nl_rreq_size",
                            "nl_rreq_burst", "nl_rreq_cache", "nl_rreq_protection", "nl_rreq_id"})
      CHECK(eval_pair(sd, out) == eval_pair(cam, out));
  }
}

TEST_CASE("Extended ID matching keeps high-bit ordering keys distinct",
          "[multi-outstanding][id16-match]") {
  const auto t = tracked(16);
  for (const auto *prefix : {"wr", "rr"}) {
    const std::string p(prefix);
    const auto hit = t.n.bindings.at(p + ".id_hit").index;
    auto states = std::map<std::size_t, std::uint64_t>{{t.state(p + ".state"), 1},
                                                       {t.state(p + ".desc.id"), 0x80ff},
                                                       {t.state(p + ".i0.count"), 1},
                                                       {t.state(p + ".i0.id"), 0x00ff},
                                                       {t.state(p + ".i1.count"), 0}};
    INFO("ID_HIGH_KEY_FRESH " << prefix);
    CHECK(evaluate_cone(t.n.ir, hit, states) == 0U);
    states[t.state(p + ".i0.id")] = 0x80ff;
    CHECK(evaluate_cone(t.n.ir, hit, states) == 1U);
    states[t.state(p + ".i0.id")] = 0xffff;
    CHECK(evaluate_cone(t.n.ir, hit, states) == 0U);
  }
}

TEST_CASE("Target source indices extend a sixteen-bit ID to twenty-two bits",
          "[multi-outstanding][id16-match]") {
  Axi4OutletProfile p;
  p.name = "id22";
  p.id_bits = 16;
  p.source_bits = 7;
  p.max_outstanding = 4;
  for (unsigned source = 0; source < 64; ++source)
    p.id_sources.push_back(source);
  const auto h = lower_axi4_outlet(p);
  REQUIRE(h);
  REQUIRE(verify(h.value().ir));
  unsigned id_ports = 0;
  for (const auto &port : h.value().ir.ports)
    if (port.name == "nl_axi_awid" || port.name == "nl_axi_arid" || port.name == "nl_axi_bid" ||
        port.name == "nl_axi_rid") {
      CHECK(port.width == 22);
      ++id_ports;
    }
  CHECK(id_ports == 4);
  for (const auto *direction : {"w", "r"}) {
    CHECK(h.value().bindings.contains(std::string(direction) + ".slot3.id"));
    CHECK_FALSE(h.value().bindings.contains(std::string(direction) + ".slot4.id"));
  }
}

TEST_CASE("Target merge capacities share one plan and state budget", "[upsize-context]") {
  auto d = queued(false);
  d.transport->max_outstanding = 1;
  d.targets[0].data_width = 128;
  d.targets[0].max_outstanding = 4;
  const auto plain = public_artifacts(d);
  CHECK(plain.map["definition"]["outstanding"]["targets"]["t0"] == 4);
  CHECK(plain.map["definition"]["contract"]["target_outstanding"].contains("merge_contexts"));
  // A 64-bit source merges into the 128-bit target and is clamped to the 32-bit one.
  auto equal_target = d;
  equal_target.initiators[1].data_width = 64;
  equal_target.targets[1].max_outstanding = 4;
  const auto equal = public_artifacts(equal_target);
  CHECK(equal.map["definition"]["outstanding"]["targets"]["t1"] == 4);
  CHECK(equal.map["definition"]["endpoint_data_widths"]["initiators"]["s1"] == 64);
  for (unsigned bad : {0U, 17U}) {
    auto invalid = d;
    invalid.targets[0].max_outstanding = bad;
    CHECK(rejected_with(make_plan(invalid), "NCL_AXI4_CAPACITY"));
  }
  // Clock placement keeps the outlets' merge budgets.
  const auto clocked = public_artifacts(near_far(d));
  for (const auto *resource : {"burst_service/t0/write", "burst_service/t0/read",
                               "burst_service/t1/write", "burst_service/t1/read"})
    CHECK((*clocked.resource(resource))["payload_bits"] ==
          (*plain.resource(resource))["payload_bits"]);
}

TEST_CASE("A one-burst source staged B carries its WLAST poison", "[multi-outstanding]") {
  Axi4InitiatorProfile p;
  p.name = "q";
  p.id_bits = 2;
  p.source_bits = 2;
  p.transport_address_bits = 32;
  p.address_bits = 32;
  p.max_outstanding = 1;
  p.port_pipes = true;
  p.destinations = {{0x10000, 0x10000}};
  p.miss_destination = 0;
  auto lowered = lower_axi4_initiator(p);
  REQUIRE(lowered);
  const Tracked t{lowered.value()};
  const auto next = t.n.ir.states.at(t.state("wr.bresp")).next.index;
  const auto staged = [&](std::uint64_t poisoned) {
    return evaluate_cone(t.n.ir, next,
                         {{t.state("wr.state"), 2}, {t.state("wr.poisoned"), poisoned}},
                         {{t.port("nl_reset_n"), 1},
                          {t.port("nl_wrsp_valid"), 1},
                          {t.port("nl_wrsp_first"), 1},
                          {t.port("nl_wrsp_last"), 1},
                          {t.port("nl_axi_bready"), 1}});
  };
  CHECK(staged(0) == 0U);
  CHECK(staged(1) == 2U);
}

TEST_CASE("A committed upgrade drains before the next selection", "[multi-outstanding]") {
  Builder b;
  const auto clock = b.input("clk", 1, "domain:main", "clock");
  const auto reset = b.input("reset", 1, "domain:main", "reset_n");
  const auto zero = b.constant(1, 0), one = b.constant(1, 1);
  const std::vector<ValueId> live{one}, routes{zero}, finished{zero};
  const auto u =
      lower_upgrade_ledger(b, clock, reset, zero, one, zero, one, 0, live, routes, finished);
  std::map<std::size_t, std::uint64_t> words;
  for (std::size_t i = 0; i < b.ir.states.size(); ++i)
    words[i] = 0;
  words[b.ir.values[u.valid.index].state.index] = 1;
  words[b.ir.values[u.head_sent[0].index].state.index] = 1;
  words[b.ir.values[u.wanted[0].index].state.index] = 7;
  CHECK(evaluate_cone(b.ir, u.load.index, words) == 0U);
  CHECK(evaluate_cone(b.ir, u.sent.index, words) == 1U);
  const auto next = b.ir.states[b.ir.values[u.valid.index].state.index].next;
  CHECK(evaluate_cone(b.ir, next.index, words) == 0U);
}

TEST_CASE("Large AXI4 and AXI3 target capacities plan width conversion and splits",
          "[multi-outstanding]") {
  // Accept 32, 64 and 128 for AXI4 and AXI3 in planning.
  for (Protocol proto : {Protocol::Axi4, Protocol::Axi3}) {
    for (unsigned cap : {32U, 64U, 128U}) {
      auto d = funnel();
      set_protocol(d.targets[0], proto);
      d.targets[0].max_outstanding = cap;
      if (proto == Protocol::Axi3)
        d.targets[0].len_width = 4;
      auto plan = build_network_plan(d);
      REQUIRE(plan);
      const auto ti = plan.value().target_index("bank0");
      const auto &tp = plan.value().targets[ti];
      CHECK(tp.outstanding == cap);
      CHECK(compact_axi_target(tp));
      CHECK_FALSE(aligns_wrap_reads(plan.value(), ti));
      CHECK_FALSE(tp.upsize.has_value());
      CHECK_FALSE(tp.fused_merge);
      if (proto == Protocol::Axi3)
        CHECK(tp.axi_len_bits == 4U);
    }
  }
  // Reject non-power-of-two and out-of-range values for AXI4 and AXI3.
  for (Protocol proto : {Protocol::Axi4, Protocol::Axi3}) {
    for (unsigned bad : {17U, 31U, 48U, 96U, 256U}) {
      auto d = funnel();
      set_protocol(d.targets[0], proto);
      d.targets[0].max_outstanding = bad;
      if (proto == Protocol::Axi3)
        d.targets[0].len_width = 4;
      rejected(make_plan(d), "NCL_AXI4_CAPACITY", "targets[0].max_outstanding");
    }
  }
  // Reject AXI5, ACE5-Lite, TileLink and pipelined Wishbone above 16.
  for (Protocol proto : {Protocol::Axi5, Protocol::Ace5Lite}) {
    auto d = funnel();
    set_protocol(d.targets[0], proto);
    d.targets[0].max_outstanding = 32;
    rejected(make_plan(d), "NCL_AXI4_CAPACITY", "targets[0].max_outstanding");
  }
  {
    auto d = funnel();
    set_protocol(d.targets[0], Protocol::TlUh);
    d.targets[0].attributes.reset();
    d.targets[0].max_outstanding = 32;
    rejected(make_plan(d), "NCL_TILELINK_PROFILE", "targets[0].max_outstanding");
  }
  {
    auto d = funnel();
    set_protocol(d.targets[0], Protocol::Wishbone);
    d.targets[0].cycles = WishboneCycles::Pipelined;
    d.targets[0].max_outstanding = 32;
    rejected(make_plan(d), "NCL_AXI4_CAPACITY", "targets[0].max_outstanding");
  }
  // A single-entry target and a row table release capacity on different cycles.
  {
    auto d = funnel();
    d.targets[0].max_outstanding = 32;
    d.targets[1].max_outstanding = 1;
    const auto generated = generate(d);
    REQUIRE(generated);
    const auto map = map_of(generated.value());
    const auto artifact = std::ranges::find_if(
        generated.value(), [](const auto &a) { return a.path.ends_with(".bundle.json"); });
    REQUIRE(artifact != generated.value().end());
    const auto bundle = nlohmann::json::parse(artifact->text);
    const auto &pool = map.at("definition").at("contract").at("target_outstanding");
    CHECK(pool == bundle.at("definition").at("contract").at("target_outstanding"));
    CHECK(pool.at("pool").get<std::string>().starts_with(
        "normal_single_entry_on_final_response_multi_entry_cycle_after_final_response"));
    const auto &targets = pool.at("targets");
    CHECK(targets.at("bank0").at("release") == "cycle_after_final_response");
    CHECK(targets.at("bank1").at("release") == "on_final_response");
  }
  // capacity_split validation errors.
  {
    auto d = funnel();
    d.targets[0].max_outstanding = 32;
    d.targets[0].capacity_split = TargetCapacitySplit{0, 32};
    rejected(make_plan(d), "NCL_AXI4_CAPACITY", "targets[0].capacity_split");
    d.targets[0].capacity_split = TargetCapacitySplit{32, 0};
    rejected(make_plan(d), "NCL_AXI4_CAPACITY", "targets[0].capacity_split");
    d.targets[0].capacity_split = TargetCapacitySplit{16, 15};
    rejected(make_plan(d), "NCL_AXI4_CAPACITY", "targets[0].capacity_split");
    d.targets[0].max_outstanding = 1;
    d.targets[0].capacity_split = TargetCapacitySplit{1, 0};
    rejected(make_plan(d), "NCL_AXI4_CAPACITY", "targets[0].capacity_split");
    d.targets[0].max_outstanding = 16;
    set_protocol(d.targets[0], Protocol::Axi5);
    d.targets[0].capacity_split = TargetCapacitySplit{8, 8};
    rejected(make_plan(d), "NCL_AXI4_CAPACITY", "targets[0].capacity_split");
    for (Access access : {Access::ReadOnly, Access::WriteOnly}) {
      auto ro = funnel();
      ro.targets[0].max_outstanding = 32;
      ro.targets[0].access = access;
      ro.targets[0].capacity_split = TargetCapacitySplit{16, 16};
      rejected(make_plan(ro), "NCL_AXI4_CAPACITY", "targets[0].capacity_split");
    }
  }
  // Same-width wide compact targets skip upsize even with transport_word_bytes: 32.
  for (const auto &[width, expected_cursor] :
       std::array<std::pair<unsigned, unsigned>, 3>{{{256, 0}, {512, 6}, {1024, 7}}}) {
    auto d = funnel();
    d.initiators.resize(1);
    d.targets.resize(1);
    d.initiators[0].data_width = width;
    d.targets[0].data_width = width;
    d.targets[0].max_outstanding = 64;
    d.transport->data_width.reset();
    d.transport->transport_word_bytes = 32;
    const auto plan = build_network_plan(d);
    REQUIRE(plan);
    const auto ti = plan.value().target_index("bank0");
    const auto &tp = plan.value().targets[ti];
    CHECK(plan.value().per_target);
    CHECK_FALSE(upsize_targets(plan.value()).contains("bank0"));
    CHECK_FALSE(tp.upsize.has_value());
    CHECK_FALSE(tp.fused_merge);
    const auto prof = axi4_outlet_profile(plan.value(), ti);
    CHECK(prof.compact_rows);
    CHECK_FALSE(prof.merged);
    CHECK_FALSE(prof.fused_merge);
    CHECK(prof.read_cursor_bits == expected_cursor);
    CHECK(prof.write_address_bits == 0U);
  }
  // A clamped wide initiator also requires low read cursor bits at same-width targets it reaches.
  {
    auto d = funnel();
    d.initiators.resize(1);
    d.initiators[0].data_width = 256;
    d.targets[0].data_width = 256;
    d.targets[0].max_outstanding = 64;
    d.targets[1].data_width = 32;
    d.transport->data_width.reset();
    d.transport->transport_word_bytes = 32;
    const auto plan = build_network_plan(d);
    REQUIRE(plan);
    const auto ti = plan.value().target_index("bank0");
    const auto prof = axi4_outlet_profile(plan.value(), ti);
    CHECK_FALSE(prof.fused_merge);
    CHECK(prof.read_cursor_bits == 5U);
  }
  // Mixed-source and true cross-width narrow->wide compact targets plan fused merge; wide->narrow
  // keeps clamp_lw cursor bits without merge.
  {
    auto d = funnel();
    d.initiators[0].data_width = 128;
    d.initiators[1].data_width = 256;
    d.targets[0].data_width = 256;
    d.targets[0].max_outstanding = 64;
    d.transport->data_width.reset();
    d.transport->transport_word_bytes = 32;
    const auto plan = build_network_plan(d);
    REQUIRE(plan);
    const auto ti = plan.value().target_index("bank0");
    CHECK(upsize_targets(plan.value()).contains("bank0"));
    CHECK_FALSE(plan.value().targets[ti].upsize.has_value());
    CHECK(plan.value().targets[ti].fused_merge);
    const auto prof = axi4_outlet_profile(plan.value(), ti);
    CHECK(prof.compact_rows);
    CHECK(prof.fused_merge);
    CHECK_FALSE(prof.merged);
    CHECK(prof.read_cursor_bits == 5U);
  }
  {
    auto d = funnel();
    d.initiators.resize(1);
    d.initiators[0].data_width = 1024;
    d.targets[0].data_width = 256;
    d.targets[0].max_outstanding = 32;
    d.transport->data_width.reset();
    d.transport->transport_word_bytes = 32;
    const auto plan = build_network_plan(d);
    REQUIRE(plan);
    const auto ti = plan.value().target_index("bank0");
    CHECK_FALSE(plan.value().targets[ti].fused_merge);
    const auto prof = axi4_outlet_profile(plan.value(), ti);
    CHECK(prof.read_cursor_bits == 7U);
  }
  // Parse and generate a target with separate 40-read and 24-write quotas.
  const std::string yaml = R"(
schema_version: 10
name: large_cap_unit
address_width: 32
arbitration: {policy: round_robin}
reset_ports: [{name: reset_n}]
test_ports: [{name: test}]
clock_domains: [{name: main, clock_port: clk, reset_port: reset_n, test_port: test}]
read_write: separate
transport: {data_width: 64}
initiators:
  - {name: s0, clock_domain: main, protocol: axi4, data_width: 64, id_width: 4, len_width: 8, max_outstanding: 32}
  - {name: s1, clock_domain: main, protocol: axi4, data_width: 64, id_width: 4, len_width: 8, max_outstanding: 32}
targets:
  - name: t0
    clock_domain: main
    protocol: axi4
    data_width: 64
    attributes: amba
    id_width: 3
    id_policy: pooled
    len_width: 8
    max_outstanding: 64
    capacity_split: {reads: 40, writes: 24}
    mappings: [{base: '0x0', size: '0x10000'}]
connectivity: all
output: {backend: verilog, language: verilog_2001}
)";
  const auto loaded = config::parse(yaml);
  REQUIRE(loaded);
  REQUIRE(loaded.value().definition.targets[0].capacity_split.has_value());
  CHECK(loaded.value().definition.targets[0].capacity_split->reads == 40U);
  CHECK(loaded.value().definition.targets[0].capacity_split->writes == 24U);
  const auto planned = build_network_plan(loaded.value().definition);
  REQUIRE(planned);
  CHECK(planned.value().target("t0").capacity_split == TargetCapacitySplit{40, 24});
  const auto generated = generate(loaded.value().definition);
  REQUIRE(generated);
  const auto gen_map = map_of(generated.value());
  CHECK(gen_map["definition"]["contract"]["target_outstanding"]["split"] ==
        "targets_with_capacity_split_reserve_reads_and_writes_in_separate_counters_and_row_tables_"
        "without_turn_rule");
  const auto &target = gen_map["definition"]["contract"]["target_outstanding"]["targets"]["t0"];
  CHECK(target["layout"] == "row_table");
  CHECK(target["read_slots"] == 40);
  CHECK(target["write_slots"] == 24);
  CHECK_FALSE(target.contains("shared_slots"));
  const auto &split_plan = planned.value();
  const auto &split_target = split_plan.target("t0");
  const bool keyed = joined_target(split_plan, split_target);
  CHECK(target["local_read_ar_wait"] == (keyed ? "same_target_ID" : "all_later_AR"));
  const auto &id_port = gen_map["definition"]["target_ids"]["ports"]["t0"];
  CHECK(id_port["read_slots"] == 8);
  CHECK(id_port["write_slots"] == 8);
  // Cross-width fused merge lowers directly inside the compact outlet without a standalone upsizer.
  {
    auto d = funnel();
    d.initiators[0].data_width = 128;
    d.initiators[1].data_width = 256;
    d.targets[0].data_width = 256;
    d.targets[0].max_outstanding = 64;
    d.transport->data_width.reset();
    d.transport->transport_word_bytes = 32;
    const auto g_fused = generate(d);
    REQUIRE(g_fused);
    const auto m_fused = map_of(g_fused.value());
    CHECK(m_fused["definition"]["contract"]["endpoint_widths"]["narrow_to_wide"] ==
          "planned_mergers_pack_eligible_INCR_and_WRAP_shapes_for_any_AxCACHE_fused_unaligned_"
          "multiword_WRAP_reads_keep_native_shape");
    for (const auto &entry : m_fused["network"]["storage"])
      CHECK(entry["resource"].get<std::string>().find("upsize") == std::string::npos);
  }
  // A same-width legacy target can use source-side packing and report no outlet merge contexts.
  {
    auto d16 = funnel();
    d16.initiators.resize(1);
    d16.targets.resize(1);
    d16.initiators[0].data_width = 256;
    d16.targets[0].data_width = 256;
    d16.targets[0].max_outstanding = 16;
    d16.transport->data_width.reset();
    d16.transport->transport_word_bytes = 32;
    const auto g16 = generate(d16);
    REQUIRE(g16);
    const auto map16 = map_of(g16.value());
    CHECK_FALSE(map16["definition"]["contract"]["endpoint_widths"].contains("narrow_to_wide"));
    CHECK_FALSE(map16["definition"]["contract"]["target_outstanding"].contains("merge_contexts"));
    CHECK(map16["definition"]["contract"]["target_outstanding"]["local_completion"] ==
          "window_decode_misses_answer_DECERR_writes_before_any_later_write_of_the_same_"
          "target_ID_reads_after_earlier_issued_reads_are_received_and_earlier_"
          "local_reads_complete");
    CHECK_FALSE(map16["definition"]["contract"]["target_outstanding"].contains("split"));

    d16.transport->transport_word_bytes = 8;
    const auto narrow = build_network_plan(d16);
    REQUIRE(narrow);
    CHECK(narrow.value().targets.front().upsize.has_value());

    d16.transport->transport_word_bytes = 32;
    d16.initiators[0].max_outstanding = 16;
    const auto concurrent = build_network_plan(d16);
    REQUIRE(concurrent);
    CHECK(concurrent.value().targets.front().upsize.has_value());
  }
}

TEST_CASE("Target width merge contracts follow the generated outlet layouts",
          "[multi-outstanding]") {
  for (unsigned variant = 0; variant < 3; ++variant) {
    auto d = funnel();
    d.initiators[0].data_width = 128;
    d.initiators[1].data_width = 256;
    d.targets[0].data_width = 256;
    d.targets[0].max_outstanding = 64;
    d.transport->data_width.reset();
    d.transport->transport_word_bytes = 32;
    if (variant == 1)
      d.targets[0].capacity_split = TargetCapacitySplit{40, 24};
    if (variant == 2) {
      d.targets[1].data_width = 256;
      d.targets[1].max_outstanding = 16;
    } else {
      d.targets.resize(1);
    }
    const auto generated = generate(d);
    REQUIRE(generated);
    const auto map = map_of(generated.value());
    const auto bundle = nlohmann::json::parse(artifact_text(generated.value(), ".bundle.json"));
    const auto &pool = map["definition"]["contract"]["target_outstanding"];
    CHECK(bundle["definition"]["contract"]["target_outstanding"] == pool);
    CHECK_FALSE(pool.contains("merge_contexts"));
    const auto &rows = pool["targets"]["bank0"];
    CHECK(rows["layout"] == "row_table");
    CHECK(rows["width_merge"] == "in_row_table");
    CHECK(rows["read_response_words"] == 2);
    CHECK_FALSE(rows.contains("read_merge_contexts"));
    if (variant == 1) {
      CHECK(rows["read_slots"] == 40);
      CHECK(rows["write_slots"] == 24);
      CHECK_FALSE(rows.contains("shared_slots"));
    } else {
      CHECK(rows["shared_slots"] == 64);
    }
    if (variant == 2) {
      const auto &slots = pool["targets"]["bank1"];
      CHECK(slots["layout"] == "slot_table");
      CHECK(slots["width_merge"] == "standalone");
      CHECK(slots["read_merge_contexts"] == 16);
      CHECK(slots["write_merge_contexts"] == 16);
      CHECK(slots["local_read_ar_wait"] == "none");
    }
  }
}

TEST_CASE("Compact row table lowers same-width large and split targets", "[multi-outstanding]") {
  // Large shared pools at K = 32, 64, 128 across same-width 64/256/512/1024-bit targets.
  for (const auto &[width, cap] : std::array<std::pair<unsigned, unsigned>, 5>{
           {{64, 32}, {256, 32}, {256, 64}, {512, 64}, {1024, 128}}}) {
    auto d = funnel();
    d.initiators.resize(1);
    d.targets.resize(1);
    d.initiators[0].data_width = width;
    d.targets[0].data_width = width;
    d.targets[0].max_outstanding = cap;
    d.transport->data_width.reset();
    d.transport->transport_word_bytes = 32;
    const auto g = generate(d);
    INFO("width=" << width << " cap=" << cap);
    REQUIRE(g);
  }
  // Split pools including R/W=1 and non-power-of-2 splits on K=2, 3, 16, 32, 64, 128.
  for (const auto &[cap, r, w] : std::array<std::tuple<unsigned, unsigned, unsigned>, 6>{
           {{2, 1, 1}, {3, 2, 1}, {16, 10, 6}, {32, 20, 12}, {64, 40, 24}, {128, 96, 32}}}) {
    auto d = funnel();
    d.targets.resize(1);
    d.targets[0].max_outstanding = cap;
    d.targets[0].capacity_split = TargetCapacitySplit{r, w};
    const auto g = generate(d);
    INFO("cap=" << cap << " r=" << r << " w=" << w);
    REQUIRE(g);
  }
  // Pooled target IDs, read-only/write-only, separate read/write, response_direct, granules,
  // exclusive Target/Network, AXI3, timeout error/report, flows > 1, and clock gating modes.
  {
    auto d = funnel();
    d.targets.resize(1);
    d.targets[0].max_outstanding = 64;
    d.targets[0].id_width = 3;
    d.targets[0].id_policy = TargetIdPolicy::Pooled;
    d.read_write = ReadWritePaths::Separate;
    REQUIRE(generate(d));
  }
  for (const Access access : {Access::ReadOnly, Access::WriteOnly}) {
    auto d = funnel();
    d.targets.resize(1);
    d.targets[0].max_outstanding = 32;
    d.targets[0].access = access;
    REQUIRE(generate(d));
  }
  auto must_generate = [](const Definition &d, const char *label) {
    const auto g = generate(d);
    const std::string diag = g ? std::string{}
                               : std::string(label) + ": " + g.diagnostics().front().code + " [" +
                                     g.diagnostics().front().field +
                                     "]: " + g.diagnostics().front().message;
    INFO(diag);
    REQUIRE(g);
  };
  {
    auto d = funnel();
    d.targets.resize(1);
    d.transport.reset();
    d.targets[0].max_outstanding = 32;
    d.targets[0].read_interleaving_disabled = true;
    must_generate(d, "response_direct");
    d.targets[0].read_interleaving_disabled = false;
    d.targets[0].read_block_words = 2;
    must_generate(d, "read_block_words_2");
    d.targets[0].read_block_words = 4;
    must_generate(d, "read_block_words_4");
  }
  {
    auto d = funnel();
    d.targets.resize(1);
    d.targets[0].max_outstanding = 32;
    d.targets[0].id_width = 0; // Non-interleaving (merger_hints)
    must_generate(d, "non_interleave");
  }
  {
    auto d = funnel();
    d.targets.resize(1);
    d.targets[0].max_outstanding = 32;
    d.targets[0].protocol = Protocol::Axi3;
    d.targets[0].len_width = 4;
    must_generate(d, "axi3");
  }
  for (const ExclusiveAccess mode : {ExclusiveAccess::Target, ExclusiveAccess::Network}) {
    auto d = funnel();
    d.targets.resize(1);
    d.targets[0].max_outstanding = 32;
    d.targets[0].id_width = 4;
    d.targets[0].exclusive = mode;
    if (mode == ExclusiveAccess::Target) {
      owner_flag(d, d.targets[0]);
    } else {
      d.targets[0].exclusive_monitor = ExclusiveMonitorOptions{4, 8};
    }
    must_generate(d, mode == ExclusiveAccess::Target ? "excl_target" : "excl_network");
  }
  for (const TimeoutAction action : {TimeoutAction::Error, TimeoutAction::Report}) {
    auto d = funnel();
    d.targets.resize(1);
    d.targets[0].max_outstanding = 32;
    d.targets[0].timeout = TargetTimeout{32, action};
    must_generate(d, action == TimeoutAction::Error ? "timeout_error" : "timeout_report");
  }
  {
    auto d = funnel();
    d.targets.resize(1);
    d.targets[0].max_outstanding = 32;
    d.targets[0].id_width = 4;
    d.targets[0].flows = 2;
    d.targets[0].mappings = {
        AddressMapping{.base = 0x0000'0000ULL, .size = 0x0000'1000ULL, .flow = 0},
        AddressMapping{.base = 0x0000'1000ULL,
                       .size = 0x0000'1000ULL,
                       .local_address = 0x0000'1000ULL,
                       .flow = 1},
    };
    must_generate(d, "flows_2_shared");
    d.read_write = ReadWritePaths::Separate;
    must_generate(d, "flows_2_separate");
  }
  for (const bool single_gate : {false, true}) {
    auto d = funnel();
    d.targets.resize(1);
    d.targets[0].max_outstanding = 32;
    d.clock_gating = true;
    d.clock_domains[0].gated = true;
    d.targets[0].clock_gating = EndpointClockGates{.single_gate = single_gate};
    must_generate(d, single_gate ? "single_gate" : "dual_gate");
  }
}

TEST_CASE("Compact row table fuses target width conversion state", "[multi-outstanding]") {
  auto must_generate = [](const Definition &d, const char *label) {
    const auto g = generate(d);
    const std::string diag = g ? std::string{}
                               : std::string(label) + ": " + g.diagnostics().front().code + " [" +
                                     g.diagnostics().front().field +
                                     "]: " + g.diagnostics().front().message;
    INFO(diag);
    REQUIRE(g);
  };

  // Cross-width fused merge across K = 32, 64, 128 and width ratios 128->256, 64->256, 256->1024,
  // plus 512/1024-bit targets over a 32-byte transport word.
  for (const auto &[src_w, dst_w, twb, cap] :
       std::array<std::tuple<unsigned, unsigned, unsigned, unsigned>, 7>{{{128, 256, 32, 32},
                                                                          {128, 256, 32, 64},
                                                                          {128, 256, 32, 128},
                                                                          {128, 256, 16, 64},
                                                                          {64, 256, 32, 64},
                                                                          {256, 1024, 32, 64},
                                                                          {512, 512, 32, 128}}}) {
    auto d = funnel();
    d.initiators.resize(1);
    d.targets.resize(1);
    d.initiators[0].data_width = src_w;
    d.targets[0].data_width = dst_w;
    d.targets[0].max_outstanding = cap;
    d.transport->data_width.reset();
    d.transport->transport_word_bytes = twb;
    must_generate(d, "cross_width_matrix");
  }

  // P > 5 target ID width falls back cleanly from keyed-opt to per-row progress & popcount.
  for (const unsigned src_w : {256U, 128U}) {
    auto d = funnel();
    d.initiators.resize(1);
    d.targets.resize(1);
    d.initiators[0].data_width = src_w;
    d.initiators[0].id_width = 6;
    d.targets[0].data_width = 256;
    d.targets[0].id_width = 6;
    d.targets[0].max_outstanding = 64;
    d.transport->data_width.reset();
    d.transport->transport_word_bytes = 32;
    must_generate(d, src_w == 256 ? "p6_same_width" : "p6_cross_width");
  }

  // Split pool, pooled ID, mixed sources, exclusive, timeout and clock gating on fused cross-width.
  {
    auto d = funnel();
    d.initiators[0].data_width = 128;
    d.initiators[1].data_width = 256;
    d.targets.resize(1);
    d.targets[0].data_width = 256;
    d.targets[0].max_outstanding = 64;
    d.targets[0].capacity_split = TargetCapacitySplit{40, 24};
    d.transport->data_width.reset();
    d.transport->transport_word_bytes = 32;
    must_generate(d, "fused_split_mixed");

    d.targets[0].capacity_split.reset();
    d.targets[0].id_width = 3;
    d.targets[0].id_policy = TargetIdPolicy::Pooled;
    d.read_write = ReadWritePaths::Separate;
    must_generate(d, "fused_pooled_separate");
  }
  for (const ExclusiveAccess mode : {ExclusiveAccess::Target, ExclusiveAccess::Network}) {
    auto d = funnel();
    d.initiators.resize(1);
    d.targets.resize(1);
    d.initiators[0].data_width = 128;
    d.targets[0].data_width = 256;
    d.targets[0].max_outstanding = 32;
    d.targets[0].id_width = 4;
    d.targets[0].exclusive = mode;
    d.targets[0].timeout = TargetTimeout{32, TimeoutAction::Error};
    d.transport->data_width.reset();
    d.transport->transport_word_bytes = 32;
    if (mode == ExclusiveAccess::Target) {
      owner_flag(d, d.targets[0]);
    } else {
      d.targets[0].exclusive_monitor = ExclusiveMonitorOptions{4, 8};
    }
    must_generate(d, mode == ExclusiveAccess::Target ? "fused_excl_target" : "fused_excl_net");
  }
  for (const bool single_gate : {false, true}) {
    auto d = funnel();
    d.initiators.resize(1);
    d.targets.resize(1);
    d.initiators[0].data_width = 128;
    d.targets[0].data_width = 256;
    d.targets[0].max_outstanding = 32;
    d.transport->data_width.reset();
    d.transport->transport_word_bytes = 32;
    d.clock_gating = true;
    d.clock_domains[0].gated = true;
    d.targets[0].clock_gating = EndpointClockGates{.single_gate = single_gate};
    must_generate(d, single_gate ? "fused_single_gate" : "fused_dual_gate");
  }
}
