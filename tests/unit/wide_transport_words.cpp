#include "core/exchange_composition.hpp"
#include "core/network_plan.hpp"
#include "core/network_plan_profiles.hpp"
#include "core/path_report.hpp"
#include "core/width_adapter.hpp"
#include <algorithm>
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>
#include <nocloom/config.hpp>
#include <nocloom/generation.hpp>
#include <string>
#include <vector>

using namespace nocloom;
using namespace nocloom::detail;
using Json = nlohmann::json;

namespace {
Definition two_node_axi4(unsigned init_bits = 1024, unsigned tgt_bits = 1024,
                         unsigned node0_word = 128, unsigned node1_word = 64,
                         std::optional<unsigned> link_word = std::nullopt) {
  Definition d;
  d.schema_version = 10;
  d.name = "wide_graph";
  d.arbitration = ArbitrationPolicy::RoundRobin;
  d.reset_ports = {{"reset_n"}};
  d.test_ports = {{"test"}};
  d.clock_domains = {{"main", "clk_main", "reset_n", "test"}};
  Initiator s0{"s0", "main"};
  s0.protocol = Protocol::Axi4;
  s0.data_width = init_bits;
  s0.id_width = 4;
  s0.len_width = 4;
  Target t0{"t0", "main", {{0, 65536}}};
  t0.protocol = Protocol::Axi4;
  t0.data_width = tgt_bits;
  t0.id_width = 4;
  t0.len_width = 4;
  t0.attributes = TargetAttributes::amba();
  d.initiators = {s0};
  d.targets = {t0};
  d.connectivity = Connectivity{.all = true};
  ExchangeGraph req;
  req.nodes = {{.name = "a", .transport_word_bytes = node0_word},
               {.name = "b", .transport_word_bytes = node1_word}};
  req.links = {{.from = "a", .to = "b", .transport_word_bytes = link_word}};
  req.entries = {{"s0", "a"}};
  req.exits = {{"t0", "b"}};
  ExchangeGraph rsp;
  rsp.nodes = {{.name = "p", .transport_word_bytes = node1_word},
               {.name = "q", .transport_word_bytes = node0_word}};
  rsp.links = {{.from = "p", .to = "q", .transport_word_bytes = link_word}};
  rsp.entries = {{"t0", "p"}};
  rsp.exits = {{"s0", "q"}};
  d.topology = ExchangeTopology{.request = req, .response = rsp};
  return d;
}

Definition single_switch_axi4(unsigned init_bits = 512, unsigned tgt_bits = 512,
                              std::optional<unsigned> word = std::nullopt) {
  Definition d;
  d.schema_version = 10;
  d.name = "wide_single";
  d.arbitration = ArbitrationPolicy::RoundRobin;
  d.reset_ports = {{"reset_n"}};
  d.test_ports = {{"test"}};
  d.clock_domains = {{"main", "clk_main", "reset_n", "test"}};
  Initiator s0{"s0", "main"};
  s0.protocol = Protocol::Axi4;
  s0.data_width = init_bits;
  s0.id_width = 4;
  s0.len_width = 4;
  Target t0{"t0", "main", {{0, 65536}}};
  t0.protocol = Protocol::Axi4;
  t0.data_width = tgt_bits;
  t0.id_width = 4;
  t0.len_width = 4;
  t0.attributes = TargetAttributes::amba();
  d.initiators = {s0};
  d.targets = {t0};
  d.connectivity = Connectivity{.all = true};
  if (word)
    d.transport = TransportOptions{.transport_word_bytes = word};
  return d;
}

bool has_code(const std::vector<Diagnostic> &diags, const std::string &code) {
  return std::ranges::any_of(diags, [&](const Diagnostic &x) { return x.code == code; });
}

std::string diag_summary(const std::vector<Diagnostic> &diags) {
  std::string out;
  for (const auto &x : diags)
    out += x.code + " (" + x.field + "): " + x.message + "\n";
  return out;
}

template <typename R> void require_ok(const R &r) {
  INFO(diag_summary(r.diagnostics()));
  REQUIRE(static_cast<bool>(r));
}

void configure_non_axi4_initiator(Initiator &s, Protocol p) {
  s.protocol = p;
  s.id_width = std::nullopt;
  s.len_width = std::nullopt;
  s.data_width = 32;
  if (p == Protocol::Wishbone) {
    s.address_unit = AddressUnit::Byte;
    s.cycles = WishboneCycles::Classic;
  } else if (p == Protocol::Axi5 || p == Protocol::Ace5Lite) {
    s.id_width = 4;
    s.len_width = 4;
    s.data_width = 64;
  }
}

void configure_non_axi4_target(Target &t, Protocol p) {
  t.protocol = p;
  t.id_width = std::nullopt;
  t.len_width = std::nullopt;
  t.data_width = 32;
  t.attributes = std::nullopt;
  if (p == Protocol::Axi4Lite || p == Protocol::AhbLite || p == Protocol::Ahb5 ||
      p == Protocol::Apb4 || p == Protocol::Apb5) {
    t.attributes = TargetAttributes::amba();
  } else if (p == Protocol::Wishbone) {
    t.address_unit = AddressUnit::Byte;
    t.cycles = WishboneCycles::Classic;
  } else if (p == Protocol::Axi5 || p == Protocol::Ace5Lite) {
    t.id_width = 4;
    t.len_width = 4;
    t.data_width = 64;
    t.attributes = TargetAttributes::amba();
  }
}
} // namespace

TEST_CASE("Transport words accept 4 through 128 bytes and reject others",
          "[wide-transport-words]") {
  for (unsigned word : {4U, 8U, 16U, 32U, 64U, 128U}) {
    auto d = single_switch_axi4(512, 512, word);
    REQUIRE(validate(d));
    auto g = two_node_axi4(1024, 1024, word, word, word);
    REQUIRE(validate(g));
  }
  for (unsigned bad : {0U, 2U, 3U, 48U, 96U, 256U}) {
    auto d = single_switch_axi4(512, 512, bad);
    auto v = validate(d);
    REQUIRE(!v);
    CHECK(has_code(v.diagnostics(), "NCL_AXI4_TRANSPORT_WORD"));

    auto gn = two_node_axi4(1024, 1024, bad, 64);
    auto vn = validate(gn);
    REQUIRE(!vn);
    CHECK(has_code(vn.diagnostics(), "NCL_AXI4_EXCHANGE_PROFILE"));

    auto gl = two_node_axi4(1024, 1024, 128, 64, bad);
    auto vl = validate(gl);
    REQUIRE(!vl);
    CHECK(has_code(vl.diagnostics(), "NCL_AXI4_EXCHANGE_PROFILE"));
  }
}

TEST_CASE("Stage lists and link timing spans accept 64 and 128 byte positions",
          "[wide-transport-words]") {
  auto d = two_node_axi4(1024, 1024, 128, 32);
  d.topology->request.links[0].stages = {
      {.side = LinkSide::Sender, .word_bytes = 128, .pipes = {{PipeSlice::Forward}}},
      {.side = LinkSide::Sender, .word_bytes = 64, .pipes = {{PipeSlice::Full}}},
      {.side = LinkSide::Sender, .word_bytes = 32, .pipes = {{PipeSlice::Half}}},
  };
  LinkTiming timing;
  timing.periods = {{"main", 1000}};
  timing.stage = {.launch_ps = 50, .capture_ps = 50, .forward_pass_ps = 50, .ready_pass_ps = 50};
  LinkDelays link_t;
  link_t.graph = LinkGraph::Request;
  link_t.from = "a";
  link_t.to = "b";
  link_t.spans = {
      {.side = LinkSide::Sender,
       .word_bytes = 128,
       .forward_ps = 350,
       .ready_ps = 250,
       .turn_ps = 100},
      {.side = LinkSide::Sender,
       .word_bytes = 64,
       .forward_ps = 350,
       .ready_ps = 250,
       .turn_ps = 100},
      {.side = LinkSide::Sender, .word_bytes = 32, .forward_ps = 350, .ready_ps = 350},
  };
  link_t.allowances = {
      .sender = {.forward_ps = 600, .ready_ps = 600, .return_ps = 600},
      .receiver = {.forward_ps = 600, .ready_ps = 600},
      .through = {.forward_ps = 900, .ready_ps = 900},
  };
  timing.links = {link_t};
  d.link_timing = timing;
  require_ok(validate(d));
  auto np = build_network_plan(d);
  require_ok(np);
  auto report = detail::path_report(np.value(), d);
  require_ok(report);
  auto pub_plan = make_plan(d);
  require_ok(pub_plan);
  auto plan_stages = plan_link_stages(pub_plan.value());
  require_ok(plan_stages);

  auto bad_stage = two_node_axi4(1024, 1024, 128, 32);
  bad_stage.topology->request.links[0].stages = {
      {.side = LinkSide::Sender, .word_bytes = 256, .pipes = {{PipeSlice::Forward}}}};
  auto vs = validate(bad_stage);
  REQUIRE(!vs);
  CHECK(has_code(vs.diagnostics(), "NCL_LINK_STAGE_POSITION"));

  auto bad_span = d;
  bad_span.link_timing->links[0].spans[0].word_bytes = 256;
  auto vt = validate(bad_span);
  REQUIRE(!vt);
  CHECK(has_code(vt.diagnostics(), "NCL_LINK_TIMING"));
}

TEST_CASE("Occupancy width tracks the widest transport word and default word stays capped at 32",
          "[wide-transport-words]") {
  // Default word stays min(burst_data_bits / 8, 32) even with 512-bit or 1024-bit endpoints.
  for (unsigned ep_bits : {32U, 64U, 512U, 1024U}) {
    auto d = single_switch_axi4(ep_bits, ep_bits, std::nullopt);
    auto plan = build_network_plan(d);
    REQUIRE(plan);
    CHECK(plan.value().transport_word_bytes <= 32U);
    CHECK(plan.value().transport_word_bytes == std::min(plan.value().burst_data_bits / 8, 32U));
  }
  // Narrow endpoints on 32-, 64- and 128-byte switch words get 6, 7 and 8 occupancy bits.
  for (const auto &[word, expected_bits] :
       std::vector<std::pair<unsigned, unsigned>>{{32, 6}, {64, 7}, {128, 8}}) {
    auto d = single_switch_axi4(32, 32, word);
    auto plan = build_network_plan(d);
    REQUIRE(plan);
    CHECK(plan.value().occupancy_bits == expected_bits);
    auto out = generate(d);
    REQUIRE(out);
  }
  // Explicit 128-byte link word between 32-byte nodes also widens occupancy to 8 bits.
  auto link_wide = two_node_axi4(32, 32, 32, 32, 128);
  auto plan = build_network_plan(link_wide);
  REQUIRE(plan);
  CHECK(plan.value().occupancy_bits == 8U);
  REQUIRE(generate(link_wide));
}

TEST_CASE("Direct attachments to 64 and 128 byte nodes accept AXI4 and AXI3 only",
          "[wide-transport-words]") {
  // AXI3 initiator and target on 128-byte nodes succeed.
  {
    auto d = two_node_axi4(64, 64, 128, 64);
    d.initiators[0].protocol = Protocol::Axi3;
    d.targets[0].protocol = Protocol::Axi3;
    REQUIRE(validate(d));
    REQUIRE(generate(d));
  }
  // Narrow AXI4 endpoints on 64 and 128 byte nodes succeed.
  {
    auto d = two_node_axi4(32, 32, 128, 64);
    REQUIRE(validate(d));
    REQUIRE(generate(d));
  }
  // Direct attachment of non-AXI4/AXI3 initiators to 64 or 128 byte nodes is rejected.
  for (Protocol proto :
       {Protocol::Axi4Lite, Protocol::Apb4, Protocol::Apb5, Protocol::AhbLite, Protocol::Ahb5,
        Protocol::Wishbone, Protocol::TlUl, Protocol::TlUh, Protocol::Axi5, Protocol::Ace5Lite}) {
    auto d = two_node_axi4(32, 32, 128, 32);
    configure_non_axi4_initiator(d.initiators[0], proto);
    auto v = validate(d);
    REQUIRE(!v);
    CHECK(has_code(v.diagnostics(), "NCL_TRANSPORT_WORD_COMBINATION"));
  }
  // Direct attachment of non-AXI4/AXI3 targets to 64 or 128 byte nodes is rejected.
  for (Protocol proto :
       {Protocol::Axi4Lite, Protocol::Apb4, Protocol::Apb5, Protocol::AhbLite, Protocol::Ahb5,
        Protocol::Wishbone, Protocol::TlUl, Protocol::TlUh, Protocol::Axi5, Protocol::Ace5Lite}) {
    auto d = two_node_axi4(32, 32, 32, 64);
    configure_non_axi4_target(d.targets[0], proto);
    auto v = validate(d);
    REQUIRE(!v);
    CHECK(has_code(v.diagnostics(), "NCL_TRANSPORT_WORD_COMBINATION"));
  }
  // Implicit single switch with transport_word_bytes: 64 rejects non-AXI4/AXI3 endpoints.
  {
    auto d = single_switch_axi4(32, 32, 64);
    configure_non_axi4_target(d.targets[0], Protocol::Axi4Lite);
    auto v = validate(d);
    REQUIRE(!v);
    CHECK(has_code(v.diagnostics(), "NCL_TRANSPORT_WORD_COMBINATION"));
  }
}

TEST_CASE("Non-AXI endpoints work behind a 32-byte node linked to a wide node, while AXI5 rejects",
          "[wide-transport-words]") {
  for (Protocol proto : {Protocol::Axi4Lite, Protocol::Apb4, Protocol::AhbLite, Protocol::Wishbone,
                         Protocol::TlUl, Protocol::TlUh}) {
    auto d = two_node_axi4(512, 32, 128, 32);
    configure_non_axi4_target(d.targets[0], proto);
    REQUIRE(validate(d));
    REQUIRE(generate(d));
  }
  // AXI5 and ACE5-Lite are rejected even when attached to a 32-byte node whose route crosses
  // a 64- or 128-byte node or link.
  for (Protocol proto : {Protocol::Axi5, Protocol::Ace5Lite}) {
    auto d = two_node_axi4(512, 64, 128, 32);
    configure_non_axi4_target(d.targets[0], proto);
    auto v = validate(d);
    REQUIRE(!v);
    CHECK(has_code(v.diagnostics(), "NCL_TRANSPORT_WORD_COMBINATION"));

    auto link_only = two_node_axi4(64, 64, 32, 32, 64);
    configure_non_axi4_initiator(link_only.initiators[0], proto);
    auto vl = validate(link_only);
    REQUIRE(!vl);
    CHECK(has_code(vl.diagnostics(), "NCL_TRANSPORT_WORD_COMBINATION"));
  }
  // AXI5 and ACE5-Lite work normally on a 32-byte node in a network that also has a 128-byte node
  // as long as their routes never cross a 64-byte or 128-byte node or link.
  for (Protocol proto : {Protocol::Axi5, Protocol::Ace5Lite}) {
    auto d = two_node_axi4(1024, 1024, 128, 32);
    Initiator s5{"s5", "main"};
    configure_non_axi4_initiator(s5, proto);
    s5.data_width = 256;
    Target t5{"t5", "main", {{0x10000, 0x10000}}};
    configure_non_axi4_target(t5, proto);
    t5.data_width = 256;
    d.initiators.push_back(s5);
    d.targets.push_back(t5);
    d.connectivity = Connectivity{.all = false, .pairs = {{"s0", "t0"}, {"s5", "t5"}}};
    d.topology->request.entries.push_back({"s5", "b"});
    d.topology->request.exits.push_back({"t5", "b"});
    d.topology->response.entries.push_back({"t5", "p"});
    d.topology->response.exits.push_back({"s5", "p"});
    auto plan = build_network_plan(d);
    require_ok(plan);
    CHECK(plan.value().occupancy_bits == 8U);
    require_ok(validate(d));
    require_ok(generate(d));
  }
}

TEST_CASE("Clocked edge_word guards zero and reduces non-power-of-two words without crashing",
          "[wide-transport-words]") {
  const auto fast = std::optional<ClockPeriod>{ClockPeriod{10000}};
  const auto slow = std::optional<ClockPeriod>{ClockPeriod{13700}};
  CHECK(edge_word(0, 64, fast, slow) == 0U);
  CHECK(edge_word(64, 0, fast, slow) == 0U);
  CHECK(edge_word(0, 0, fast, slow) == 0U);
  CHECK(edge_word(12, 8, fast, slow) == 8U);
  CHECK(edge_word(12, 8, std::optional<ClockPeriod>{ClockPeriod{20000}},
                  std::optional<ClockPeriod>{ClockPeriod{10000}}) == 12U);
  CHECK(edge_word(128, 4, std::optional<ClockPeriod>{ClockPeriod{1000}},
                  std::optional<ClockPeriod>{ClockPeriod{32000}}) == 4U);
  CHECK(edge_word(128, 4, std::optional<ClockPeriod>{ClockPeriod{32000}},
                  std::optional<ClockPeriod>{ClockPeriod{1000}}) == 128U);
  CHECK(edge_word(128, 4, std::optional<ClockPeriod>{ClockPeriod{1000}},
                  std::optional<ClockPeriod>{ClockPeriod{1000}}) == 4U);
  // Clocked graphs with invalid node word 0 or 12 return diagnostics instead of dividing by zero.
  for (unsigned bad_word : {0U, 12U}) {
    auto d = two_node_axi4(64, 64, bad_word, 8);
    d.clock_domains = {
        {.name = "fast",
         .clock_port = "clk_fast",
         .reset_port = "reset_n",
         .test_port = "test",
         .period_ps = 10000},
        {.name = "slow",
         .clock_port = "clk_slow",
         .reset_port = "reset_n",
         .test_port = "test",
         .period_ps = 13700},
    };
    d.initiators[0].clock_domain = "fast";
    d.targets[0].clock_domain = "slow";
    d.topology->request.nodes[0].clock_domain = "fast";
    d.topology->request.nodes[1].clock_domain = "slow";
    d.topology->response.nodes[0].clock_domain = "slow";
    d.topology->response.nodes[1].clock_domain = "fast";
    auto v = validate(d);
    REQUIRE(!v);
    CHECK(has_code(v.diagnostics(), "NCL_AXI4_EXCHANGE_PROFILE"));
  }
}

TEST_CASE("Scheduling levels reject wide switch words but keep wide endpoint attachments working",
          "[wide-transport-words]") {
  const auto field_of = [](const std::vector<Diagnostic> &diags, const std::string &code) {
    const auto it = std::find_if(diags.begin(), diags.end(),
                                 [&](const Diagnostic &x) { return x.code == code; });
    return it == diags.end() ? std::string{} : it->field;
  };
  // Fixed levels, AxQOS map and marker are rejected with a 64- or 128-byte node or link,
  // pointing at the initiator field that actually configures scheduling levels.
  {
    auto d = two_node_axi4(512, 512, 64, 32);
    d.initiators[0].qos.levels = {.read = 1, .write = 1};
    auto v = validate(d);
    REQUIRE(!v);
    CHECK(field_of(v.diagnostics(), "NCL_TRANSPORT_WORD_COMBINATION") ==
          "initiators[0].qos.levels");
  }
  {
    auto d = two_node_axi4(512, 512, 32, 32, 128);
    d.initiators[0].qos.axqos_map = {0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3};
    auto v = validate(d);
    REQUIRE(!v);
    CHECK(field_of(v.diagnostics(), "NCL_TRANSPORT_WORD_COMBINATION") ==
          "initiators[0].qos.axqos_map");
  }
  {
    auto d = single_switch_axi4(512, 512, 128);
    d.initiators[0].qos.shaper = QosShaper{.bytes_per_1024_cycles = 4096, .burst_bytes = 8192};
    d.initiators[0].qos.marker =
        QosMarker{.under_level = 2, .over_level = 1, .threshold_percent = 50};
    auto v = validate(d);
    REQUIRE(!v);
    CHECK(field_of(v.diagnostics(), "NCL_TRANSPORT_WORD_COMBINATION") ==
          "initiators[0].qos.marker");
  }
  {
    auto d = two_node_axi4(512, 512, 64, 32);
    Initiator s1 = d.initiators[0];
    s1.name = "s1";
    s1.qos.levels = {.read = 0, .write = 2};
    d.initiators.push_back(s1);
    d.topology->request.entries.push_back({"s1", "a"});
    d.topology->response.exits.push_back({"s1", "q"});
    auto v = validate(d);
    REQUIRE(!v);
    CHECK(field_of(v.diagnostics(), "NCL_TRANSPORT_WORD_COMBINATION") ==
          "initiators[1].qos.levels");
  }
  // 512-bit and 1024-bit endpoints with scheduling levels on <= 32-byte switches remain
  // supported.
  {
    auto d = two_node_axi4(512, 512, 32, 32);
    d.initiators[0].qos.levels = {.read = 1, .write = 1};
    REQUIRE(validate(d));
  }
}

TEST_CASE("Wide width adapters plan and lower with burst profiles at 7-bit and 8-bit occupancy",
          "[wide-transport-words]") {
  for (const auto &[wide, narrow, occ] :
       std::vector<std::tuple<unsigned, unsigned, unsigned>>{{64, 32, 7}, {128, 64, 8}}) {
    for (bool response : {false, true}) {
      BurstProfile burst{.id_bits = 2,
                         .packet_len_bits = 8,
                         .address_bits = 32,
                         .occupancy_bits = occ,
                         .segments = response,
                         .response_runs = response};
      WidthAdapterParameters p{wide, narrow, response, 2, burst};
      auto plan = plan_width_adapter(p);
      REQUIRE(plan);
      CHECK(plan.value().count_bits == occ);
      CHECK(plan.value().lanes_wide == wide / 4);
      CHECK(plan.value().lanes_narrow == narrow / 4);
      auto ser = lower_width_serializer(p);
      REQUIRE(ser);
      REQUIRE(verify_structure(ser.value().ir));
      auto des = lower_width_deserializer(p);
      REQUIRE(des);
      REQUIRE(verify_structure(des.value().ir));
    }
  }
  // Single-stage response assemblers widen directly up to 32:1 (4 -> 128 bytes).
  for (const auto &[wide, narrow, occ] : std::vector<std::tuple<unsigned, unsigned, unsigned>>{
           {64, 4, 7}, {128, 32, 8}, {128, 4, 8}}) {
    BurstProfile burst{.id_bits = 2,
                       .packet_len_bits = 8,
                       .address_bits = 32,
                       .occupancy_bits = occ,
                       .segments = true,
                       .response_runs = true};
    WidthAdapterParameters p{wide, narrow, true, 2, burst};
    auto plan = plan_width_adapter(p);
    REQUIRE(plan);
    auto des = lower_width_deserializer(p);
    REQUIRE(des);
    REQUIRE(verify_structure(des.value().ir));
  }
}

TEST_CASE("Wide graph lowers with separate paths, parity and half-rate pipe",
          "[wide-transport-words]") {
  auto d = two_node_axi4(1024, 512, 128, 64);
  d.read_write = ReadWritePaths::Separate;
  d.transport = TransportOptions{.link_parity = {.header = true, .payload = true}};
  d.clock_domains[0].parity_error_port = "parity_err";
  d.topology->request.links[0].pipeline = {PipeSlice::Half};
  d.topology->request.links[0].stages = {
      {.side = LinkSide::Sender, .word_bytes = 128, .pipes = {{PipeSlice::Forward}}}};
  auto out = generate(d);
  require_ok(out);
  const auto map_it = std::ranges::find_if(
      out.value(), [](const Artifact &a) { return a.path.ends_with(".map.json"); });
  REQUIRE(map_it != out.value().end());
  const auto map = Json::parse(map_it->text);
  CHECK(map["network"]["link_parity"]["payload"] == true);
  bool saw_adapter_128 = false;
  for (const auto &adapter : map["network"]["adapters"])
    if (adapter["wide_bytes"] == 128 && adapter["narrow_bytes"] == 64)
      saw_adapter_128 = true;
  CHECK(saw_adapter_128);
  bool saw_stage_128 = false;
  for (const auto &link : map["network"]["link_stages"])
    for (const auto &stage : link["stages"])
      if (stage.contains("word_bytes") && stage["word_bytes"] == 128)
        saw_stage_128 = true;
  CHECK(saw_stage_128);
}

TEST_CASE("Nested AHB-Lite window retains route-edge WRAP container limit on 64-byte and 128-bit "
          "paths",
          "[wide-transport-words]") {
  const auto check_nested_ahb = [](unsigned cpu_bits, bool wide_graph) {
    Definition d;
    d.schema_version = 10;
    d.name = wide_graph ? "nested_ahb_wide64" : "nested_ahb_128b";
    d.address_width = 32;
    d.reset_ports = {{"reset_n"}};
    d.test_ports = {{"test"}};
    d.clock_domains = {{"main", "clk_main", "reset_n", "test"}};
    Initiator cpu{"cpu", "main"};
    cpu.protocol = Protocol::Axi4;
    cpu.data_width = cpu_bits;
    cpu.id_width = 4;
    cpu.len_width = 8;
    cpu.max_outstanding = 4;
    Target t0{"t0", "main", {{0x1000, 0x1000}}};
    t0.protocol = Protocol::Axi4;
    t0.data_width = cpu_bits;
    t0.address_width = 28;
    t0.id_width = 6;
    t0.len_width = 8;
    t0.attributes = TargetAttributes::amba();
    Target t1{"t1", "main", {{0x1000, 0x80}}};
    t1.protocol = Protocol::AhbLite;
    t1.data_width = 128;
    t1.address_width = 28;
    t1.attributes = TargetAttributes::amba();
    d.initiators = {cpu};
    d.targets = {t0, t1};
    d.connectivity = Connectivity{.all = true};
    if (wide_graph) {
      ExchangeGraph req;
      req.nodes = {{.name = "nw", .transport_word_bytes = 64},
                   {.name = "ns", .transport_word_bytes = 32}};
      req.links = {{.from = "nw", .to = "ns"}};
      req.entries = {{"cpu", "nw"}};
      req.exits = {{"t0", "nw"}, {"t1", "ns"}};
      ExchangeGraph rsp;
      rsp.nodes = {{.name = "rw", .transport_word_bytes = 64},
                   {.name = "rs", .transport_word_bytes = 32}};
      rsp.links = {{.from = "rs", .to = "rw"}};
      rsp.entries = {{"t0", "rw"}, {"t1", "rs"}};
      rsp.exits = {{"cpu", "rw"}};
      d.topology = ExchangeTopology{.request = req, .response = rsp};
    }
    const auto built = build_network_plan(d);
    require_ok(built);
    const auto pkt = packet_profile(built.value(), 0);
    CHECK(pkt.decompose_wrap_bursts);
    const auto outer = std::ranges::find_if(pkt.windows, [](const Axi4PacketWindow &w) {
      return !w.miss && w.window.base == 0x1000ULL && w.window.size == 0x1000ULL;
    });
    REQUIRE(outer != pkt.windows.end());
    CHECK(outer->boundary_bytes == 4096ULL);
    CHECK(outer->wrap_container_limit == 128ULL);
    require_ok(generate(d));
  };
  check_nested_ahb(512, true);
  check_nested_ahb(128, false);
}
