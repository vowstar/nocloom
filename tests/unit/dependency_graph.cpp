// Dependency graph checks cover wait cycles and their bindings to lowered hardware.
// Bounded RTL progress and service assumptions are checked in tests/run_liveness_formal.py.
#include "core/cone_walk.hpp"
#include "core/cross_domain.hpp"
#include "core/exchange_composition.hpp"
#include "core/network_plan.hpp"
#include "core/network_plan_profiles.hpp"
#include <algorithm>
#include <array>
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <nlohmann/json.hpp>
#include <nocloom/config.hpp>
#include <nocloom/generation.hpp>
#include <numeric>
#include <optional>
#include <set>
#include <sstream>

using namespace nocloom;
using namespace nocloom::detail;

namespace {
struct Ends {
  unsigned width = 0, outstanding = 0, id_width = 0, targets_k = 0;
  bool read_only = false, multi_hop = false, pipes = false;
  int granule = -1; // read block size in bytes, or -1 to derive it
  unsigned target_width = 32;
};
std::string shape_text(const Ends &e) {
  std::ostringstream y;
  y << "{schema_version: 10, name: shape, address_width: 32,"
    << " arbitration: {policy: round_robin}, reset_ports: [{name: reset_n}],"
    << " test_ports: [{name: test}],"
    << " clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}],"
    << " initiators: [";
  for (const auto *n : {"s0", "s1"})
    y << "{name: " << n << ", clock_domain: main, protocol: axi4, data_width: " << e.width
      << ", max_outstanding: " << e.outstanding << ", id_width: " << e.id_width << ", len_width: 8"
      << (e.read_only ? ", access: read_only" : "") << "},";
  y << "], targets: [";
  for (unsigned i = 0; i < 2; ++i)
    y << "{name: t" << i << ", clock_domain: main, protocol: axi4, data_width: " << e.target_width
      << "," << " attributes: amba, max_outstanding: " << e.targets_k
      << ", id_width: 4, len_width: 8,"
      << (e.granule < 0    ? std::string()
          : e.granule <= 4 ? (e.granule == 0 ? " read_interleaving_disabled: true,"
                                             : " read_interleaving_disabled: false,")
                           : " read_block_words: " + std::to_string(e.granule / 4) + ",")
      << " mappings: [{base: '0x" << std::hex << i * 0x8000 << std::dec << "', size: '0x8000'}]},";
  y << "], connectivity: all,";
  if (e.multi_hop) {
    const auto pipe = e.pipes ? ", pipeline: {slice: full}" : "";
    y << " topology: {request: {nodes: [{name: q}], links: [],"
      << " entries: [{endpoint: s0, node: q}, {endpoint: s1, node: q}],"
      << " exits: [{endpoint: t0, node: q}, {endpoint: t1, node: q}]},"
      << " response: {nodes: [{name: a}, {name: c}, {name: d0}, {name: d1}], links: ["
      << "{from: a, to: d0" << pipe << "}, {from: a, to: d1" << pipe << "},"
      << "{from: c, to: d0" << pipe << "}, {from: c, to: d1" << pipe << "}],"
      << " entries: [{endpoint: t0, node: a}, {endpoint: t1, node: c}],"
      << " exits: [{endpoint: s0, node: d0}, {endpoint: s1, node: d1}]}},";
  }
  y << " output: {backend: verilog, language: verilog_2001}}";
  return y.str();
}
NetworkPlan plan_of(const std::string &text) {
  const auto parsed = config::parse(text, "shape");
  INFO((parsed ? std::string() : parsed.diagnostics().front().message));
  REQUIRE(parsed);
  auto plan = build_network_plan(parsed.value().definition);
  INFO((plan ? std::string() : plan.diagnostics().front().message));
  REQUIRE(plan);
  return std::move(plan).value();
}
NetworkPlan plan_of(const Ends &e) { return plan_of(shape_text(e)); }
// 64-bit single-ID sources crossing reads and writes over two K=4 targets: hung in simulation while
// their response grants held across a read. held() is the plan with that hold back.
const Ends single_id{64, 4, 0, 4};
DependencyFacts held(const NetworkPlan &plan) {
  auto facts = dependency_facts(plan);
  facts.segment_ends.assign(facts.segment_ends.size(), false);
  return facts;
}
// The kinds of a finding's named nodes, in cycle order.
std::multiset<std::string> kinds(const DependencyGraph &g, const DependencyFinding &f) {
  std::multiset<std::string> out;
  for (const auto n : f.cycle)
    out.insert(g.nodes[n].kind);
  return out;
}
bool has_rule(const DependencyFinding &f, DependencyRule rule) {
  return std::ranges::find(f.rules, rule) != f.rules.end();
}
DependencyReport checked(const NetworkPlan &plan, const DependencyFacts &facts,
                         DependencyGraph *out = nullptr) {
  auto g = build_dependency_graph(plan, facts);
  auto report = check_dependency_graph(g);
  if (out)
    *out = std::move(g);
  return report;
}
std::vector<std::filesystem::path> example_files() {
  std::vector<std::filesystem::path> out;
  for (const auto &e :
       std::filesystem::directory_iterator(std::string(NOCLOOM_SOURCE_DIR) + "/examples"))
    if (e.path().extension() == ".yaml")
      out.push_back(e.path());
  std::ranges::sort(out);
  return out;
}
std::string read_text(const std::filesystem::path &path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream text;
  text << in.rdbuf();
  return text.str();
}
} // namespace

TEST_CASE("Grants held across reads toward a one-read gather form the simulated cycle",
          "[dependency]") {
  const auto plan = plan_of(single_id);
  CHECK(plan.dependency_report.findings.empty());
  DependencyGraph graph;
  const auto report = checked(plan, held(plan), &graph);
  REQUIRE_FALSE(report.findings.empty());
  const auto &finding = report.findings.front();
  CHECK(finding.level == "micro");
  CHECK(has_rule(finding, DependencyRule::Continuation));
  CHECK(has_rule(finding, DependencyRule::Contention));
  const auto named = kinds(graph, finding);
  CHECK(named.count("grant.held") == 2);
  CHECK(named.count("target.head") == 2);
  const auto text = dependency_explanation(graph, finding);
  CHECK(text.back().starts_with("Fix: "));
}

TEST_CASE("The grant stall needs the word's own wait on what follows the output", "[dependency]") {
  // Three hops: the two contended outputs are one hop past the target, so the word at the target's
  // head only stalls through the output in front of it.
  auto multi = single_id;
  multi.multi_hop = true;
  const auto plan = plan_of(multi);
  CHECK(plan.dependency_report.findings.empty());
  DependencyGraph graph;
  const auto report = checked(plan, held(plan), &graph);
  REQUIRE_FALSE(report.findings.empty());
  const auto &finding = report.findings.front();
  CHECK(has_rule(finding, DependencyRule::Downstream));
  CHECK(kinds(graph, finding).count("link.word") == 2);
  // Buffers change how often it hangs (a seed of the piped shape did), not whether it can.
  multi.pipes = true;
  const auto piped = plan_of(multi);
  CHECK_FALSE(checked(piped, held(piped)).findings.empty());
}

TEST_CASE("The fixes the report names remove the cycle", "[dependency]") {
  for (const auto fixed : {Ends{64, 1, 0, 4}, Ends{64, 4, 0, 1}}) {
    const auto plan = plan_of(fixed);
    CHECK(checked(plan, held(plan)).findings.empty());
  }
}

TEST_CASE("One read direction with one ID has only one target answering", "[dependency]") {
  auto read_only = single_id;
  read_only.read_only = true;
  const auto plan = plan_of(read_only);
  DependencyGraph graph;
  CHECK(checked(plan, held(plan), &graph).findings.empty());
  CHECK(std::ranges::count_if(graph.excluded,
                              [](const auto &x) { return x.rule == "X1" && x.edges > 0; }) == 2);
  // The same with separate read and write paths. The contention edges that X1 leaves out are
  // then the only closed wait of the graph with held grants.
  const auto separate = [](const Ends &e) {
    auto text = shape_text(e);
    const std::string anchor = "address_width: 32,";
    text.insert(text.find(anchor) + anchor.size(), " read_write: separate,");
    return plan_of(text);
  };
  const auto apart = separate(read_only);
  DependencyGraph apart_graph;
  CHECK(checked(apart, held(apart), &apart_graph).findings.empty());
  const auto left_out = std::accumulate(
      apart_graph.excluded.begin(), apart_graph.excluded.end(), std::uint64_t{0},
      [](std::uint64_t sum, const auto &x) { return sum + (x.rule == "X1" ? x.edges : 0); });
  CHECK(left_out == 8);
  // Two targets answer a source that reads and writes: X1 does not apply and the wait closes.
  const auto both = separate(single_id);
  DependencyGraph both_graph;
  CHECK_FALSE(checked(both, held(both), &both_graph).findings.empty());
  CHECK(std::ranges::none_of(both_graph.excluded, [](const auto &x) { return x.rule == "X1"; }));
}

TEST_CASE("A read interleave size leaves no cycle in the shapes it takes", "[dependency]") {
  for (const unsigned width : {32U, 64U})
    for (const unsigned target_width : {32U, 64U})
      for (const unsigned outstanding : {1U, 2U, 3U, 4U})
        for (const unsigned id_width : {0U, 1U, 2U, 3U, 4U})
          for (const unsigned k : {1U, 2U, 3U, 4U})
            for (const int granule : {0, 4, 8, 16, 32}) {
              if (granule && static_cast<unsigned>(granule) < target_width / 8)
                continue;
              Ends e{width, outstanding, id_width, k};
              e.granule = granule;
              e.target_width = target_width;
              const auto plan = plan_of(e);
              INFO(width << " " << target_width << " " << outstanding << " " << id_width << " " << k
                         << " " << granule);
              DependencyGraph graph;
              CHECK(checked(plan, dependency_facts(plan), &graph).findings.empty());
            }
}

TEST_CASE("Inside a block the word waits for the next, unlike a word-by-word target",
          "[dependency]") {
  const auto ahead_of = [](int granule) {
    Ends e{32, 4, 2, 4};
    e.granule = granule;
    const auto plan = plan_of(e);
    DependencyGraph graph;
    checked(plan, dependency_facts(plan), &graph);
    return graph.model.ahead.size();
  };
  CHECK(ahead_of(8) < ahead_of(4));
  CHECK(ahead_of(16) == ahead_of(8));
  CHECK(ahead_of(0) == ahead_of(8));
}

TEST_CASE("Undoing per-read gathers brings back the interleaved hang", "[dependency]") {
  const Ends gathered{64, 4, 2, 4};
  const auto plan = plan_of(gathered);
  REQUIRE(plan.dependency_report.findings.empty());
  auto facts = dependency_facts(plan);
  REQUIRE(std::ranges::all_of(facts.segment_ends, [](bool b) { return b; }));
  facts.segment_ends.assign(facts.segment_ends.size(), false);
  DependencyGraph graph;
  const auto report = checked(plan, facts, &graph);
  REQUIRE_FALSE(report.findings.empty());
  CHECK(kinds(graph, report.findings.front()).count("grant.held") == 2);
}

TEST_CASE("A loop through the request and response sides is reported at the endpoints",
          "[dependency]") {
  const auto plan = plan_of(Ends{32, 1, 2, 1});
  REQUIRE(plan.dependency_report.findings.empty());
  auto facts = dependency_facts(plan);
  // The target's answer needs its own request to go on: response blocked by request,
  // against response_blocks_accept.
  facts.edges.push_back({{"endpoint.target.req", "t0"}, {"endpoint.target.rsp", "t0"}});
  DependencyGraph graph;
  auto report = checked(plan, facts, &graph);
  REQUIRE(report.findings.size() == 1);
  CHECK(report.findings.front().level == "endpoint");
  CHECK(has_rule(report.findings.front(), DependencyRule::External));
  CHECK(has_rule(report.findings.front(), DependencyRule::ResponseBlocksAccept));
  const auto text = dependency_explanation(graph, report.findings.front());
  REQUIRE_FALSE(text.empty());
  CHECK(text.back().starts_with("Fix: "));
  const auto serialized = dependency_graph_json(graph, report, "cycle", "", "", "");
  const auto parsed = nlohmann::json::parse(serialized);
  std::vector<std::pair<std::string, std::string>> endpoint_rules;
  for (const auto &rule : parsed.at("rules"))
    if (rule.at("level") == "endpoint")
      endpoint_rules.emplace_back(rule.at("id").get<std::string>(),
                                  rule.at("name").get<std::string>());
  CHECK(endpoint_rules == std::vector<std::pair<std::string, std::string>>{
                              {"request_path", "request.path"},
                              {"response_path", "response.path"},
                              {"response_blocks_accept", "response.blocks_accept"},
                              {"external_wait", "external"}});
  // A bridge outside the network: t0 forwards to s1, which reaches t0 again.
  facts = dependency_facts(plan);
  CHECK(checked(plan, facts).findings.empty());
  facts.edges.push_back({{"endpoint.source.req", "s1"}, {"endpoint.target.req", "t0"}});
  CHECK_FALSE(checked(plan, facts).findings.empty());
}

TEST_CASE("An escape counts only when it leaves the cycle", "[dependency]") {
  const Ends gathered{64, 4, 2, 4};
  const auto plan = plan_of(gathered);
  auto facts = dependency_facts(plan);
  facts.segment_ends.assign(facts.segment_ends.size(), false);
  DependencyGraph graph;
  const auto report = checked(plan, facts, &graph);
  REQUIRE_FALSE(report.findings.empty());
  // Every grant of the cycle set may wait for something else instead of the word behind it.
  std::vector<std::pair<DependencyNodeRef, DependencyNodeRef>> entries;
  const auto &nodes = graph.nodes;
  for (const auto &e : graph.edges)
    if (e.rule == DependencyRule::Continuation)
      entries.push_back(
          {{nodes[e.from].kind, nodes[e.from].key}, {nodes[e.to].kind, nodes[e.to].key}});
  REQUIRE_FALSE(entries.empty());
  // Out of the cycle: to a word's consumer, which is outside the network.
  auto out = facts;
  for (const auto &[blocker, blocked] : entries)
    out.escapes.push_back({blocked, blocker, {"env.consumer", "s0"}});
  CHECK(checked(plan, out).findings.empty());
  // Back into it: each to the head of the same stuck target, so nothing frees.
  auto back = facts;
  for (const auto &[blocker, blocked] : entries)
    back.escapes.push_back({blocked, blocker, {"target.head", "t0/s0"}});
  DependencyGraph caught;
  const auto again = checked(plan, back, &caught);
  CHECK_FALSE(again.findings.empty());
  CHECK(std::ranges::any_of(caught.edges, [](const auto &e) { return e.group != 0; }));
  CHECK(std::ranges::all_of(caught.nodes, [](const auto &n) { return n.rank == 0; }));
}

TEST_CASE("Every example has no cycle and ranks that rise", "[dependency]") {
  for (const auto &file : example_files()) {
    INFO(file.filename().string());
    const auto plan = plan_of(read_text(file));
    CHECK(plan.dependency_report.findings.empty());
    for (const auto &e : plan.dependency.edges)
      CHECK(plan.dependency.nodes[e.from].rank < plan.dependency.nodes[e.to].rank);
    // The same inputs give the same graph.
    const auto again = plan_of(read_text(file));
    CHECK(again.dependency == plan.dependency);
  }
}

TEST_CASE("The graph's grants and stages are the plan's", "[dependency]") {
  for (const auto &file : example_files()) {
    INFO(file.filename().string());
    const auto plan = plan_of(read_text(file));
    std::set<std::string> planned, graphed;
    for (const auto &r : plan.graph.resources)
      if (r.role == "packet_grant" || r.role == "edge_pipeline" || r.role == "link_pipeline" ||
          r.role == "endpoint_pipeline")
        planned.insert(r.id);
    for (const auto &n : plan.dependency.nodes)
      if (!n.binding.empty() &&
          (n.kind == "grant.held" || n.kind == "occupancy.pipe" || n.kind == "occupancy.adapter" ||
           n.kind == "occupancy.endpoint_pipe" || n.kind == "marker.control" ||
           n.kind == "marker.packet"))
        graphed.insert(n.binding);
    for (const auto &source : plan.sources)
      if (source.qos.picks()) {
        planned.insert("source/" + source.name + "/marker.control_valid");
        planned.insert("source/" + source.name + "/marker.data_held");
      }
    CHECK(planned == graphed);
    std::set<std::string> cuts, cut_nodes;
    for (const auto &cut : plan.cuts)
      cuts.insert(cut.name);
    for (const auto &n : plan.dependency.nodes)
      if (n.kind == "occupancy.crossing")
        cut_nodes.insert(n.binding);
    CHECK(cuts == cut_nodes);
  }
}

TEST_CASE("A response grant's release reads the segment end exactly when the graph says",
          "[dependency]") {
  for (const auto &shape : {Ends{64, 4, 2, 4}, single_id}) {
    const auto plan = plan_of(shape);
    const auto hardware = lower_axi4_exchange_composition(plan);
    REQUIRE(hardware);
    const auto &h = hardware.value();
    const auto ends = dependency_facts(plan).segment_ends;
    const bool expected = std::ranges::any_of(ends, [](bool b) { return b; });
    std::set<std::size_t> cuts;
    for (const auto &[name, id] : h.bindings)
      if (name.ends_with("/hint.cut"))
        cuts.insert(id.index);
    REQUIRE_FALSE(cuts.empty());
    for (const auto &[name, id] : h.bindings)
      if (name.starts_with("graph/rsp/") && name.ends_with(".tail")) {
        INFO(name);
        bool reads = false;
        walk_cone(
            h.ir, id, [](ValueId) {}, [](ValueId) {},
            [&](ValueId v) {
              // An AND with constant zero reads nothing: the mask of a source without segments.
              const auto &value = h.ir.values[v.index];
              const auto zero = [&](ValueId x) {
                return h.ir.values[x.index].op == Op::Constant && h.ir.values[x.index].literal == 0;
              };
              if (value.op == Op::BitAnd && (zero(value.operands[0]) || zero(value.operands[1])))
                return true;
              reads = reads || cuts.contains(v.index);
              return false;
            });
        CHECK(reads == expected);
      }
  }
}

TEST_CASE("Planning rejects a hardware wait cycle", "[dependency]") {
  const auto plan = plan_of(single_id);
  REQUIRE(dependency_gate(plan.dependency, plan.dependency_report));
  DependencyGraph graph;
  const auto report = checked(plan, held(plan), &graph);
  REQUIRE(check_endpoint_view(graph).cycles.empty());
  const auto gated = dependency_gate(graph, report);
  REQUIRE_FALSE(gated);
  REQUIRE(gated.diagnostics().size() == report.findings.size());
  const auto &diagnostic = gated.diagnostics().front();
  CHECK(diagnostic.code == "NCL_DEPENDENCY_CYCLE");
  CHECK(diagnostic.field == "network.dependency");
  CHECK(diagnostic.notes == dependency_explanation(graph, report.findings.front()));
}

TEST_CASE("The hardware wait diagnostic counts omitted cycle sets", "[dependency]") {
  DependencyGraph graph;
  for (std::uint32_t id = 0; id < 70; ++id) {
    graph.nodes.push_back({.kind = "source.staging", .key = "s" + std::to_string(id)});
    graph.edges.push_back({id, id, DependencyRule::Downstream, 0});
  }
  const auto report = check_dependency_graph(graph);
  REQUIRE(report.cycle_sets == 70);
  REQUIRE(report.findings.size() == 64);
  const auto rejected = dependency_gate(graph, report);
  REQUIRE_FALSE(rejected);
  REQUIRE(rejected.diagnostics().size() == 64);
  CHECK(rejected.diagnostics().back().notes.back() == "Additional cycle sets: 6");
}

TEST_CASE("Separate read wait diagnostics name their target and read arbiter", "[dependency]") {
  const auto path = std::filesystem::path(NOCLOOM_SOURCE_DIR) /
                    "tests/data/dependency_cone/separate_single_id.yaml";
  const auto plan = plan_of(read_text(path));
  DependencyGraph graph;
  const auto report = checked(plan, held(plan), &graph);
  REQUIRE_FALSE(report.findings.empty());
  const auto &cycle = report.findings.front();
  const auto grant = std::ranges::find_if(cycle.cycle, [&](auto i) {
    return graph.nodes[i].kind == "grant.held" && graph.nodes[i].key.starts_with("rrsp/");
  });
  REQUIRE(grant != cycle.cycle.end());
  const auto &key = graph.nodes[*grant].key;
  const auto target = key.substr(key.rfind('/') + 1);
  const auto out = key.substr(key.find('>') + 1, key.find("/endpoint/") - key.find('>') - 1);
  const auto subject = "response/crossbar>endpoint/" + out + "/read";
  graph.unmet.push_back({"arb_fair", subject, "fixed_priority_has_no_wait_bound"});
  const auto notes = dependency_explanation(graph, cycle);
  const auto contains = [&](std::string_view part) {
    return std::ranges::any_of(notes,
                               [&](const auto &note) { return note.find(part) != note.npos; });
  };
  CHECK(contains("read response output crossbar"));
  CHECK(contains("held by target " + target));
  CHECK(contains("Unmet completion premise arb_fair on " + subject));
  CHECK_FALSE(contains("rrsp/"));
}

TEST_CASE("Directional width clamps preserve supported networks", "[dependency]") {
  const auto dir = std::filesystem::path(NOCLOOM_SOURCE_DIR) / "tests/data/dependency_access";
  unsigned count = 0;
  for (const auto &entry : std::filesystem::directory_iterator(dir)) {
    if (entry.path().extension() != ".yaml")
      continue;
    INFO(entry.path().filename().string());
    const auto parsed = config::parse(read_text(entry.path()), entry.path().string());
    REQUIRE(parsed);
    const auto &definition = parsed.value().definition;
    const auto plan = build_network_plan(definition);
    INFO((plan ? std::string() : plan.diagnostics().front().message));
    REQUIRE(plan);
    REQUIRE(generate(definition));
    CHECK(plan.value().dependency_report.findings.empty());
    const auto facts = dependency_facts(plan.value());
    CHECK(std::ranges::all_of(facts.segment_ends, [](bool cut) { return cut; }));
    CHECK(std::ranges::none_of(plan.value().dependency.edges, [](const auto &edge) {
      return edge.rule == DependencyRule::QueueOrder;
    }));
    if (entry.path().stem() == "write_only_tl_uh") {
      CHECK(std::ranges::all_of(facts.interleaved, [](bool interleaved) { return interleaved; }));
      CHECK(std::ranges::none_of(plan.value().dependency.excluded,
                                 [](const auto &x) { return x.rule == "X6"; }));
    }
    ++count;
  }
  CHECK(count == 9);
}

TEST_CASE("The dependency artifact is deterministic and names no path", "[dependency]") {
  const auto plan = plan_of(single_id);
  DependencyGraph graph;
  const auto report = checked(plan, held(plan), &graph);
  const auto text =
      dependency_graph_json(graph, report, "m", "NocLoom", fnv1a64("a"), fnv1a64("b"));
  CHECK(text == dependency_graph_json(graph, report, "m", "NocLoom", fnv1a64("a"), fnv1a64("b")));
  CHECK(text.find("\"status\": \"cycle\"") != std::string::npos);
  CHECK(text.find("\"format_version\": 2") != std::string::npos);
  CHECK(fnv1a64("") == "fnv1a64:cbf29ce484222325");
}

TEST_CASE("Exclusion liveness names identify formal test shapes", "[dependency]") {
  const auto shapes = read_text(std::string(NOCLOOM_SOURCE_DIR) + "/tests/run_liveness_formal.py");
  std::set<std::string> rules;
  for (const auto &file : example_files())
    for (const auto &x : plan_of(read_text(file)).dependency.excluded) {
      rules.insert(x.rule);
      if (x.liveness.empty())
        CHECK(x.rule == "X6");
      else
        CHECK(shapes.find("shape('" + x.liveness + "'") != std::string::npos);
    }
  auto one_answer = single_id;
  one_answer.read_only = true;
  const auto one_plan = plan_of(one_answer);
  DependencyGraph one_graph;
  checked(one_plan, held(one_plan), &one_graph);
  for (const auto &x : one_graph.excluded) {
    rules.insert(x.rule);
    CHECK(shapes.find("shape('" + x.liveness + "'") != std::string::npos);
  }
  CHECK(rules.contains("X1"));
  CHECK(rules.contains("X2"));
  // Separate read and write paths name L2s_read_write for X2/X3 and L7s_single_answer for X1.
  const auto sep_rw = plan_of(
      "{schema_version: 10, name: sep_x, address_width: 32, clock_gating: false,"
      " read_write: separate, reset_ports: [{name: reset_n}], test_ports: [{name: test}],"
      " clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}],"
      " initiators: [{name: s0, clock_domain: main, protocol: axi4, data_width: 64, id_width: 1,"
      " len_width: 4, max_outstanding: 2}], targets: [{name: t0, clock_domain: main,"
      " protocol: axi4, data_width: 32, attributes: amba, id_width: 4, len_width: 4,"
      " max_outstanding: 2, mappings: [{base: '0x0', size: '0x1000'}]}], connectivity: all,"
      " output: {backend: verilog, language: verilog_2001}}");
  bool saw_l2s_x2 = false, saw_l2s_x3 = false;
  for (const auto &x : sep_rw.dependency.excluded) {
    if (x.rule == "X2") {
      CHECK(x.liveness == "L2s_read_write");
      saw_l2s_x2 = true;
    } else if (x.rule == "X3") {
      CHECK(x.liveness == "L2s_read_write");
      saw_l2s_x3 = true;
    }
    if (!x.liveness.empty())
      CHECK(shapes.find("shape('" + x.liveness + "'") != std::string::npos);
  }
  CHECK((saw_l2s_x2 && saw_l2s_x3));
  const auto sep_one = plan_of(
      "{schema_version: 10, name: sep_x1, address_width: 32, clock_gating: false,"
      " read_write: separate, reset_ports: [{name: reset_n}], test_ports: [{name: test}],"
      " clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}],"
      " initiators: [{name: s0, clock_domain: main, protocol: axi4, data_width: 64, id_width: 0,"
      " len_width: 4, max_outstanding: 2, access: read_only}, {name: s1, clock_domain: main,"
      " protocol: axi4, data_width: 64, id_width: 0, len_width: 4, max_outstanding: 2,"
      " access: read_only}], targets: [{name: t0, clock_domain: main, protocol: axi4,"
      " data_width: 32, attributes: amba, id_width: 4, len_width: 4, max_outstanding: 2,"
      " mappings: [{base: '0x0', size: '0x1000'}]}, {name: t1, clock_domain: main, protocol: axi4,"
      " data_width: 32, attributes: amba, id_width: 4, len_width: 4, max_outstanding: 2,"
      " mappings: [{base: '0x1000', size: '0x1000'}]}], connectivity: all,"
      " output: {backend: verilog, language: verilog_2001}}");
  DependencyGraph sep_one_graph;
  checked(sep_one, held(sep_one), &sep_one_graph);
  bool saw_l7s_x1 = false;
  for (const auto &x : sep_one_graph.excluded) {
    if (x.rule == "X1") {
      CHECK(x.liveness == "L7s_single_answer");
      saw_l7s_x1 = true;
    }
    if (!x.liveness.empty())
      CHECK(shapes.find("shape('" + x.liveness + "'") != std::string::npos);
  }
  CHECK(saw_l7s_x1);
}

namespace {
std::string number_name(const std::vector<std::pair<std::uint32_t, std::string>> &names,
                        std::uint32_t id) {
  const auto it = std::ranges::find(names, id, [](const auto &row) { return row.first; });
  REQUIRE(it != names.end());
  return it->second;
}
// The endpoint slots whose words may change packet after a word that is not a tail, read from the
// lowered hardware and not from the plan: a segment end and more than one read slot.
std::set<std::string> crossing_in_hardware(const ExchangeHardware &h) {
  std::set<std::string> out;
  for (const auto &t : h.plan.targets)
    if (h.bindings.contains("burst_service/" + t.name + "/hint.cut") &&
        h.bindings.contains("burst_service/" + t.name + "/r.slot1.valid"))
      out.insert("target/" + t.name);
  return out;
}
std::set<std::string> crossing_in_model(const DependencyModel &m) {
  std::set<std::string> out;
  for (const auto at : m.cross)
    if (const auto name = number_name(m.slots, at); std::ranges::binary_search(m.endpoints, at))
      out.insert(name);
  return out;
}
bool has_port(const HardwareIR &ir, const std::string &name) {
  return std::ranges::any_of(ir.ports, [&](const auto &p) { return p.name == name; });
}
std::vector<Ends> model_shapes() {
  auto multi = single_id;
  multi.multi_hop = true;
  auto read_only = single_id;
  read_only.read_only = true;
  return {single_id, multi, read_only, Ends{64, 4, 2, 4}, Ends{64, 4, 2, 1}, Ends{32, 1, 2, 1}};
}
} // namespace

TEST_CASE("Tables the graph searches are sorted, and every grant held across a read has its edge",
          "[dependency]") {
  auto multi = single_id;
  multi.multi_hop = true;
  const auto plan = plan_of(multi);
  DependencyGraph g;
  checked(plan, held(plan), &g);
  const auto &m = g.model;
  REQUIRE(m.present);
  CHECK(std::ranges::is_sorted(m.cross));
  CHECK(std::ranges::is_sorted(m.contig));
  CHECK(std::ranges::is_sorted(m.endpoints));
  const auto node_of = [](const auto &table, std::uint32_t a, std::uint32_t b) {
    const auto it = std::ranges::find_if(
        table, [&](const auto &row) { return std::get<0>(row) == a && std::get<1>(row) == b; });
    REQUIRE(it != table.end());
    return std::get<2>(*it);
  };
  std::size_t checked = 0;
  for (const auto &[at, dest, out] : m.routes)
    if (std::ranges::binary_search(m.cross, at) &&
        std::ranges::binary_search(m.may_hold, std::tuple{at, dest}))
      for (const auto &[at2, dest2, out2] : m.routes)
        if (at2 == at && out2 != out) {
          const auto from = node_of(m.heads, at, dest2), to = node_of(m.grants, out, at);
          CHECK(std::ranges::any_of(g.edges, [&](const auto &e) {
            return e.from == from && e.to == to && e.rule == DependencyRule::Continuation;
          }));
          ++checked;
        }
  CHECK(checked > 0);
}

TEST_CASE("The model's stream labels are what the lowered hardware does", "[dependency]") {
  std::vector<NetworkPlan> plans;
  std::ranges::transform(model_shapes(), std::back_inserter(plans),
                         [](const auto &shape) { return plan_of(shape); });
  for (const auto &file : example_files())
    if (!file.filename().string().starts_with("scale_"))
      plans.push_back(plan_of(read_text(file)));
  for (const auto &plan : plans) {
    INFO(plan.name);
    const auto &m = plan.dependency.model;
    if (!m.present)
      continue;
    const auto hardware = lower_axi4_exchange_composition(plan);
    REQUIRE(hardware);
    const auto &h = hardware.value();
    // A slot said to cross has what it takes in the hardware; the cut decision is checked apart.
    const auto capable = crossing_in_hardware(h);
    for (const auto &name : crossing_in_model(m))
      CHECK(capable.contains(name));
    // A slot is one or the other, and each names its number.
    for (const auto at : m.cross)
      CHECK_FALSE(std::ranges::binary_search(m.contig, at));
    for (const auto at : m.endpoints)
      CHECK(
          (std::ranges::binary_search(m.cross, at) || std::ranges::binary_search(m.contig, at) ||
           std::ranges::any_of(m.ahead, [&](const auto &row) { return std::get<0>(row) == at; })));
    for (std::size_t i = 0; i < m.slots.size(); ++i)
      CHECK(m.slots[i].first == i);
    for (std::size_t i = 0; i < m.destinations.size(); ++i)
      CHECK(m.destinations[i].first == i);
    // A bound destination is a source that cannot have two targets answering: one direction with
    // no AXI ID on its ports, or one transfer.
    for (const auto dest : m.bound) {
      const auto name = number_name(m.destinations, dest);
      const auto s =
          plan.sources.at(std::ranges::find(plan.sources, name.substr(7), &SourcePlan::name) -
                          plan.sources.begin());
      const auto port = "nl_i_" + s.name + "_";
      const bool one_direction =
          !has_port(h.ir, port + "awvalid") || !has_port(h.ir, port + "arvalid");
      const bool no_id = !has_port(h.ir, port + "arid") && !has_port(h.ir, port + "awid");
      CHECK(((one_direction && no_id) || s.outstanding <= 1));
    }
  }
}

TEST_CASE("A bound destination is a source with one direction and no ID at its ports",
          "[dependency]") {
  auto read_only = single_id;
  read_only.read_only = true;
  const auto plan = plan_of(read_only);
  DependencyGraph graph;
  checked(plan, held(plan), &graph);
  const auto hardware = lower_axi4_exchange_composition(plan);
  REQUIRE(hardware);
  std::size_t seen = 0;
  for (const auto &s : plan.sources) {
    const auto port = "nl_i_" + s.name + "_";
    CHECK_FALSE(has_port(hardware.value().ir, port + "awvalid"));
    CHECK_FALSE(has_port(hardware.value().ir, port + "arid"));
    ++seen;
  }
  CHECK(seen == 2);
  CHECK(std::ranges::any_of(graph.excluded, [](const auto &x) { return x.rule == "X1"; }));
}

namespace {
// The nodes standing for a resource of the plan wait list; empty for one with no node.
std::vector<std::uint32_t> nodes_of_resource(const DependencyGraph &g, const std::string &id) {
  std::vector<std::uint32_t> out;
  const auto named = [&](const std::string &kind, const std::string &key) {
    for (std::uint32_t i = 0; i < g.nodes.size(); ++i)
      if (g.nodes[i].kind == kind && g.nodes[i].key == key)
        out.push_back(i);
  };
  const auto part = [&](std::size_t at) {
    const auto end = id.find('/', at);
    return id.substr(at, end == std::string::npos ? end : end - at);
  };
  if (id.starts_with("graph/")) {
    for (std::uint32_t i = 0; i < g.nodes.size(); ++i)
      if (g.nodes[i].binding == id)
        out.push_back(i);
  } else if (id.starts_with("source/") && id.ends_with("/return")) {
    named("source.staging", part(7));
  } else if (id.starts_with("source/") && id.ends_with("/consumer")) {
    named("env.consumer", part(7));
  } else if (id.starts_with("source/") && (id.ends_with("/read") || id.ends_with("/write"))) {
    named("source.merge", part(7));
  } else if (id.starts_with("burst_service/") &&
             (id.ends_with("/read") || id.ends_with("/write"))) {
    named("target.pool", part(14));
  }
  return out;
}
bool reaches_any(const DependencyGraph &g, const std::vector<std::uint32_t> &from,
                 const std::vector<std::uint32_t> &to) {
  std::vector<char> seen(g.nodes.size(), 0);
  std::vector<std::uint32_t> todo = from;
  for (const auto u : from)
    seen[u] = 1;
  while (!todo.empty()) {
    const auto u = todo.back();
    todo.pop_back();
    if (std::ranges::find(to, u) != to.end())
      return true;
    for (auto e = std::ranges::lower_bound(g.edges, u, {}, &DependencyEdge::from);
         e != g.edges.end() && e->from == u; ++e)
      if (!seen[e->to]) {
        seen[e->to] = 1;
        todo.push_back(e->to);
      }
  }
  return false;
}
} // namespace

TEST_CASE("The plan wait list's capacity waits are paths of the graph", "[dependency]") {
  std::size_t mapped = 0;
  std::map<std::string, std::size_t> left_out;
  for (const auto &file : example_files()) {
    if (file.filename().string().starts_with("scale_"))
      continue;
    INFO(file.filename().string());
    const auto plan = plan_of(read_text(file));
    const auto &g = plan.dependency;
    for (const auto &w : plan.graph.waits) {
      const auto waiter = nodes_of_resource(g, w.from), awaited = nodes_of_resource(g, w.to);
      // Startup and reserved-write waits are not stable-state waits: reset release, and a permit
      // held by the reservation. A wait on or from what has no node is listed below.
      if (w.kind == CrossWaitKind::Startup || w.kind == CrossWaitKind::ReservedWrite)
        continue;
      if (waiter.empty() || awaited.empty()) {
        ++left_out[w.to.substr(0, w.to.find('/'))];
        continue;
      }
      INFO(w.from << " waits " << w.to);
      CHECK(reaches_any(g, awaited, waiter));
      ++mapped;
    }
  }
  CHECK(mapped > 100);
  // Stated: a domain clock, a shaper or marker, a shared bus service and a target's outside
  // are the environment of these resources; the graph takes them as assumptions F3, F4 and F5.
  for (const auto &[kind, count] : left_out) {
    INFO(kind << " " << count);
    CHECK((kind == "domain" || kind == "source" || kind == "burst_service" || kind == "target" ||
           kind == "cut"));
  }
}

TEST_CASE("Each rejection of a wait table is rejected by the graph, or has no form",
          "[dependency]") {
  const auto plan = plan_of(Ends{32, 1, 2, 1});
  // Two storages waiting on each other, as an injected table did (no plan ever produced one).
  auto facts = dependency_facts(plan);
  facts.edges.push_back({{"source.merge", "s0"}, {"target.pool", "t0"}});
  facts.edges.push_back({{"target.pool", "t0"}, {"source.merge", "s0"}});
  CHECK_FALSE(checked(plan, facts).findings.empty());
  // A resource waiting on itself.
  facts = dependency_facts(plan);
  facts.edges.push_back({{"source.merge", "s0"}, {"source.merge", "s0"}});
  CHECK_FALSE(checked(plan, facts).findings.empty());
  // A wait naming an absent resource has no form: the graph's edges come from its own routes, and
  // an alternative naming a node that does not exist stops the build.
  facts = dependency_facts(plan);
  facts.escapes.push_back({{"source.merge", "s0"}, {"target.pool", "t0"}, {"no.such", "node"}});
  CHECK_THROWS_AS(build_dependency_graph(plan, facts), std::logic_error);
}

namespace {
// Reads a response tail's cone for a source: the comparisons with the source field are decided, a
// mask of zero reads nothing, and what stands behind a register is not read (stages are skipped).
class SegmentCone {
public:
  SegmentCone(const ExchangeHardware &h, unsigned source_index) : h(h), flow(2 * source_index + 1) {
    for (const auto &[name, id] : h.bindings)
      if (name.ends_with("/hint.cut"))
        cuts.insert(id.index);
  }
  bool reads(ValueId v) {
    std::set<std::size_t> seen;
    return walk(v, seen);
  }

private:
  const ExchangeHardware &h;
  std::uint64_t flow;
  std::set<std::size_t> cuts;
  // 1 or 0 when known under this source, -1 otherwise.
  int known(ValueId v, unsigned depth = 0) const {
    const auto &value = h.ir.values[v.index];
    if (value.op == Op::Constant)
      return value.literal != 0;
    if (depth > 64)
      return -1;
    if (value.op == Op::Equal) {
      const auto &right = h.ir.values[value.operands[1].index];
      const auto &left = h.ir.values[value.operands[0].index];
      if (right.op == Op::Constant && left.width == h.plan.source_bits && left.width > 1)
        return right.literal == flow;
      return -1;
    }
    if (value.op == Op::BitOr || value.op == Op::BitAnd) {
      const auto a = known(value.operands[0], depth + 1), b = known(value.operands[1], depth + 1);
      const int dominant = value.op == Op::BitOr ? 1 : 0;
      if (a == dominant || b == dominant)
        return dominant;
      return a >= 0 && b >= 0 ? 1 - dominant : -1;
    }
    return -1;
  }
  bool walk(ValueId v, std::set<std::size_t> &seen) {
    if (cuts.contains(v.index))
      return true;
    if (!seen.insert(v.index).second || known(v) == 0)
      return false;
    const auto &value = h.ir.values[v.index];
    if (value.op == Op::State || value.op == Op::Input || value.op == Op::Constant)
      return false;
    for (unsigned i = 0; i < operand_count(value.op); ++i)
      if (walk(value.operands[i], seen))
        return true;
    return false;
  }
};
std::string source_of_destination(const std::string &name) {
  if (name.starts_with("source/"))
    return name.substr(7);
  const auto gt = name.find('>'), end = name.find('/', gt);
  return name.substr(gt + 1, end == std::string::npos ? end : end - gt - 1);
}
struct ConeCount {
  std::size_t compared = 0, released = 0, held = 0;
};
// Whether each response output's candidate releases at a segment end exactly as the table says,
// with the rows the model exports; mismatches by name.
std::vector<std::string> cut_mismatches(const ExchangeHardware &h, const DependencyModel &m,
                                        ConeCount *count = nullptr) {
  std::set<std::pair<std::string, std::string>> ahead;
  for (const auto &[at, dest] : m.ahead)
    ahead.insert(
        {number_name(m.slots, at), source_of_destination(number_name(m.destinations, dest))});
  const auto &plan = h.plan;
  const auto stages = [&](const std::string &from, const std::string &to) {
    const auto link = std::ranges::find(plan.links, "rsp/" + from + ">" + to, &LinkPlan::name);
    return link != plan.links.end() && !link->stages.empty();
  };
  std::vector<std::string> out;
  // A target's own input answers per source; a link between switches carries every packet routed
  // over it, whichever output of the next switch this one is.
  std::map<std::pair<std::string, std::string>, bool> want;
  std::map<std::pair<std::string, std::string>, bool> over_link;
  std::set<std::pair<std::string, std::string>> skipped;
  for (const auto &route : plan.exchange.response.routes) {
    const bool cuts = ahead.contains({"target/" + route.entry, route.exit});
    auto from = route.entry;
    bool staged = false;
    for (std::size_t i = 0; i < route.nodes.size(); ++i) {
      staged = staged || stages(from, route.nodes[i]);
      if (i > 0) {
        auto &row = over_link[{route.nodes[i - 1], route.nodes[i]}];
        row = row || cuts;
      }
      from = route.nodes[i];
    }
    const auto &last = route.nodes.back();
    const auto key = "graph/rsp/" + last + ">endpoint/" + route.exit;
    const auto candidate = route.nodes.size() > 1 ? "node/" + route.nodes[route.nodes.size() - 2]
                                                  : "endpoint/" + route.entry;
    want[{key, candidate}] = false;
    if (staged)
      skipped.insert({key, candidate});
    if (route.nodes.size() == 1)
      want[{key, candidate}] = cuts;
  }
  for (auto &[pair, row] : want)
    if (pair.second.starts_with("node/")) {
      const auto node = pair.first.substr(10, pair.first.find('>') - 10);
      const auto it = over_link.find({pair.second.substr(5), node});
      row = it != over_link.end() && it->second;
    }
  for (const auto &[name, arbiter] : plan.arbiters) {
    if (!arbiter.response || !name.starts_with("rsp/"))
      continue;
    const auto key = "graph/" + name;
    const auto source = name.substr(name.rfind('/') + 1);
    const auto at = std::ranges::find(plan.sources, source, &SourcePlan::name);
    if (at == plan.sources.end())
      continue;
    SegmentCone cone(h, static_cast<unsigned>(at - plan.sources.begin()));
    for (std::size_t i = 0; i < arbiter.candidates.size(); ++i) {
      const auto pair = std::pair{key, arbiter.candidates[i]};
      if (skipped.contains(pair) || !want.contains(pair))
        continue;
      const auto tail = h.bindings.find(key + ".last" + std::to_string(i));
      if (tail == h.bindings.end()) {
        out.push_back(key + " from " + arbiter.candidates[i] + " lacks tail binding");
        continue;
      }
      const bool reads = cone.reads(tail->second);
      if (count) {
        ++count->compared;
        ++(reads ? count->released : count->held);
      }
      if (reads != want.at(pair))
        out.push_back(key + " from " + arbiter.candidates[i] + (reads ? " reads" : " lacks") +
                      " cut");
    }
  }
  return out;
}
} // namespace

TEST_CASE("The exported cut decision is the release cone of the hardware on every example",
          "[.dependency-cone]") {
  ConeCount total;
  for (const auto &file : example_files()) {
    INFO(file.filename().string());
    const auto plan = plan_of(read_text(file));
    if (!plan.dependency.model.present || plan.arbiters.empty())
      continue;
    const auto hardware = lower_axi4_exchange_composition(plan);
    REQUIRE(hardware);
    const auto wrong = cut_mismatches(hardware.value(), plan.dependency.model, &total);
    INFO((wrong.empty() ? std::string() : wrong.front()));
    CHECK(wrong.empty());
  }
  // Interleaving shapes the examples do not all have, including held grants.
  for (const auto &shape : model_shapes()) {
    const auto plan = plan_of(shape);
    const auto hardware = lower_axi4_exchange_composition(plan);
    REQUIRE(hardware);
    const auto wrong = cut_mismatches(hardware.value(), plan.dependency.model, &total);
    INFO((wrong.empty() ? std::string() : wrong.front()));
    CHECK(wrong.empty());
  }
  // Striped region network: packet splitting across stripe members matches its release cone.
  {
    const auto stripe_plan = plan_of(
        "{schema_version: 10, name: stripe_cone, address_width: 32,"
        " arbitration: {policy: round_robin}, reset_ports: [{name: reset_n}],"
        " clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, gated: false}],"
        " initiators: [{name: s0, clock_domain: main, protocol: axi4, data_width: 64,"
        "   max_outstanding: 4, id_width: 4, len_width: 8},"
        "   {name: s1, clock_domain: main, protocol: axi4, data_width: 32,"
        "   max_outstanding: 2, id_width: 4, len_width: 8}],"
        " targets: [{name: m0, clock_domain: main, protocol: axi4, data_width: 64,"
        "   attributes: amba, max_outstanding: 4, id_width: 6, len_width: 8},"
        "   {name: m1, clock_domain: main, protocol: axi4, data_width: 64,"
        "   attributes: amba, max_outstanding: 4, id_width: 6, len_width: 8},"
        "   {name: m2, clock_domain: main, protocol: axi4, data_width: 64,"
        "   attributes: amba, max_outstanding: 4, id_width: 6, len_width: 8},"
        "   {name: m3, clock_domain: main, protocol: axi4, data_width: 64,"
        "   attributes: amba, max_outstanding: 4, id_width: 6, len_width: 8}],"
        " address_stripes: [{name: dram, base: '0x80000000', size: '0x4000', stripe_bytes: 64,"
        "   members: [{target: m0}, {target: m1}, {target: m2}, {target: m3}]}],"
        " connectivity: all, output: {backend: verilog, language: verilog_2001}}");
    REQUIRE(stripe_plan.dependency.model.present);
    const auto stripe_hw = lower_axi4_exchange_composition(stripe_plan);
    REQUIRE(stripe_hw);
    const auto wrong = cut_mismatches(stripe_hw.value(), stripe_plan.dependency.model, &total);
    INFO((wrong.empty() ? std::string() : wrong.front()));
    CHECK(wrong.empty());
  }
  CHECK(total.compared > 100);
  CHECK(total.released > 0);
  CHECK(total.held > 0);
}

TEST_CASE("A striped network dependency graph is acyclic and matches its release cone",
          "[dependency][stripe]") {
  auto plan = plan_of(
      "{schema_version: 10, name: stripe_dep, address_width: 32,"
      " arbitration: {policy: round_robin}, reset_ports: [{name: reset_n}],"
      " clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, gated: false}],"
      " initiators: [{name: s0, clock_domain: main, protocol: axi4, data_width: 64,"
      "   max_outstanding: 4, id_width: 4, len_width: 8}],"
      " targets: [{name: m0, clock_domain: main, protocol: axi4, data_width: 64,"
      "   attributes: amba, max_outstanding: 4, id_width: 6, len_width: 8},"
      "   {name: m1, clock_domain: main, protocol: axi4, data_width: 64,"
      "   attributes: amba, max_outstanding: 4, id_width: 6, len_width: 8},"
      "   {name: m2, clock_domain: main, protocol: axi4, data_width: 64,"
      "   attributes: amba, max_outstanding: 4, id_width: 6, len_width: 8},"
      "   {name: m3, clock_domain: main, protocol: axi4, data_width: 64,"
      "   attributes: amba, max_outstanding: 4, id_width: 6, len_width: 8}],"
      " address_stripes: [{name: dram, base: '0x80000000', size: '0x4000', stripe_bytes: 64,"
      "   members: [{target: m0}, {target: m1}, {target: m2}, {target: m3}]}],"
      " connectivity: all, output: {backend: verilog, language: verilog_2001}}");
  const auto report = check_dependency_graph(plan.dependency);
  CHECK(report.findings.empty());
  CHECK(report.cycle_sets == 0);
  REQUIRE(plan.dependency.model.present);
  const auto hardware = lower_axi4_exchange_composition(plan);
  REQUIRE(hardware);
  const auto wrong = cut_mismatches(hardware.value(), plan.dependency.model);
  INFO((wrong.empty() ? std::string() : wrong.front()));
  CHECK(wrong.empty());
}

TEST_CASE("A forged or missing cut decision differs from the release cone", "[dependency]") {
  const auto plan = plan_of(Ends{64, 4, 2, 4});
  const auto hardware = lower_axi4_exchange_composition(plan);
  REQUIRE(hardware);
  // A plan that calls its targets non-interleaving says no target cuts.
  auto facts = dependency_facts(plan);
  facts.interleaved.assign(facts.interleaved.size(), false);
  CHECK_FALSE(cut_mismatches(hardware.value(), build_dependency_graph(plan, facts).model).empty());
  auto model = plan.dependency.model;
  REQUIRE_FALSE(model.ahead.empty());
  CHECK(cut_mismatches(hardware.value(), model).empty());
  auto missing_tail = hardware.value();
  const auto response = std::ranges::find_if(plan.arbiters, [](const auto &row) {
    return row.second.response && row.first.starts_with("rsp/") &&
           row.first.find(">endpoint/") != std::string::npos;
  });
  REQUIRE(response != plan.arbiters.end());
  REQUIRE(missing_tail.bindings.erase("graph/" + response->first + ".last0") == 1);
  const std::vector<std::string> missing{"graph/" + response->first + " from " +
                                         response->second.candidates.front() +
                                         " lacks tail binding"};
  CHECK(cut_mismatches(missing_tail, model) == missing);
  model.ahead.pop_back();
  CHECK_FALSE(cut_mismatches(hardware.value(), model).empty());
  // A row saying a shared-bus target ends segments, which its grants do not read.
  const auto bus_plan =
      plan_of(read_text(std::string(NOCLOOM_SOURCE_DIR) + "/examples/axi_lite_apb.yaml"));
  const auto bus_hardware = lower_axi4_exchange_composition(bus_plan);
  REQUIRE(bus_hardware);
  auto forged = bus_plan.dependency.model;
  REQUIRE(forged.present);
  CHECK(cut_mismatches(bus_hardware.value(), forged).empty());
  for (const auto &[at, dest, out] : forged.routes)
    if (number_name(forged.slots, at).starts_with("target/"))
      forged.ahead.push_back({at, dest});
  std::ranges::sort(forged.ahead);
  CHECK_FALSE(cut_mismatches(bus_hardware.value(), forged).empty());
}

TEST_CASE("Replay descriptors retain pool entries and share the return stage", "[dependency]") {
  const auto plan = plan_of(
      R"({schema_version: 10, name: shape, address_width: 32, arbitration: {policy: round_robin},
 reset_ports: [{name: reset_n}], test_ports: [{name: test}],
 clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}],
 initiators: [{name: s0, clock_domain: main, protocol: axi4, data_width: 32, max_outstanding: 2,
   id_width: 2, len_width: 8}, {name: s1, clock_domain: main, protocol: axi4, data_width: 32,
   max_outstanding: 2, id_width: 2, len_width: 8}],
 targets: [{name: t0, clock_domain: main, protocol: axi4, data_width: 64, attributes: amba,
   max_outstanding: 2, id_width: 4, len_width: 8, mappings: [{base: '0x0', size: '0x8000'}]},
   {name: t1, clock_domain: main, protocol: axi4, data_width: 32, attributes: amba,
   max_outstanding: 2, id_width: 4, len_width: 8, mappings: [{base: '0x8000', size: '0x8000'}]}],
 connectivity: all, output: {backend: verilog, language: verilog_2001}})");
  const auto &g = plan.dependency;
  CHECK(plan.dependency_report.findings.empty());
  const auto named = [&](const std::string &kind, const std::string &key) {
    const auto it = std::ranges::find_if(
        g.nodes, [&](const auto &n) { return n.kind == kind && n.key == key; });
    REQUIRE(it != g.nodes.end());
    return static_cast<std::uint32_t>(it - g.nodes.begin());
  };
  const auto stored = named("merge.stored", "t0/s0");
  CHECK(std::ranges::any_of(g.edges, [&](const auto &e) {
    return e.from == stored && e.to == named("target.pool", "t0") &&
           e.rule == DependencyRule::StoredRequest;
  }));
  CHECK(std::ranges::any_of(g.edges, [&](const auto &e) {
    return e.to == stored && e.rule == DependencyRule::Downstream;
  }));
  CHECK(reaches_any(g, {stored}, {named("target.pool", "t0")}));
  CHECK(reaches_any(g, {stored}, {named("target.head", "t0/s1")}));
  // A stored word for s0 does not wait for the next word to s0, or the target for itself.
  CHECK_FALSE(reaches_any(g, {stored}, {named("target.head", "t0/s0")}));
  // With grants held across reads, the stored word's wait closes a cycle like any queued word.
  CHECK_FALSE(checked(plan, held(plan)).findings.empty());
}

namespace {
// The completion scope of a shape after one text replacement, which must apply.
std::vector<DependencyPremise> unmet_after(std::string text, const std::string &from,
                                           const std::string &to) {
  const auto at = text.find(from);
  REQUIRE(at != std::string::npos);
  text.replace(at, from.size(), to);
  const auto plan = plan_of(text);
  const auto graph = build_dependency_graph(plan, dependency_facts(plan));
  REQUIRE(graph.model.present);
  return graph.unmet;
}
using Premises = std::vector<std::array<std::string, 3>>;
Premises rows(const std::vector<DependencyPremise> &unmet) {
  Premises out;
  std::ranges::transform(unmet, std::back_inserter(out), [](const DependencyPremise &u) {
    return std::array<std::string, 3>{u.clause, u.subject, u.reason};
  });
  return out;
}
const std::string uh_target =
    "{schema_version: 10, name: shape, address_width: 32, clock_gating: false,"
    " reset_ports: [{name: reset_n}], test_ports: [{name: test}],"
    " clock_domains: [{name: main, clock_port: clk, reset_port: reset_n, test_port: test}],"
    " initiators: [{name: cpu, clock_domain: main, protocol: axi4, data_width: 128, id_width: 4,"
    " len_width: 8, max_outstanding: 4}],"
    " targets: [{name: memory, clock_domain: main, protocol: tl_uh, data_width: 32,"
    " size_width: 4, max_transfer_bytes: 4096, max_outstanding: 3, read_side_effects: true,"
    " mappings: [{base: '0x0', size: '0x10000'}]}],"
    " connectivity: all, output: {backend: verilog, language: verilog_2001}}";
} // namespace

TEST_CASE("The completion scope names each clause of Fair the generated logic breaks",
          "[dependency]") {
  const auto plain = shape_text({32, 2, 4, 2});
  const auto hops = shape_text({32, 2, 4, 2, false, true});
  const std::string s0 = "{name: s0, ", t0 = "{name: t0, ", q = "nodes: [{name: q}]";
  // Bounded policies, no level and answering targets: every clause holds.
  CHECK(unmet_after(plain, s0, s0).empty());
  for (const auto *policy : {"round_robin", "fifo", "rotating_priority"})
    CHECK(
        unmet_after(hops, q,
                    std::string("nodes: [{name: q, arbitration: [{output: endpoint/t0, policy: ") +
                        policy + "}]}]")
            .empty());
  CHECK(rows(unmet_after(hops, q,
                         "nodes: [{name: q, arbitration: [{output: endpoint/t0, policy: "
                         "fixed_priority, priority: [endpoint/s1, endpoint/s0]}]}]")) ==
        Premises{{"arb_fair", "request/q>endpoint/t0", "fixed_priority_has_no_wait_bound"}});
  // Level zero everywhere leaves the policy alone; any higher level starves the lower ones.
  CHECK(unmet_after(plain, s0, s0 + "qos: {levels: {read: 0, write: 0}}, ").empty());
  CHECK(rows(unmet_after(plain, s0, s0 + "qos: {levels: {read: 1, write: 0}}, ")) ==
        Premises{{"arb_fair", "source/s0", "scheduling_levels_let_lower_levels_wait_forever"}});
  // A shaper with any positive rate drains, whatever its burst. At rate zero it holds every
  // transfer after its burst forever. With a marker it picks levels and holds nothing.
  const auto qos = [&](const std::string &fields) {
    return rows(unmet_after(plain, s0, s0 + "qos: {" + fields + "}, "));
  };
  const Premises held{{"arb_fair", "source/s0", "shaper_without_rate_holds_later_transfers"}};
  CHECK(qos("shaper: {bytes_per_1024_cycles: 1, burst_bytes: 0}").empty());
  CHECK(qos("shaper: {bytes_per_32768_cycles: 1, burst_bytes: 0}").empty());
  CHECK(qos("shaper: {bytes_per_1024_cycles: 0, burst_bytes: 0}") == held);
  CHECK(qos("shaper: {bytes_per_32768_cycles: 0, burst_bytes: 65535}") == held);
  CHECK(qos("shaper: {bytes_per_1024_cycles: 0, burst_bytes: 0}, marker: {under_level: 1,"
            " over_level: 0, threshold_percent: 50}") ==
        Premises{{"arb_fair", "source/s0", "scheduling_levels_let_lower_levels_wait_forever"}});
  // The library's default shaper sets no rate field: a rate of zero.
  auto unrated = plan_of(plain);
  unrated.sources.at(0).qos.shaper = QosShaper{};
  CHECK(rows(build_dependency_graph(unrated, dependency_facts(unrated)).unmet) == held);
  // A timeout answers with on_expiry: error. With on_expiry: report the target never answers
  // after expiry, except a TL-UH target, which keeps taking normal completions.
  CHECK(unmet_after(plain, t0, t0 + "timeout: {cycles: 1024, on_expiry: error}, ").empty());
  CHECK(rows(unmet_after(plain, t0, t0 + "timeout: {cycles: 1024}, ")) ==
        Premises{{"answer", "target/t0", "timeout_on_expiry_report_never_answers"},
                 {"pool_fair", "target/t0", "timeout_on_expiry_report_never_answers"}});
  CHECK(unmet_after(uh_target, "{name: memory, ", "{name: memory, ").empty());
  CHECK(unmet_after(uh_target, "{name: memory, ", "{name: memory, timeout: {cycles: 1024}, ")
            .empty());
  // The artifact applies the theorems only with a model and nothing unmet.
  const auto plan = plan_of(plain);
  auto graph = build_dependency_graph(plan, dependency_facts(plan));
  const auto report = check_dependency_graph(graph);
  const auto applies = "\"completion\": {\n  \"theorems\": [\"completes\", \"delivered\"],\n"
                       "  \"applies\": true,\n  \"unmet\": []\n }";
  CHECK(dependency_graph_json(graph, report, "m", "", "", "").find(applies) != std::string::npos);
  graph.unmet.push_back({"answer", "target/t0", "timeout_on_expiry_report_never_answers"});
  const auto text = dependency_graph_json(graph, report, "m", "", "", "");
  CHECK(text.find("\"applies\": false") != std::string::npos);
  CHECK(text.find("{\"clause\": \"answer\", \"subject\": \"target/t0\", \"reason\": "
                  "\"timeout_on_expiry_report_never_answers\"}") != std::string::npos);
  graph.unmet.clear();
  graph.model = {};
  CHECK(dependency_graph_json(graph, report, "m", "", "", "").find("\"applies\": false") !=
        std::string::npos);
}

TEST_CASE("Separate paths name the write and the read arbiter of an unmet output", "[dependency]") {
  auto text = shape_text({32, 2, 4, 2, false, true});
  const auto swap = [&](const std::string &from, const std::string &to) {
    const auto at = text.find(from);
    REQUIRE(at != std::string::npos);
    text.replace(at, from.size(), to);
  };
  swap("nodes: [{name: q}]", "nodes: [{name: q, arbitration: [{output: endpoint/t0, policy: "
                             "fixed_priority, priority: [endpoint/s1, endpoint/s0]}]}]");
  swap("connectivity: all,", "connectivity: all, read_write: separate,");
  const auto plan = plan_of(text);
  REQUIRE(plan.exchange.separate());
  auto graph = build_dependency_graph(plan, dependency_facts(plan));
  CHECK_FALSE(graph.model.present);
  const std::string reason = "fixed_priority_has_no_wait_bound";
  CHECK(rows(graph.unmet) == Premises{{"arb_fair", "request/q>endpoint/t0", reason},
                                      {"arb_fair", "request/q>endpoint/t0/read", reason}});
  // The file lists two different rows.
  const auto file = dependency_graph_json(graph, check_dependency_graph(graph), "m", "", "", "");
  for (const auto *subject : {"request/q>endpoint/t0\"", "request/q>endpoint/t0/read\""}) {
    const auto first = file.find(std::string("\"subject\": \"") + subject);
    REQUIRE(first != std::string::npos);
    CHECK(file.find(std::string("\"subject\": \"") + subject, first + 1) == std::string::npos);
  }
}

TEST_CASE("A join on one undivided stream does not block the other path", "[dependency]") {
  // A wide source and an APB target behind two shared switches: a separate link between them
  // divides one stream at qa and joins it at qb. A response grant there holds across a read.
  const auto text = [](const std::string &qa, const std::string &link) {
    return "{schema_version: 10, name: mix, address_width: 32, reset_ports: [{name: reset_n}],"
           " test_ports: [{name: test}], clock_domains: [{name: main, clock_port: clk_main,"
           " reset_port: reset_n, test_port: test}], initiators: [{name: s0, clock_domain: main,"
           " protocol: axi4, data_width: 64, id_width: 2, len_width: 8, max_outstanding: 4}],"
           " targets: [{name: t0, clock_domain: main, protocol: apb4, data_width: 32,"
           " attributes: amba, mappings: [{base: '0x0', size: '0x1000'}]}], connectivity: all,"
           " topology: {request: {nodes: [{name: qa" +
           qa + "}, {name: qb}], links: [{from: qa, to: qb, read_write: separate" + link +
           "}], entries: [{endpoint: s0, node: qa}], exits: [{endpoint: t0, node: qb}]},"
           " response: mirror}, output: {backend: verilog, language: verilog_2001}}";
  };
  // The contention edges from a join grant: the words it keeps out of the join.
  const auto kept_out = [](const NetworkPlan &plan) {
    const auto &g = plan.dependency;
    return std::ranges::count_if(g.edges, [&](const DependencyEdge &e) {
      return e.rule == DependencyRule::Contention && g.nodes[e.from].kind == "join.held";
    });
  };
  const auto one = plan_of(text("", ""));
  CHECK(one.dependency_report.findings.empty());
  CHECK(kept_out(one) == 0);
  // A pipe stores words of each path, and a separate qa offers the paths from two arbiters.
  const auto piped = plan_of(text("", ", pipeline: {slice: full}"));
  CHECK(piped.dependency_report.findings.empty());
  CHECK(kept_out(piped) == 4);
  CHECK(kept_out(plan_of(text(", read_write: separate", ""))) == 2);
}

TEST_CASE("A target join on one undivided stream does not block the other path", "[dependency]") {
  // Separate response paths make s0, s1 and t0 split endpoints. The request link into t0 comes
  // from the shared switch q undivided, so t0 divides one stream and joins it again.
  const auto text = [](const std::string &q) {
    return "{schema_version: 10, name: mix, address_width: 32, reset_ports: [{name: reset_n}],"
           " test_ports: [{name: test}], clock_domains: [{name: main, clock_port: clk_main,"
           " reset_port: reset_n, test_port: test}], initiators: [{name: s0, clock_domain: main,"
           " protocol: axi4, data_width: 32, id_width: 2, len_width: 8}, {name: s1,"
           " clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 8}],"
           " targets: [{name: t0, clock_domain: main, protocol: apb4, data_width: 32,"
           " attributes: amba, mappings: [{base: '0x0', size: '0x1000'}]}], connectivity: all,"
           " topology: {request: {nodes: [{name: q" +
           q +
           "}], links: [], entries: [{endpoint: s0, node: q}, {endpoint: s1, node: q}],"
           " exits: [{endpoint: t0, node: q}]}, response: {nodes: [{name: r, read_write:"
           " separate}], links: [], entries: [{endpoint: t0, node: r}], exits: [{endpoint:"
           " s0, node: r}, {endpoint: s1, node: r}]}}, output: {backend: verilog,"
           " language: verilog_2001}}";
  };
  const auto kept_out = [](const NetworkPlan &plan) {
    const auto &g = plan.dependency;
    return std::ranges::count_if(g.edges, [&](const DependencyEdge &e) {
      return e.rule == DependencyRule::Contention && g.nodes[e.from].kind == "join.held" &&
             g.nodes[e.to].kind == "target.join";
    });
  };
  const auto one = plan_of(text(""));
  CHECK(one.dependency_report.findings.empty());
  CHECK(kept_out(one) == 0);
  // From a separate q the two paths reach t0 from two arbiters.
  CHECK(kept_out(plan_of(text(", read_write: separate"))) == 2);
}

TEST_CASE("Model capacities count the pipes in front of a slot and each target's contexts",
          "[dependency]") {
  const auto capacity = [](const DependencyModel &m, const std::string &slot,
                           const std::vector<std::pair<std::uint32_t, unsigned>> &table) {
    const auto named = std::ranges::find(m.slots, slot, [](const auto &s) { return s.second; });
    REQUIRE(named != m.slots.end());
    const auto row = std::ranges::find(table, named->first, [](const auto &r) { return r.first; });
    REQUIRE(row != table.end());
    return row->second;
  };
  for (const bool pipes : {false, true}) {
    const auto plan = plan_of(Ends{32, 2, 4, 3, false, true, pipes});
    const auto m = build_dependency_graph(plan, dependency_facts(plan)).model;
    REQUIRE(m.present);
    CHECK(m.caps.size() == m.slots.size());
    // A full pipe holds two words of the link word behind it. No pipe still holds one.
    // Response nodes a, c, d0 and d1 are rsp_node0 to rsp_node3.
    for (const auto *link : {"rsp/rsp_node0>rsp_node2", "rsp/rsp_node0>rsp_node3",
                             "rsp/rsp_node1>rsp_node2", "rsp/rsp_node1>rsp_node3"})
      CHECK(capacity(m, link, m.caps) == (pipes ? 2U : 1U));
    for (const auto *slot : {"source/s0", "source/s1", "target/t0", "target/t1"})
      CHECK(capacity(m, slot, m.caps) == 1U);
    // An AXI4 target keeps a context until its final response leaves: its own K.
    for (const auto *slot : {"target/t0", "target/t1"})
      CHECK(capacity(m, slot, m.pool_caps) == 3U);
  }
  // A target's response pipe holds words of its response slot.
  auto text = shape_text({32, 2, 4, 3});
  text.replace(text.find("{name: t0, "), 11, "{name: t0, pipes: {response: {slice: full}}, ");
  const auto piped = plan_of(text);
  const auto p = build_dependency_graph(piped, dependency_facts(piped)).model;
  REQUIRE(p.present);
  CHECK(capacity(p, "target/t0", p.caps) == 2U);
  CHECK(capacity(p, "target/t1", p.caps) == 1U);
  CHECK(capacity(p, "target/t0", p.pool_caps) == 3U);
  // An APB target frees its context when the bus completes: a waiting response holds one more.
  const auto apb =
      plan_of(read_text(std::string(NOCLOOM_SOURCE_DIR) + "/examples/apb_simple.yaml"));
  const auto m = build_dependency_graph(apb, dependency_facts(apb)).model;
  REQUIRE(m.present);
  REQUIRE_FALSE(m.pool_caps.empty());
  for (const auto &[slot, contexts] : m.pool_caps)
    CHECK(contexts == 1U + capacity(m, m.slots.at(slot).second, m.caps));
}

TEST_CASE("The endpoint view is closed and acyclic on every example", "[dependency]") {
  for (const auto &file : example_files()) {
    INFO(file.filename().string());
    const auto plan = plan_of(read_text(file));
    const auto &g = plan.dependency;
    const auto view = endpoint_view(g);
    CHECK_FALSE(view.nodes.empty());
    CHECK_FALSE(view.edges.empty());
    CHECK(std::ranges::is_sorted(view.nodes));
    for (const auto u : view.nodes)
      CHECK(g.nodes[u].kind.starts_with("endpoint."));
    for (const auto &e : view.edges) {
      CHECK(dependency_rule(e.rule).level == "endpoint");
      CHECK(std::ranges::binary_search(view.nodes, e.from));
      CHECK(std::ranges::binary_search(view.nodes, e.to));
      CHECK(std::ranges::find(g.edges, e) != g.edges.end());
    }
    for (const auto &e : g.edges)
      if (dependency_rule(e.rule).level != "endpoint") {
        CHECK_FALSE(g.nodes[e.from].kind.starts_with("endpoint."));
        CHECK_FALSE(g.nodes[e.to].kind.starts_with("endpoint."));
      }
    CHECK(plan.endpoint_view_report.cycles.empty());
    CHECK(check_endpoint_view(g).cycles.empty());
  }
}

TEST_CASE("An edge crossing the endpoint view boundary fails the closure check", "[dependency]") {
  const auto plan = plan_of(Ends{32, 1, 2, 1});
  const auto find_node = [](const DependencyGraph &g, const std::string &kind) -> std::uint32_t {
    const auto it = std::ranges::find(g.nodes, kind, &DependencyNode::kind);
    REQUIRE(it != g.nodes.end());
    return static_cast<std::uint32_t>(it - g.nodes.begin());
  };
  auto cross_endpoint = plan.dependency;
  const auto ep = find_node(cross_endpoint, "endpoint.target.req");
  const auto hw = find_node(cross_endpoint, "target.pool");
  cross_endpoint.edges.push_back({ep, hw, DependencyRule::External, 0});
  CHECK_THROWS_AS(endpoint_view(cross_endpoint), std::logic_error);
  auto cross_micro = plan.dependency;
  cross_micro.edges.push_back({hw, ep, DependencyRule::PoolWait, 0});
  CHECK_THROWS_AS(endpoint_view(cross_micro), std::logic_error);
}

TEST_CASE("check_endpoint_view reports every strongly connected set in declaration order",
          "[dependency]") {
  // Two isolated endpoint pairs so the two cycles live in disjoint strongly connected sets, each
  // with its own first declared wait.
  const auto split_plan = plan_of(
      "{schema_version: 10, name: two_pairs, address_width: 32, reset_ports: [{name: reset_n}],"
      " test_ports: [{name: test}], clock_domains: [{name: main, clock_port: clk_main,"
      " reset_port: reset_n, test_port: test}], initiators: [{name: s0, clock_domain: main,"
      " protocol: axi4, data_width: 32, id_width: 2, len_width: 8}, {name: s1, clock_domain: main,"
      " protocol: axi4, data_width: 32, id_width: 2, len_width: 8}], targets: [{name: t0,"
      " clock_domain: main, protocol: axi4, data_width: 32, attributes: amba, id_width: 4,"
      " len_width: 8, mappings: [{base: '0x0', size: '0x1000'}]}, {name: t1, clock_domain: main,"
      " protocol: axi4, data_width: 32, attributes: amba, id_width: 4, len_width: 8,"
      " mappings: [{base: '0x1000', size: '0x1000'}]}], connectivity: {s0: [t0], s1: [t1]},"
      " output: {backend: verilog, language: verilog_2001}}");
  auto split_facts = dependency_facts(split_plan);
  split_facts.components = {
      {"first",
       {"s0"},
       {"t0"},
       {{{EndpointRole::Target, "t0", ChannelDirection::Request},
         {EndpointRole::Initiator, "s0", ChannelDirection::Request}}}},
      {"second",
       {"s1"},
       {"t1"},
       {{{EndpointRole::Target, "t1", ChannelDirection::Request},
         {EndpointRole::Initiator, "s1", ChannelDirection::Request}}}},
  };
  const auto graph = build_dependency_graph(split_plan, split_facts);
  const auto view_report = check_endpoint_view(graph);
  REQUIRE(view_report.cycles.size() == 2);
  CHECK(view_report.cycles[0].declared_wait == 0U);
  CHECK(view_report.cycles[1].declared_wait == 1U);
  CHECK(view_report.cycles[0].finding.level == "endpoint");
  CHECK(view_report.cycles[1].finding.level == "endpoint");
  CHECK(has_rule(view_report.cycles[0].finding, DependencyRule::External));
  CHECK(has_rule(view_report.cycles[1].finding, DependencyRule::External));
  // Even with a hardware cycle present in the full graph, check_endpoint_view inspects only the
  // endpoint view and reports the same two sets.
  auto both_facts = split_facts;
  both_facts.segment_ends.assign(both_facts.segment_ends.size(), false);
  const auto both_graph = build_dependency_graph(split_plan, both_facts);
  CHECK(check_endpoint_view(both_graph).cycles.size() == 2);
  // Checking the endpoint view of an acyclic plan keeps the full graph's rank certificate intact.
  CHECK(split_plan.endpoint_view_report.cycles.empty());
  for (const auto &e : split_plan.dependency.edges)
    CHECK(split_plan.dependency.nodes[e.from].rank < split_plan.dependency.nodes[e.to].rank);
}

namespace {
struct ViewConeCount {
  std::size_t links = 0, staged_links = 0, view_edges = 0, hw_edges = 0;
};
using ViewEdgeKey = std::tuple<std::string, std::string, std::string, std::string>;
std::string format_view_edge(const ViewEdgeKey &e) {
  return std::get<0>(e) + "(" + std::get<1>(e) + ") -> " + std::get<2>(e) + "(" + std::get<3>(e) +
         ")";
}
// Bidirectional check between endpoint_view(graph) and the lowered ExchangeHardware netlist:
// 1. Every planned link (including links with pipes, width adapters and clock crossings) connects
//    its input ready to its output ready through its stages.
// 2. Every local hop ready dependence (link/output/endpoint) and target response-to-request
//    dependence in the netlist matches endpoint_view(graph) in both directions.
std::vector<std::string> view_cone_mismatches(const ExchangeHardware &h,
                                              const DependencyGraph &graph,
                                              ViewConeCount *count = nullptr) {
  const auto &ir = h.ir;
  const auto &plan = h.plan;
  std::vector<std::string> out;

  // Map every view boundary ValueId to the object(s) it represents.
  std::map<std::size_t, std::vector<std::string>> link_in_of, link_out_of, output_of;
  std::map<std::size_t, std::vector<std::string>> target_req_of, target_rsp_of, source_rsp_of;
  std::set<std::size_t> link_in_valids, link_out_valids;
  std::set<std::size_t> link_in_readies, link_out_readies, output_readies;
  std::set<std::size_t> target_req_readies, target_rsp_readies, source_rsp_readies;

  struct LinkBindings {
    std::string name;
    std::size_t in_valid = 0, in_ready = 0, out_valid = 0, out_ready = 0;
    bool staged = false;
  };
  std::vector<LinkBindings> links;
  for (const auto &link : plan.links) {
    const auto iv = h.bindings.find("view/link/" + link.name + ".in.valid");
    const auto ir_b = h.bindings.find("view/link/" + link.name + ".in.ready");
    const auto ov = h.bindings.find("view/link/" + link.name + ".out.valid");
    const auto or_b = h.bindings.find("view/link/" + link.name + ".out.ready");
    if (iv == h.bindings.end() || ir_b == h.bindings.end() || ov == h.bindings.end() ||
        or_b == h.bindings.end()) {
      out.push_back("link " + link.name + " lacks view ready/valid binding");
      continue;
    }
    LinkBindings lb{link.name,        iv->second.index,   ir_b->second.index,
                    ov->second.index, or_b->second.index, !link.stages.empty()};
    link_in_valids.insert(lb.in_valid);
    link_out_valids.insert(lb.out_valid);
    link_in_readies.insert(lb.in_ready);
    link_out_readies.insert(lb.out_ready);
    link_in_of[lb.in_ready].push_back(link.name);
    link_out_of[lb.out_ready].push_back(link.name);
    links.push_back(std::move(lb));
  }

  std::vector<std::pair<std::string, std::size_t>> outputs;
  for (const auto &[key, id] : h.bindings) {
    if (!key.starts_with("view/output/") || !key.ends_with(".ready"))
      continue;
    const auto name = key.substr(12, key.size() - 18);
    outputs.emplace_back(name, id.index);
    output_readies.insert(id.index);
    output_of[id.index].push_back(name);
  }

  std::map<std::string, std::vector<std::size_t>> source_reqs, target_reqs, target_rsps;
  for (const auto &s : plan.sources) {
    for (const auto *suffix : {".req.ready", ".req_read.ready"})
      if (const auto it = h.bindings.find("view/source/" + s.name + suffix); it != h.bindings.end())
        source_reqs[s.name].push_back(it->second.index);
    for (const auto *suffix : {"/write.response_ready", "/read.response_ready"})
      if (const auto it = h.bindings.find("source/" + s.name + suffix); it != h.bindings.end()) {
        source_rsp_readies.insert(it->second.index);
        source_rsp_of[it->second.index].push_back(s.name);
      }
  }
  for (const auto &t : plan.targets) {
    for (const auto *suffix : {".req.ready", ".req_read.ready"})
      if (const auto it = h.bindings.find("view/target/" + t.name + suffix);
          it != h.bindings.end()) {
        target_reqs[t.name].push_back(it->second.index);
        target_req_readies.insert(it->second.index);
        target_req_of[it->second.index].push_back(t.name);
      }
    for (const auto *suffix : {".rsp.ready", ".rsp_read.ready"})
      if (const auto it = h.bindings.find("view/target/" + t.name + suffix);
          it != h.bindings.end()) {
        target_rsps[t.name].push_back(it->second.index);
        target_rsp_readies.insert(it->second.index);
        target_rsp_of[it->second.index].push_back(t.name);
      }
  }

  std::vector<std::uint32_t> mark(ir.values.size(), 0);
  std::uint32_t stamp = 0;
  std::vector<std::size_t> stack;

  // Walk from start through combinational ops (and Op::State::next when follow_state is true).
  // `stop(id, depth)` returns true to stop expanding past `id` (after recording any hit).
  const auto walk = [&](std::size_t start, bool follow_state, auto &&stop) {
    ++stamp;
    stack.clear();
    mark[start] = stamp;
    if (stop(start, 0U))
      return;
    stack.push_back(start);
    while (!stack.empty()) {
      const auto at = stack.back();
      stack.pop_back();
      const auto &v = ir.values[at];
      const auto push = [&](std::size_t next) {
        if (mark[next] == stamp)
          return;
        mark[next] = stamp;
        if (!stop(next, 1U))
          stack.push_back(next);
      };
      if (v.op == Op::State) {
        if (follow_state)
          push(ir.states[v.state.index].next.index);
        continue;
      }
      if (v.op == Op::Input || v.op == Op::Constant || v.op == Op::ClockGate)
        continue;
      for (unsigned k = 0; k < operand_count(v.op); ++k)
        push(v.operands[k].index);
    }
  };

  // 1. Every planned link connects in.ready to out.ready (combinationally or through stage states).
  for (const auto &lb : links) {
    if (count) {
      ++count->links;
      if (lb.staged)
        ++count->staged_links;
    }
    bool reached = false;
    walk(lb.in_ready, true, [&](std::size_t id, unsigned depth) {
      if (id == lb.out_ready) {
        reached = true;
        return true;
      }
      if (depth == 0)
        return false;
      return id == lb.in_valid || link_out_readies.contains(id) || output_readies.contains(id) ||
             target_req_readies.contains(id) || target_rsp_readies.contains(id) ||
             source_rsp_readies.contains(id);
    });
    if (!reached)
      out.push_back("link " + lb.name + " in.ready does not depend on out.ready");
  }

  std::set<ViewEdgeKey> hw_edges;
  // 2. Output -> outgoing link (`endpoint.link` blocks `endpoint.output`).
  for (const auto &[name, ready_id] : outputs) {
    walk(ready_id, false, [&](std::size_t id, unsigned) {
      if (const auto it = link_in_of.find(id); it != link_in_of.end()) {
        for (const auto &link_name : it->second)
          hw_edges.insert({"endpoint.link", link_name, "endpoint.output", name});
        return true;
      }
      return false;
    });
  }

  // 3. Incoming link -> switch output / target.req / source.rsp.
  // A wire link leaving an output shares its ValueId with that output, so outputs are matched only
  // after at least one combinational step (through the switch's readies / hop merge). When a wire
  // exit link shares its ValueId with the output that feeds it, matching the output first keeps
  // the hop local and does not skip across the exit link to the target.
  for (const auto &lb : links) {
    walk(lb.out_ready, false, [&](std::size_t id, unsigned depth) {
      if (depth > 0) {
        if (const auto it = output_of.find(id); it != output_of.end()) {
          for (const auto &o_name : it->second)
            hw_edges.insert({"endpoint.output", o_name, "endpoint.link", lb.name});
          return true;
        }
      }
      bool hit = false;
      if (const auto it = target_req_of.find(id); it != target_req_of.end()) {
        for (const auto &t_name : it->second)
          hw_edges.insert({"endpoint.target.req", t_name, "endpoint.link", lb.name});
        hit = true;
      }
      if (const auto it = source_rsp_of.find(id); it != source_rsp_of.end()) {
        for (const auto &s_name : it->second)
          hw_edges.insert({"endpoint.source.rsp", s_name, "endpoint.link", lb.name});
        hit = true;
      }
      return hit;
    });
  }

  // 4. Source request -> entry link (`endpoint.link` blocks `endpoint.source.req`).
  for (const auto &[s_name, starts] : source_reqs) {
    for (const auto start : starts) {
      walk(start, false, [&](std::size_t id, unsigned) {
        if (const auto it = link_in_of.find(id); it != link_in_of.end()) {
          for (const auto &link_name : it->second)
            hw_edges.insert({"endpoint.link", link_name, "endpoint.source.req", s_name});
          return true;
        }
        return false;
      });
    }
  }

  // 5. Target response -> entry link (`endpoint.link` blocks `endpoint.target.rsp`).
  for (const auto &[t_name, starts] : target_rsps) {
    for (const auto start : starts) {
      walk(start, false, [&](std::size_t id, unsigned) {
        if (const auto it = link_in_of.find(id); it != link_in_of.end()) {
          for (const auto &link_name : it->second)
            hw_edges.insert({"endpoint.link", link_name, "endpoint.target.rsp", t_name});
          return true;
        }
        return false;
      });
    }
  }

  // Map each storage state output to its owning resource so target cones never escape through
  // incoming request data into switch arbiters, sources, link stages or other targets.
  std::map<std::size_t, std::string_view> state_owner;
  for (const auto &s : h.storage) {
    for (const auto q : s.payload)
      state_owner.try_emplace(q.index, s.resource);
    for (const auto q : s.control)
      state_owner.try_emplace(q.index, s.resource);
  }
  const auto owns_target_state = [](std::string_view resource, const std::string &target) {
    const auto matches = [&](std::string_view prefix) {
      return resource.starts_with(prefix) && resource.substr(prefix.size()).starts_with(target) &&
             (resource.size() == prefix.size() + target.size() ||
              resource[prefix.size() + target.size()] == '/');
    };
    return matches("target/") || matches("burst_service/") || matches("log_bank/bank/") ||
           matches("cut/log_bank/");
  };

  // 6. Target response_blocks_accept: target.req.ready depends on target.rsp.ready through
  //    target occupancy/context states, without escaping through incoming link valids or
  //    non-target states.
  for (const auto &[t_name, starts] : target_reqs) {
    for (const auto start : starts) {
      walk(start, true, [&](std::size_t id, unsigned depth) {
        if (const auto it = target_rsp_of.find(id); it != target_rsp_of.end()) {
          for (const auto &rsp_t : it->second)
            hw_edges.insert({"endpoint.target.rsp", rsp_t, "endpoint.target.req", t_name});
          return true;
        }
        if (depth == 0)
          return false;
        if (const auto it = state_owner.find(id);
            it != state_owner.end() && !owns_target_state(it->second, t_name))
          return true;
        return link_out_valids.contains(id) || link_in_readies.contains(id) ||
               output_readies.contains(id) || source_rsp_readies.contains(id);
      });
    }
  }

  // Extract all non-external edges of endpoint_view(graph) and compare in both directions.
  const auto view = endpoint_view(graph);
  std::set<ViewEdgeKey> view_edges;
  for (const auto &e : view.edges) {
    if (e.rule == DependencyRule::External)
      continue;
    const auto &from = graph.nodes[e.from], &to = graph.nodes[e.to];
    view_edges.insert({from.kind, from.key, to.kind, to.key});
  }
  if (count) {
    count->view_edges += view_edges.size();
    count->hw_edges += hw_edges.size();
  }
  for (const auto &e : hw_edges)
    if (!view_edges.contains(e))
      out.push_back("netlist dependence missing from endpoint view: " + format_view_edge(e));
  for (const auto &e : view_edges)
    if (!hw_edges.contains(e))
      out.push_back("endpoint view edge absent from netlist cone: " + format_view_edge(e));
  return out;
}

std::vector<std::string> liveness_shapes() {
  const auto axi = [](const std::string &name, const std::string &sources,
                      const std::string &targets, bool gating = false,
                      const std::string &extra = "") {
    return "{schema_version: 10, name: " + name +
           ", address_width: 32, arbitration: {policy: round_robin}, clock_gating: " +
           std::string(gating ? "true" : "false") +
           ", reset_ports: [{name: reset_n}], test_ports: [{name: test}],"
           " clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n,"
           " test_port: test}], initiators: [" +
           sources + "], targets: [" + targets + "], connectivity: all," + extra +
           " output: {backend: verilog, language: verilog_2001}}";
  };
  const std::string s32 = "{name: s0, clock_domain: main, protocol: axi4, data_width: 32, "
                          "max_outstanding: 2, id_width: 1, len_width: 4}";
  const std::string s32b = "{name: s1, clock_domain: main, protocol: axi4, data_width: 32, "
                           "max_outstanding: 2, id_width: 1, len_width: 4}";
  const std::string t32 = "{name: t0, clock_domain: main, protocol: axi4, data_width: 32, "
                          "attributes: amba, max_outstanding: 2, id_width: 4, len_width: 4, "
                          "mappings: [{base: '0x0', size: '0x1000'}]}";
  const std::string t32b = "{name: t1, clock_domain: main, protocol: axi4, data_width: 32, "
                           "attributes: amba, max_outstanding: 2, id_width: 4, len_width: 4, "
                           "mappings: [{base: '0x1000', size: '0x1000'}]}";
  return {
      axi("l1_plain", s32 + ", " + s32b, t32 + ", " + t32b),
      axi("l4_gated_merge",
          "{name: s0, clock_domain: main, protocol: axi4, data_width: 32, max_outstanding: 2, "
          "id_width: 1, len_width: 8, access: read_only}",
          "{name: t0, clock_domain: main, protocol: axi4, data_width: 256, attributes: amba, "
          "max_outstanding: 2, id_width: 4, len_width: 8, mappings: [{base: '0x0', size: "
          "'0x1000'}]}, " +
              t32b,
          true),
      axi("l8_upgrade",
          "{name: s0, clock_domain: main, protocol: axi4, data_width: 32, max_outstanding: 2, "
          "id_width: 1, len_width: 4, qos: {shaper: {bytes_per_1024_cycles: 4096, burst_bytes: "
          "16}, marker: {under_level: 3, over_level: 0, threshold_percent: 0}}}",
          t32),
      // Mixed link (write + read lanes) and separate read/write paths with pipes.
      axi("mixed_piped", s32 + ", " + s32b, t32 + ", " + t32b, false,
          " topology: {request: {nodes: [{name: qa}, {name: qb}], links: [{from: qa, to: qb, "
          "read_write: separate, pipeline: {slice: full}}], entries: [{endpoint: s0, node: qa}, "
          "{endpoint: s1, node: qa}], exits: [{endpoint: t0, node: qb}, {endpoint: t1, node: "
          "qb}]}, response: mirror},"),
      axi("separate_piped", s32 + ", " + s32b, t32 + ", " + t32b, false,
          " read_write: separate, topology: {request: {nodes: [{name: qa}, {name: qb}], links: "
          "[{from: qa, to: qb, pipeline: {slice: full}}], entries: [{endpoint: s0, node: qa}, "
          "{endpoint: s1, node: qa}], exits: [{endpoint: t0, node: qb}, {endpoint: t1, node: "
          "qb}]}, response: mirror},"),
  };
}
} // namespace

TEST_CASE("The endpoint wait view matches the lowered netlist cone on every example and shape",
          "[.dependency-view-cone]") {
  ViewConeCount total;
  for (const auto &file : example_files()) {
    INFO(file.filename().string());
    const auto plan = plan_of(read_text(file));
    const auto hardware = lower_axi4_exchange_composition(plan);
    REQUIRE(hardware);
    const auto wrong = view_cone_mismatches(hardware.value(), plan.dependency, &total);
    INFO((wrong.empty() ? std::string() : wrong.front()));
    CHECK(wrong.empty());
  }
  for (const auto &shape : model_shapes()) {
    const auto plan = plan_of(shape);
    const auto hardware = lower_axi4_exchange_composition(plan);
    REQUIRE(hardware);
    const auto wrong = view_cone_mismatches(hardware.value(), plan.dependency, &total);
    INFO((wrong.empty() ? std::string() : wrong.front()));
    CHECK(wrong.empty());
  }
  for (const auto &yaml : liveness_shapes()) {
    const auto plan = plan_of(yaml);
    const auto hardware = lower_axi4_exchange_composition(plan);
    REQUIRE(hardware);
    const auto wrong = view_cone_mismatches(hardware.value(), plan.dependency, &total);
    INFO((wrong.empty() ? std::string() : wrong.front()));
    CHECK(wrong.empty());
  }
  CHECK(total.links > 100);
  CHECK(total.staged_links > 20);
  CHECK(total.view_edges == total.hw_edges);
  CHECK(total.view_edges > 500);
}

TEST_CASE("Dropped or forged endpoint view edges fail the netlist cone check", "[dependency]") {
  const auto plan = plan_of(Ends{32, 2, 2, 2, false, true, true});
  const auto hardware = lower_axi4_exchange_composition(plan);
  REQUIRE(hardware);
  CHECK(view_cone_mismatches(hardware.value(), plan.dependency).empty());

  // Mutation: drop response_blocks_accept edges.
  auto no_rba = plan.dependency;
  const auto removed_rba = std::erase_if(no_rba.edges, [](const DependencyEdge &e) {
    return e.rule == DependencyRule::ResponseBlocksAccept;
  });
  REQUIRE(removed_rba > 0);
  CHECK_FALSE(view_cone_mismatches(hardware.value(), no_rba).empty());

  // Mutation: drop an endpoint.output hop of a route (removing edges touching one endpoint.output).
  auto no_output = plan.dependency;
  const auto out_it = std::ranges::find(no_output.nodes, "endpoint.output", &DependencyNode::kind);
  REQUIRE(out_it != no_output.nodes.end());
  const auto out_id = static_cast<std::uint32_t>(out_it - no_output.nodes.begin());
  const auto removed_out = std::erase_if(
      no_output.edges, [&](const DependencyEdge &e) { return e.from == out_id || e.to == out_id; });
  REQUIRE(removed_out >= 2);
  CHECK_FALSE(view_cone_mismatches(hardware.value(), no_output).empty());

  // Mutation: add a spurious view edge between two unrelated targets.
  auto spurious = plan.dependency;
  const auto find_node = [&](const std::string &kind, const std::string &key) {
    const auto it = std::ranges::find_if(
        spurious.nodes, [&](const DependencyNode &n) { return n.kind == kind && n.key == key; });
    REQUIRE(it != spurious.nodes.end());
    return static_cast<std::uint32_t>(it - spurious.nodes.begin());
  };
  spurious.edges.push_back({find_node("endpoint.target.rsp", "t0"),
                            find_node("endpoint.target.req", "t1"),
                            DependencyRule::ResponseBlocksAccept, 0});
  CHECK_FALSE(view_cone_mismatches(hardware.value(), spurious).empty());

  // Mutation: sever a staged link's in.ready -> out.ready path in the netlist.
  auto severed = hardware.value();
  const auto staged_link =
      std::ranges::find_if(plan.links, [](const LinkPlan &l) { return !l.stages.empty(); });
  REQUIRE(staged_link != plan.links.end());
  const auto zero_val = std::ranges::find_if(severed.ir.values, [](const Value &v) {
    return v.op == Op::Constant && v.width == 1 && v.literal == 0;
  });
  REQUIRE(zero_val != severed.ir.values.end());
  severed.bindings.at("view/link/" + staged_link->name + ".in.ready") =
      ValueId{static_cast<std::size_t>(zero_val - severed.ir.values.begin())};
  CHECK_FALSE(view_cone_mismatches(severed, plan.dependency).empty());
}

TEST_CASE("Every coverage matrix definition is accepted, acyclic and ranked", "[dependency]") {
  const auto dir = std::filesystem::path(NOCLOOM_SOURCE_DIR) / "tests/data/dependency_matrix";
  REQUIRE(std::filesystem::is_directory(dir));
  std::vector<std::filesystem::path> files;
  for (const auto &entry : std::filesystem::directory_iterator(dir))
    if (entry.path().extension() == ".yaml")
      files.push_back(entry.path());
  std::ranges::sort(files);
  REQUIRE(files.size() == 10);
  for (const auto &file : files) {
    const auto stem = file.stem().string();
    INFO(stem);
    const auto plan = plan_of(read_text(file));
    CHECK(plan.dependency_report.findings.empty());
    CHECK(plan.endpoint_view_report.cycles.empty());
    CHECK(plan.dependency.model.present);
    for (const auto &e : plan.dependency.edges) {
      CHECK(e.group == 0U);
      CHECK(plan.dependency.nodes[e.from].rank < plan.dependency.nodes[e.to].rank);
    }
    if (!stem.starts_with("mesh_"))
      continue;
    REQUIRE(plan.sources.size() == 16);
    REQUIRE(plan.targets.size() == 16);
    CHECK(plan.pairs.size() == 256);
    CHECK(std::ranges::all_of(plan.sources, [](const auto &s) {
      return s.protocol == Protocol::Axi4 && s.outstanding == 2;
    }));
    CHECK(std::ranges::all_of(plan.targets, [](const auto &t) {
      return t.protocol == Protocol::Axi4 && t.outstanding == 2;
    }));
    const bool combined = stem == "mesh_xy_all";
    const auto count_kind = [&](std::string_view kind) {
      return std::ranges::count(plan.dependency.nodes, kind, &DependencyNode::kind);
    };
    CHECK((count_kind("occupancy.pipe") > 0) == (combined || stem == "mesh_xy_pipe"));
    CHECK((count_kind("occupancy.adapter") > 0) == (combined || stem == "mesh_xy_width"));
    CHECK((count_kind("occupancy.crossing") > 0) == (combined || stem == "mesh_xy_cdc"));
    CHECK(std::ranges::all_of(plan.cuts, [](const ClockCut &cut) {
      return std::holds_alternative<AsyncClockCut>(cut.options);
    }));
    std::set<unsigned> words;
    for (const auto &link : plan.links)
      words.insert(link.crossing_bytes());
    const std::set<unsigned> mixed_words{4, 8};
    CHECK(words == ((combined || stem == "mesh_xy_width") ? mixed_words : std::set<unsigned>{4}));
    const auto limited =
        std::ranges::find_if(plan.pairs, [](const PairPlan &p) { return p.max_bytes != 0; });
    if (combined || stem == "mesh_xy_packet") {
      REQUIRE(limited != plan.pairs.end());
      CHECK(limited->max_bytes == 16);
      CHECK(plan.sources[limited->source].name == "s00");
      CHECK(plan.targets[limited->target].name == "t11");
    } else {
      CHECK(limited == plan.pairs.end());
    }
    const auto &request = plan.exchange.request.routes;
    const auto route = std::ranges::find_if(
        request, [](const SwitchRoute &r) { return r.entry == "s00" && r.exit == "t11"; });
    REQUIRE(route != request.end());
    REQUIRE(route->nodes.size() == 3);
    CHECK(plan.node(route->nodes[1]).name ==
          ((stem == "mesh_yx_4x4" || stem == "mesh_mixed_turns_4x4") ? "n01" : "n10"));
  }
}

TEST_CASE("AXI4-Lite direction and flow changes wait behind target response heads",
          "[dependency]") {
  const auto check_lite = [&](const std::string &yaml, std::size_t expected_heads) {
    const auto plan = plan_of(yaml);
    CHECK(plan.dependency_report.findings.empty());
    CHECK(plan.endpoint_view_report.cycles.empty());
    const auto &g = plan.dependency;
    const auto pool_it = std::ranges::find_if(
        g.nodes, [](const DependencyNode &n) { return n.kind == "target.pool" && n.key == "t0"; });
    REQUIRE(pool_it != g.nodes.end());
    const auto pool = static_cast<std::uint32_t>(pool_it - g.nodes.begin());
    std::size_t heads = 0;
    for (std::uint32_t i = 0; i < g.nodes.size(); ++i)
      if (g.nodes[i].kind == "target.head" && g.nodes[i].component == "target/t0") {
        ++heads;
        CHECK(std::ranges::any_of(g.edges, [&](const DependencyEdge &e) {
          return e.from == i && e.to == pool && e.rule == DependencyRule::PoolWait;
        }));
      }
    CHECK(heads == expected_heads);
    const auto hardware = lower_axi4_exchange_composition(plan);
    REQUIRE(hardware);
    CHECK(view_cone_mismatches(hardware.value(), g).empty());
  };
  // Multi-outstanding AXI4-Lite target on shared paths: direction change waits for count == 0,
  // which frees only when in-flight responses leave target.head.
  check_lite("{schema_version: 10, name: lite_dir, address_width: 32, clock_gating: false,"
             " reset_ports: [{name: reset_n}], test_ports: [{name: test}],"
             " clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n,"
             " test_port: test}], initiators: [{name: s0, clock_domain: main, protocol: axi4,"
             " data_width: 32, id_width: 2, len_width: 4, max_outstanding: 4}, {name: s1,"
             " clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 4,"
             " max_outstanding: 4}], targets: [{name: t0, clock_domain: main,"
             " protocol: axi4_lite, data_width: 32, attributes: amba, max_outstanding: 4,"
             " mappings: [{base: '0x0', size: '0x1000'}]}], connectivity: all,"
             " output: {backend: verilog, language: verilog_2001}}",
             2U);
  // Multi-flow AXI4-Lite target: flow change also waits for count == 0; every flow's target.head
  // feeds the shared target.pool with M6.
  check_lite("{schema_version: 10, name: lite_flow, address_width: 32, clock_gating: false,"
             " reset_ports: [{name: reset_n}], test_ports: [{name: test}],"
             " clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n,"
             " test_port: test}], initiators: [{name: s0, clock_domain: main, protocol: axi4,"
             " data_width: 32, id_width: 2, len_width: 4, max_outstanding: 4}, {name: s1,"
             " clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: 4,"
             " max_outstanding: 4}], targets: [{name: t0, clock_domain: main,"
             " protocol: axi4_lite, data_width: 32, attributes: amba, max_outstanding: 4,"
             " flows: 2, mappings: [{base: '0x0', size: '0x1000', flow: 0},"
             " {base: '0x1000', size: '0x1000', flow: 1}]}], connectivity: all,"
             " output: {backend: verilog, language: verilog_2001}}",
             4U);
  // Separate read and write paths into an AXI4-Lite target: both direction heads feed target.pool.
  check_lite("{schema_version: 10, name: lite_sep, address_width: 32, clock_gating: false,"
             " reset_ports: [{name: reset_n}], test_ports: [{name: test}],"
             " clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n,"
             " test_port: test}], initiators: [{name: s0, clock_domain: main, protocol: axi4,"
             " data_width: 32, id_width: 2, len_width: 4, max_outstanding: 4}],"
             " targets: [{name: t0, clock_domain: main, protocol: axi4_lite, data_width: 32,"
             " attributes: amba, max_outstanding: 4,"
             " mappings: [{base: '0x0', size: '0x1000'}]}], connectivity: all,"
             " read_write: separate, output: {backend: verilog, language: verilog_2001}}",
             2U);
}

TEST_CASE("Hardware cycle notes give readable names, rules, exclusions and unmet premises",
          "[dependency]") {
  // Multi-hop holding cycle with configured switch names (a, c, d0, d1) and an unmet target
  // completion premise (timeout on_expiry: report).
  auto multi = single_id;
  multi.multi_hop = true;
  auto yaml = shape_text(multi);
  const auto pos = yaml.find("{name: t0, ");
  REQUIRE(pos != std::string::npos);
  yaml.replace(pos, 11, "{name: t0, timeout: {cycles: 64}, ");
  const auto plan = plan_of(yaml);
  DependencyGraph graph;
  const auto report = checked(plan, held(plan), &graph);
  REQUIRE_FALSE(report.findings.empty());
  const auto notes = dependency_explanation(graph, report.findings.front());
  REQUIRE(notes.size() >= 6);
  CHECK(notes.back().starts_with("Fix: "));
  const auto joined = [&]() {
    std::string all;
    for (const auto &line : notes)
      all += line + "\n";
    return all;
  }();
  INFO(joined);
  // Configured switch names appear rather than internal node IDs, and helper nodes stay hidden.
  CHECK(joined.find("grant of response output ") != std::string::npos);
  CHECK(joined.find(" -> ") != std::string::npos);
  CHECK(joined.find("rsp_node") == std::string::npos);
  CHECK(joined.find("grant.before") == std::string::npos);
  CHECK(joined.find("grant.after") == std::string::npos);
  CHECK(joined.find("grant.other") == std::string::npos);
  CHECK(joined.find("target.behind") == std::string::npos);
  CHECK(joined.find(" waits for ") != std::string::npos);
  CHECK(joined.find("(M1 grant.contention)") != std::string::npos);
  CHECK(joined.find("(M2 grant.downstream)") != std::string::npos);
  CHECK(joined.find("M3 grant.continuation") != std::string::npos);
  CHECK(joined.find("word on response link ") != std::string::npos);
  CHECK(joined.find("response head of target ") != std::string::npos);
  CHECK(joined.find("Exclusion X2 on target/t0") != std::string::npos);
  CHECK(joined.find("Unmet completion premise answer on target/t0") != std::string::npos);
  CHECK(joined.find("Unmet completion premise pool_fair on target/t0") != std::string::npos);
}

namespace {
bool is_hardware_dependency_node(const DependencyNode &n) {
  return !n.kind.starts_with("endpoint.") && !n.kind.starts_with("env.") &&
         n.kind != "grant.before" && n.kind != "grant.after" && n.kind != "grant.other" &&
         n.kind != "target.behind";
}

// Resolve a hardware dependency node's binding to its anchor value(s) in lowered hardware.
std::vector<ValueId> hardware_binding_anchors(const ExchangeHardware &h, const DependencyNode &n) {
  std::vector<ValueId> out;
  const auto add = [&](const std::string &key) {
    if (const auto it = h.bindings.find(key); it != h.bindings.end())
      out.push_back(it->second);
  };
  const auto &b = n.binding;
  if (n.kind == "grant.held") {
    add(b + ".held");
    add(b + ".ready");
  } else if (n.kind == "output.wire") {
    add(b + ".ready");
  } else if (n.kind == "join.held") {
    add(b + ".held");
    add(b + ".ready");
  } else if (n.kind == "occupancy.pipe" || n.kind == "occupancy.endpoint_pipe") {
    add(b + ".input.ready");
    add(b + ".output.ready");
  } else if (n.kind == "occupancy.adapter") {
    add("dep/" + b + ".input.ready");
    add("dep/" + b + ".output.ready");
  } else if (n.kind == "occupancy.crossing") {
    add(b + "/input.ready");
    add(b + "/output.ready");
  } else if (n.kind == "link.word") {
    add("view/" + b + ".in.ready");
    add("view/" + b + ".out.ready");
  } else if (n.kind == "source.merge") {
    add("dep/" + b + ".write.ready");
    add("dep/" + b + ".read.ready");
    add("dep/" + b + ".out.ready");
  } else if (n.kind == "source.entry") {
    add("dep/" + b + ".in.ready");
    add("dep/" + b + ".out.ready");
  } else if (n.kind == "source.fragment") {
    add("dep/" + b + ".out.ready");
  } else if (n.kind == "source.pool") {
    add("dep/" + b + ".count");
    add("dep/" + b + ".write_state");
    add("dep/" + b + ".read_state");
  } else if (n.kind == "source.id_table") {
    add("dep/" + b + ".count0");
  } else if (n.kind == "source.return") {
    add("dep/" + b + ".write.ready");
    add("dep/" + b + ".read.ready");
  } else if (n.kind == "source.staging") {
    add("dep/" + b + ".ready");
    add("dep/" + b + ".write.ready");
    add("dep/" + b + ".read.ready");
  } else if (n.kind == "gather.single" || n.kind == "gather.tag") {
    add("dep/" + b + ".in.ready");
    add("dep/" + b + ".write.in.ready");
    add("dep/" + b + ".read.in.ready");
  } else if (n.kind == "marker.control" || n.kind == "marker.packet") {
    add(b);
  } else if (n.kind == "target.join") {
    add("dep/" + b + ".ready");
  } else if (n.kind == "target.pool") {
    add("dep/" + b + ".ready");
    add("dep/" + b + ".write.ready");
    add("dep/" + b + ".read.ready");
  } else if (n.kind == "target.head") {
    add("dep/" + b + ".ready");
  } else if (n.kind == "merge.single") {
    add("dep/" + b + ".up_rrsp.ready");
    add("dep/" + b + ".down_rrsp.ready");
  } else if (n.kind == "merge.stored") {
    add("dep/" + b + ".state");
    add("dep/" + b + ".rrsp.ready");
  } else if (n.kind == "log_bank.output") {
    add("dep/" + b + ".in.ready");
    add("dep/" + b + ".out.ready");
  } else if (n.kind == "logger.slot") {
    add(b + ".hold");
    add(b + ".valid");
  } else if (n.kind == "logger.assembly") {
    add(b);
    add(b + "_last");
  } else if (n.kind == "observe.head") {
    add(b + "/pending");
    add("dep/" + b + ".pending");
    add("dep/" + b + ".ready");
  }
  return out;
}
} // namespace

TEST_CASE("Every hardware dependency node binds to lowered logic", "[dependency]") {
  std::set<std::string> seen_hardware_kinds;
  const auto check_plan = [&](const std::string &label, const NetworkPlan &plan) {
    INFO(label);
    const auto hardware = lower_axi4_exchange_composition(plan);
    REQUIRE(hardware);
    const auto &h = hardware.value();
    const auto limit = h.ir.values.size();
    for (const auto &n : plan.dependency.nodes) {
      INFO(n.kind << " " << n.key << " -> " << n.binding);
      if (!is_hardware_dependency_node(n)) {
        CHECK(n.binding.empty());
        continue;
      }
      seen_hardware_kinds.insert(n.kind);
      REQUIRE_FALSE(n.binding.empty());
      const auto anchors = hardware_binding_anchors(h, n);
      REQUIRE_FALSE(anchors.empty());
      for (const auto v : anchors)
        CHECK(v.index < limit);
    }
  };
  for (const auto &file : example_files())
    check_plan(file.filename().string(), plan_of(read_text(file)));
  for (const auto &shape : model_shapes())
    check_plan("model_shape", plan_of(shape));
  for (const auto &yaml : liveness_shapes())
    check_plan("liveness_shape", plan_of(yaml));
  const auto matrix_dir =
      std::filesystem::path(NOCLOOM_SOURCE_DIR) / "tests/data/dependency_matrix";
  for (const auto &entry : std::filesystem::directory_iterator(matrix_dir))
    if (entry.path().extension() == ".yaml")
      check_plan(entry.path().filename().string(), plan_of(read_text(entry.path())));
  // Extra shapes to cover target.join, gather.single, gather.tag, source.id_table,
  // log_bank.output, and crossed/chained/parity error loggers.
  check_plan("separate_lite_target_join",
             plan_of("{schema_version: 10, name: sep_lite, address_width: 32, clock_gating: false,"
                     " reset_ports: [{name: reset_n}], test_ports: [{name: test}],"
                     " clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n,"
                     " test_port: test}], initiators: [{name: s0, clock_domain: main,"
                     " protocol: axi4, data_width: 32, id_width: 2, len_width: 4,"
                     " max_outstanding: 4, id_table_entries: 2}], targets: [{name: t0,"
                     " clock_domain: main, protocol: axi4_lite, data_width: 32, attributes: amba,"
                     " max_outstanding: 2, mappings: [{base: '0x0', size: '0x1000'}]}],"
                     " connectivity: all, read_write: separate,"
                     " output: {backend: verilog, language: verilog_2001}}"));
  check_plan("clamp_single_and_tag",
             plan_of("{schema_version: 10, name: clamp_both, address_width: 32,"
                     " clock_gating: false, reset_ports: [{name: reset_n}],"
                     " test_ports: [{name: test}], clock_domains: [{name: main,"
                     " clock_port: clk_main, reset_port: reset_n, test_port: test}],"
                     " initiators: [{name: s0, clock_domain: main, protocol: axi4, data_width: 64,"
                     " id_width: 2, len_width: 4, max_outstanding: 1}, {name: s1,"
                     " clock_domain: main, protocol: axi4, data_width: 64, id_width: 2,"
                     " len_width: 4, max_outstanding: 2}], targets: [{name: t0,"
                     " clock_domain: main, protocol: axi4, data_width: 32, attributes: amba,"
                     " max_outstanding: 2, id_width: 4, len_width: 4,"
                     " mappings: [{base: '0x0', size: '0x1000'}]}], connectivity: all,"
                     " output: {backend: verilog, language: verilog_2001}}"));
  check_plan("log_bank_switch_same_domain",
             plan_of("{schema_version: 10, name: obs_switch, address_width: 32,"
                     " clock_gating: false, reset_ports: [{name: reset_n}],"
                     " test_ports: [{name: test}], clock_domains: [{name: main,"
                     " clock_port: clk_main, reset_port: reset_n, test_port: test}],"
                     " initiators: [{name: cfg, clock_domain: main, protocol: apb4,"
                     " data_width: 32}, {name: data, clock_domain: main, protocol: apb4,"
                     " data_width: 32}], targets: [{name: t0, clock_domain: main,"
                     " protocol: apb4, data_width: 32, attributes: amba,"
                     " mappings: [{base: '0x0', size: '0x1000'}]}, {name: t1,"
                     " clock_domain: main, protocol: apb4, data_width: 32, attributes: amba,"
                     " mappings: [{base: '0x1000', size: '0x1000'}]}],"
                     " error_logging: {registers: {name: csr, base: '0x100000', size: '0x10000',"
                     " clock_domain: main}, logs: [{name: log0, watch: [t0],"
                     " loggers: [{}, {}]}, {name: log1, watch: [t1], loggers: [{}]}]},"
                     " connectivity: {cfg: [csr], data: [t0, t1]},"
                     " output: {backend: verilog, language: verilog_2001}}"));
  check_plan("crossed_logger_assembly",
             plan_of("{schema_version: 10, name: obs_crossed, address_width: 32,"
                     " clock_gating: false, reset_ports: [{name: reset_n}],"
                     " test_ports: [{name: test}], clock_domains: [{name: main,"
                     " clock_port: clk_main, reset_port: reset_n, test_port: test,"
                     " period_ps: 1250}, {name: slow, clock_port: clk_slow, reset_port: reset_n,"
                     " test_port: test, period_ps: 3333}],"
                     " initiators: [{name: cfg, clock_domain: main, protocol: apb4,"
                     " data_width: 32}, {name: data, clock_domain: main, protocol: apb4,"
                     " data_width: 32}], targets: [{name: t0, clock_domain: main,"
                     " protocol: apb4, data_width: 32, attributes: amba,"
                     " mappings: [{base: '0x0', size: '0x1000'}]}],"
                     " error_logging: {registers: {name: csr, base: '0x100000', size: '0x10000',"
                     " clock_domain: main}, logs: [{name: log0, watch: [t0],"
                     " clock_domain: slow, loggers: [{}, {}]}]},"
                     " connectivity: {cfg: [csr], data: [t0]},"
                     " topology: {request: {nodes: [{name: q, clock_domain: main}], links: [],"
                     " entries: [{endpoint: cfg, node: q}, {endpoint: data, node: q}],"
                     " exits: [{endpoint: csr, node: q}, {endpoint: t0, node: q}]},"
                     " response: {nodes: [{name: p, clock_domain: main}], links: [],"
                     " entries: [{endpoint: csr, node: p}, {endpoint: t0, node: p}],"
                     " exits: [{endpoint: cfg, node: p}, {endpoint: data, node: p}]}},"
                     " output: {backend: verilog, language: verilog_2001}}"));
  // All 28 hardware resource node kinds must be bound and exercised.
  for (const char *expected_kind : {"grant.held",
                                    "output.wire",
                                    "join.held",
                                    "occupancy.pipe",
                                    "occupancy.adapter",
                                    "occupancy.crossing",
                                    "occupancy.endpoint_pipe",
                                    "link.word",
                                    "source.merge",
                                    "source.entry",
                                    "source.fragment",
                                    "source.pool",
                                    "source.id_table",
                                    "source.return",
                                    "source.staging",
                                    "gather.single",
                                    "gather.tag",
                                    "marker.control",
                                    "marker.packet",
                                    "target.join",
                                    "target.pool",
                                    "target.head",
                                    "merge.single",
                                    "merge.stored",
                                    "log_bank.output",
                                    "logger.slot",
                                    "logger.assembly",
                                    "observe.head"}) {
    INFO("expected kind: " << expected_kind);
    CHECK(seen_hardware_kinds.contains(expected_kind));
  }
}

TEST_CASE("Link stages, endpoint pipes, upsize merges and split heads match hardware waits",
          "[dependency]") {
  const auto find_node = [](const DependencyGraph &g, std::string_view kind,
                            std::string_view key) -> std::optional<std::uint32_t> {
    for (std::uint32_t i = 0; i < g.nodes.size(); ++i)
      if (g.nodes[i].kind == kind && g.nodes[i].key == key)
        return i;
    return std::nullopt;
  };
  const auto has_edge = [](const DependencyGraph &g, std::uint32_t from, std::uint32_t to,
                           DependencyRule rule) {
    return std::ranges::any_of(g.edges, [&](const DependencyEdge &e) {
      return e.from == from && e.to == to && e.rule == rule;
    });
  };

  // Classes 1 & 2: inter-switch staged link connects its first stage to the previous word, and on a
  // mixed separate pipelined link with a receiver join the order is join.held -> link.word -> pipe.
  {
    const auto plan = plan_of(
        "{schema_version: 10, name: mixed_pipe, address_width: 32, clock_gating: false,"
        " arbitration: {policy: round_robin}, reset_ports: [{name: reset_n}],"
        " test_ports: [{name: test}], clock_domains: [{name: main, clock_port: clk_main,"
        " reset_port: reset_n, test_port: test}], initiators: [{name: s0, clock_domain: main,"
        " protocol: axi4, data_width: 32, id_width: 1, len_width: 4, max_outstanding: 2},"
        " {name: s1, clock_domain: main, protocol: axi4, data_width: 32, id_width: 1,"
        " len_width: 4, max_outstanding: 2}], targets: [{name: t0, clock_domain: main,"
        " protocol: axi4, data_width: 32, attributes: amba, id_width: 4, len_width: 4,"
        " max_outstanding: 2, mappings: [{base: '0x0', size: '0x1000'}]}], connectivity: all,"
        " topology: {request: {nodes: [{name: qa}, {name: qb}],"
        " links: [{from: qa, to: qb, read_write: separate, pipeline: {slice: full}}],"
        " entries: [{endpoint: s0, node: qa}, {endpoint: s1, node: qa}],"
        " exits: [{endpoint: t0, node: qb}]}, response: mirror},"
        " output: {backend: verilog, language: verilog_2001}}");
    CHECK(plan.dependency_report.findings.empty());
    const auto &g = plan.dependency;
    const auto s0 = find_node(g, "source.merge", "s0");
    const auto pipe = find_node(g, "occupancy.pipe", "pipeline/req/req_node0>req_node1");
    const auto word = find_node(g, "link.word", "req/req_node0>req_node1");
    const auto j_read = find_node(g, "join.held", "join/req/req_node0>req_node1/receiver/read");
    REQUIRE((s0 && pipe && word && j_read));
    CHECK(has_edge(g, *pipe, *s0, DependencyRule::Downstream));
    CHECK(has_edge(g, *word, *pipe, DependencyRule::Occupancy));
    CHECK(has_edge(g, *j_read, *word, DependencyRule::Contention));
  }

  // Class 3: endpoint pipes follow hardware backpressure direction with no reversed fake edges.
  {
    const auto plan = plan_of(
        "{schema_version: 10, name: ep_pipes, address_width: 32, clock_gating: false,"
        " reset_ports: [{name: reset_n}], test_ports: [{name: test}],"
        " clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n,"
        " test_port: test}], initiators: [{name: s0, clock_domain: main, protocol: axi4,"
        " data_width: 32, id_width: 2, len_width: 4, max_outstanding: 2,"
        " pipes: {issue: true, response: {slice: full}}}], targets: [{name: t0,"
        " clock_domain: main, protocol: axi4, data_width: 32, attributes: amba, id_width: 4,"
        " len_width: 4, max_outstanding: 2, pipes: {arrival: {slice: full}, dispatch: true,"
        " request: {slice: full}, response: {slice: full}},"
        " mappings: [{base: '0x0', size: '0x1000'}]}], connectivity: all,"
        " output: {backend: verilog, language: verilog_2001}}");
    CHECK(plan.dependency_report.findings.empty());
    const auto &g = plan.dependency;
    const auto s_merge = find_node(g, "source.merge", "s0");
    const auto s_stage = find_node(g, "source.staging", "s0");
    const auto s_issue = find_node(g, "occupancy.endpoint_pipe", "source/s0/pipe/issue");
    const auto s_pipe_r = find_node(g, "occupancy.endpoint_pipe", "source/s0/pipe/r");
    const auto s_env = find_node(g, "env.consumer", "s0");
    const auto t_pool = find_node(g, "target.pool", "t0");
    const auto t_arr = find_node(g, "occupancy.endpoint_pipe", "target/t0/pipe/arrival");
    const auto t_disp = find_node(g, "occupancy.endpoint_pipe", "target/t0/pipe/dispatch");
    const auto t_aw = find_node(g, "occupancy.endpoint_pipe", "target/t0/pipe/aw");
    const auto t_env = find_node(g, "env.target_request", "t0");
    REQUIRE((s_merge && s_stage && s_issue && s_pipe_r && s_env && t_pool && t_arr && t_disp &&
             t_aw && t_env));
    CHECK(has_edge(g, *s_issue, *s_merge, DependencyRule::Occupancy));
    CHECK(has_edge(g, *s_env, *s_pipe_r, DependencyRule::Environment));
    CHECK(has_edge(g, *s_pipe_r, *s_stage, DependencyRule::Occupancy));
    CHECK_FALSE(has_edge(g, *s_merge, *s_pipe_r, DependencyRule::Occupancy));
    CHECK(has_edge(g, *t_pool, *t_disp, DependencyRule::Occupancy));
    CHECK(has_edge(g, *t_disp, *t_arr, DependencyRule::Occupancy));
    CHECK(has_edge(g, *t_env, *t_aw, DependencyRule::Environment));
    CHECK(has_edge(g, *t_aw, *t_pool, DependencyRule::Occupancy));
    CHECK_FALSE(has_edge(g, *t_pool, *t_aw, DependencyRule::Occupancy));
  }

  // Class 4: upsized target merge.single feeds target.pool under M15.
  {
    const auto plan =
        plan_of("{schema_version: 10, name: upsize_merge, address_width: 32, clock_gating: false,"
                " reset_ports: [{name: reset_n}], test_ports: [{name: test}],"
                " clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n,"
                " test_port: test}], initiators: [{name: s0, clock_domain: main, protocol: axi4,"
                " data_width: 32, id_width: 2, len_width: 4, max_outstanding: 2}],"
                " targets: [{name: t0, clock_domain: main, protocol: axi4, data_width: 64,"
                " attributes: amba, id_width: 4, len_width: 4, max_outstanding: 2,"
                " mappings: [{base: '0x0', size: '0x1000'}]}], connectivity: all,"
                " output: {backend: verilog, language: verilog_2001}}");
    CHECK(plan.dependency_report.findings.empty());
    const auto &g = plan.dependency;
    const auto merge = find_node(g, "merge.single", "t0");
    const auto pool = find_node(g, "target.pool", "t0");
    REQUIRE((merge && pool));
    CHECK(has_edge(g, *merge, *pool, DependencyRule::Occupancy));
  }

  // Class 5: separate read/write paths split source.entry (head) and source.fragment
  // (in-packet continuation); only heads wait on the shared pool and on the other direction's
  // downstream, while join.held continuation reads source.fragment, keeping the join acyclic.
  {
    const auto plan = plan_of(
        "{schema_version: 10, name: sep_split_heads, address_width: 32, clock_gating: false,"
        " read_write: separate, reset_ports: [{name: reset_n}], test_ports: [{name: test}],"
        " clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n,"
        " test_port: test}], initiators: [{name: s0, clock_domain: main, protocol: axi4,"
        " data_width: 32, id_width: 1, len_width: 4, max_outstanding: 2}, {name: s1,"
        " clock_domain: main, protocol: axi4, data_width: 32, id_width: 1, len_width: 4,"
        " max_outstanding: 2}], targets: [{name: t0, clock_domain: main, protocol: axi4,"
        " data_width: 32, attributes: amba, id_width: 4, len_width: 4, max_outstanding: 2,"
        " mappings: [{base: '0x0', size: '0x1000'}]}, {name: t1, clock_domain: main,"
        " protocol: axi4_lite, data_width: 32, attributes: amba, max_outstanding: 2,"
        " mappings: [{base: '0x1000', size: '0x1000'}]}], connectivity: all,"
        " output: {backend: verilog, language: verilog_2001}}");
    CHECK(plan.dependency_report.findings.empty());
    const auto &g = plan.dependency;
    const auto pool = find_node(g, "source.pool", "s0");
    const auto w_head = find_node(g, "source.entry", "s0/write");
    const auto r_head = find_node(g, "source.entry", "s0/read");
    const auto w_frag = find_node(g, "source.fragment", "s0/write");
    const auto r_frag = find_node(g, "source.fragment", "s0/read");
    const auto t1_join_w = find_node(g, "join.held", "t1/write");
    const auto t1_r = find_node(g, "target.join", "t1/read");
    REQUIRE((pool && w_head && r_head && w_frag && r_frag && t1_join_w && t1_r));
    CHECK(has_edge(g, *pool, *w_head, DependencyRule::SourceUnit));
    CHECK(has_edge(g, *pool, *r_head, DependencyRule::SourceUnit));
    CHECK_FALSE(has_edge(g, *pool, *w_frag, DependencyRule::SourceUnit));
    CHECK_FALSE(has_edge(g, *pool, *r_frag, DependencyRule::SourceUnit));
    // Owner's downstream (t1/read) stalls s0/write head under M8, never s0/write fragment.
    CHECK(has_edge(g, *t1_r, *w_head, DependencyRule::SourceUnit));
    CHECK_FALSE(has_edge(g, *t1_r, *w_frag, DependencyRule::SourceUnit));
    // Join continuation comes from source.fragment, not from source.entry.
    CHECK(has_edge(g, *w_frag, *t1_join_w, DependencyRule::Continuation));
    CHECK_FALSE(has_edge(g, *w_head, *t1_join_w, DependencyRule::Continuation));
  }
}

namespace {
struct HardwareConeSummary {
  std::size_t hw_nodes = 0;
  std::size_t f1_checked = 0;
  std::size_t f2_hits = 0;
  std::size_t f3_hits = 0;
  // Split sources whose unit turn was checked against the unit-taking condition.
  std::size_t turn_checked = 0;
  std::map<std::string, std::size_t> rev_ok;
  std::map<std::string, std::size_t> rev_miss;
  // Netlist dependences the graph leaves out on purpose, by exemption name (cone_exemptions).
  std::map<std::string, std::size_t> exempt;
  std::vector<std::string> mismatches;
};

// The dependences of the lowered netlist that the cone check does not require in the graph. A
// name stands in HardwareConeSummary::exempt each time its case occurs.
//
// staging_request_state: the ready of a source's response staging reads the request engine's
// state, because a local answer of that engine fills the response register. The walk through that
// state reaches the request stages in front of the merger (the pipes named packets, issue, aw, w
// and ar). They are the engine's own waits, two registers away, as the merger itself is: the
// staging waits for its consumer only.
//
// one_stream_join: a link divided at a shared sender and joined at its receiver with no stage
// between carries one stream, and so does an undivided link into a target that divides and joins
// it. The packets of one stream do not interleave, so the join grant of one path is never held
// while the other path offers a word (DependencyBuilder::one_stream, joins). The netlist has the
// ready term all the same, and the stream's valid holds the words of both directions.
//
// direction_select: a join grant is also the direction of the word the join passes on. A ready
// further along the flow reads it as that direction. The graph has the wait the other way
// (the join waits for what follows it), and nothing that follows a join waits for it.
//
// unrouted_source: a switch output reads the valid of each of its inputs, also of a source with
// no route to the target behind it. No word of that source arrives there.
constexpr std::array<std::string_view, 4> cone_exemptions{
    "staging_request_state", "one_stream_join", "direction_select", "unrouted_source"};

// The stages of a source in front of its request merger, by the binding of their pipe.
bool request_stage_pipe(std::string_view binding) {
  const auto at = binding.rfind("/pipe/");
  if (at == std::string_view::npos)
    return false;
  const auto place = binding.substr(at + 6);
  return place == "packets" || place == "packets/write" || place == "packets/read" ||
         place == "issue" || place == "aw" || place == "w" || place == "ar";
}

// The values in the fan-in of roots: through registers when follow_state is set, and not below
// a value that cut accepts.
template <typename Cut>
std::vector<char> fan_in(const HardwareIR &ir, const std::vector<std::size_t> &roots,
                         bool follow_state, Cut cut) {
  std::vector<char> seen(ir.values.size(), 0);
  std::vector<std::size_t> todo(roots);
  while (!todo.empty()) {
    const auto at = todo.back();
    todo.pop_back();
    if (seen[at])
      continue;
    seen[at] = 1;
    const auto &v = ir.values[at];
    if (cut(at) || v.op == Op::Input || v.op == Op::Constant || v.op == Op::ClockGate)
      continue;
    if (v.op == Op::State) {
      if (follow_state)
        todo.push_back(ir.states[v.state.index].next.index);
      continue;
    }
    for (unsigned k = 0; k < operand_count(v.op); ++k)
      todo.push_back(v.operands[k].index);
  }
  return seen;
}
std::vector<char> fan_in(const HardwareIR &ir, const std::vector<std::size_t> &roots,
                         bool follow_state) {
  return fan_in(ir, roots, follow_state, [](std::size_t) { return false; });
}

// A private guard can have no combinational dependence on an opposite-direction input or state.
// Stop at registers: shared stages and pools have their own wait rules in the composed graph.
bool independent_guard(const NodeHardware &h, ValueId guard, std::string_view opposite,
                       std::string_view channel, std::string_view pin) {
  const auto cone = fan_in(h.ir, {guard.index}, false);
  for (const auto &[name, id] : h.bindings)
    if (name.starts_with(opposite) && h.ir.values[id.index].op == Op::State && cone[id.index])
      return false;
  for (std::size_t id = 0; id < h.ir.values.size(); ++id) {
    const auto &v = h.ir.values[id];
    if (v.op != Op::Input || !cone[id])
      continue;
    const auto &port = h.ir.ports[v.input_port.index];
    if (port.endpoint == channel || (port.endpoint == "axi" && port.signal.starts_with(pin)))
      return false;
  }
  return true;
}
// The input of a grant node's key: endpoint/<name> or node/<name>.
std::string grant_input(const std::string &key) {
  const auto endpoint = key.rfind("/endpoint/"), node = key.rfind("/node/");
  const auto at = endpoint == std::string::npos                  ? node
                  : node == std::string::npos || endpoint > node ? endpoint
                                                                 : node;
  return at == std::string::npos ? std::string() : key.substr(at + 1);
}
// The output binding of a per-hop grant key (<output>.hop/<input>).
std::string grant_output(std::string_view key) {
  const auto at = key.find(".hop/");
  return std::string(at == std::string_view::npos ? key : key.substr(0, at));
}

bool is_helper_dependency_node(const DependencyNode &n) {
  return n.kind == "grant.before" || n.kind == "grant.after" || n.kind == "grant.other" ||
         n.kind == "target.behind";
}

// Bidirectional hardware wait netlist cone check:
// Forward: every hardware wait in the lowered netlist (stage propagation F1, combinational ready
// fan-in F2, endpoint/unit-turn/continuation state fan-in F3) has a path in the hardware graph.
// Reverse: every direct hardware edge (after expanding linear helper chains) has a netlist witness
// matching its rule (M1 to M18).
HardwareConeSummary hardware_cone_check(const ExchangeHardware &h, const DependencyGraph &g) {
  using ResKey = std::pair<std::string, std::string>;
  HardwareConeSummary res;
  const auto &ir = h.ir;

  std::vector<std::vector<std::uint32_t>> adj(g.nodes.size());
  std::vector<std::vector<std::pair<std::uint32_t, DependencyRule>>> typed_adj(g.nodes.size());
  std::vector<bool> saved_word_input(g.nodes.size());
  for (const auto &e : g.edges) {
    if (g.nodes[e.from].kind.starts_with("endpoint.") ||
        g.nodes[e.to].kind.starts_with("endpoint."))
      continue;
    adj[e.from].push_back(e.to);
    typed_adj[e.from].push_back({e.to, e.rule});
    if (e.rule == DependencyRule::Downstream)
      saved_word_input[e.to] = true;
  }

  std::map<ResKey, std::vector<std::uint32_t>> res_nodes;
  std::map<ResKey, std::string> res_component;
  for (std::uint32_t i = 0; i < g.nodes.size(); ++i) {
    const auto &n = g.nodes[i];
    if (!is_hardware_dependency_node(n)) {
      if (!n.binding.empty())
        res.mismatches.push_back("BIND non-hardware node has binding: " + n.kind + " " + n.key);
      continue;
    }
    ++res.hw_nodes;
    if (n.binding.empty()) {
      res.mismatches.push_back("BIND empty binding: " + n.kind + " " + n.key);
      continue;
    }
    const auto anchors = hardware_binding_anchors(h, n);
    if (anchors.empty()) {
      res.mismatches.push_back("BIND unresolved binding: " + n.kind + " " + n.key + " -> " +
                               n.binding);
      continue;
    }
    for (const auto v : anchors)
      if (v.index >= ir.values.size())
        res.mismatches.push_back("BIND out-of-range value: " + n.kind + " " + n.key);
    // A grant names its own input of its output: that hop signal must be in the netlist and
    // distinct per node. A stage is bound by its name, and a directional node to its direction.
    std::string rk_bind = n.binding;
    if (n.kind == "grant.held") {
      const auto hop = grant_input(n.key);
      if (hop.empty() || !h.bindings.contains(n.binding + ".hop/" + hop + ".ready")) {
        res.mismatches.push_back("BIND grant without its hop signal: " + n.key + " -> " +
                                 n.binding + ".hop/" + hop + ".ready");
        continue;
      }
      rk_bind = n.binding + ".hop/" + hop;
      if (res_nodes.contains({n.kind, rk_bind})) {
        res.mismatches.push_back("BIND duplicate grant hop signal: " + n.key + " -> " + rk_bind);
        continue;
      }
    }
    if (n.kind.starts_with("occupancy.") && n.binding != n.key) {
      res.mismatches.push_back("BIND stage bound to another stage: " + n.key + " -> " + n.binding);
      continue;
    }
    if ((n.kind == "target.join" || n.kind == "target.head") &&
        ((n.binding.ends_with("/write") && !n.key.ends_with("/write")) ||
         (n.binding.ends_with("/read") && !n.key.ends_with("/read")))) {
      res.mismatches.push_back("BIND " + n.kind + " bound to the other direction: " + n.key +
                               " -> " + n.binding);
      continue;
    }
    // Several destinations share the hardware binding. Each saved word must connect its own
    // downstream wait to the descriptor pool and to both sides of the return-stage order.
    if (n.kind == "merge.stored") {
      const auto has_wait = [&](DependencyRule rule, std::string_view kind, std::string_view key) {
        return std::ranges::any_of(typed_adj[i], [&](const auto &edge) {
          const auto &next = g.nodes[edge.first];
          return edge.second == rule && next.kind == kind && next.key == key;
        });
      };
      const auto slash = n.key.find('/');
      const auto target = n.key.substr(0, slash);
      const auto dest = n.key.substr(slash + 1);
      if (!saved_word_input[i] || !has_wait(DependencyRule::StoredRequest, "target.pool", target) ||
          !has_wait(DependencyRule::StoredWord, "target.behind",
                    target + "/stored_before/" + dest) ||
          !has_wait(DependencyRule::StoredWord, "target.behind", target + "/stored_after/" + dest))
        res.mismatches.push_back("STORED: incomplete saved word wait chain for " + n.key);
    }
    const ResKey rk{n.kind, rk_bind};
    res_nodes[rk].push_back(i);
    res_component.try_emplace(rk, n.component);
  }
  // The joins of the links that carry one undivided stream (exemption one_stream_join).
  std::set<std::string> one_stream_joins;
  {
    std::map<std::string, const LinkPlan *> by_name;
    for (const auto &link : h.plan.links)
      by_name.emplace(link.name, &link);
    for (const auto &link : h.plan.links) {
      const auto lane = by_name.find(path_lane(link.name, true));
      if (link.from_split || !link.stages.empty() || lane == by_name.end() ||
          !lane->second->stages.empty())
        continue;
      for (const bool receiver : {false, true})
        if (link.joins(receiver))
          one_stream_joins.insert(link.join_id(receiver));
    }
  }
  // The sources with a request route to each target, and the targets that join one stream.
  std::set<std::pair<std::string, std::string>> routed;
  for (const auto *graph : h.plan.exchange.graphs())
    if (!graph->graph.response)
      for (const auto &route : graph->routes) {
        routed.insert({route.entry, route.exit});
        const auto last = graph->scope() +
                          (route.nodes.empty() ? route.entry : route.nodes.back()) + ">" +
                          route.exit;
        const auto link = std::ranges::find(h.plan.links, last, &LinkPlan::name);
        if (h.plan.exchange.mixed && link != h.plan.links.end() && !link->split &&
            joins_paths(h.plan, h.plan.target(route.exit)))
          one_stream_joins.insert("burst_service/" + route.exit + "/join");
      }

  std::set<std::pair<std::string, std::string>> active_exclusions;
  for (const auto &x : g.excluded)
    active_exclusions.insert({x.rule, x.subject});

  std::vector<std::uint32_t> gmark(g.nodes.size(), 0);
  std::uint32_t gstamp = 0;
  std::vector<std::uint32_t> gqueue;
  const auto graph_reaches_any = [&](const std::vector<std::uint32_t> &froms,
                                     const std::vector<std::uint32_t> &tos) {
    ++gstamp;
    gqueue.clear();
    std::set<std::uint32_t> targets(tos.begin(), tos.end());
    for (const auto f : froms) {
      if (targets.contains(f))
        return true;
      gmark[f] = gstamp;
      gqueue.push_back(f);
    }
    for (std::size_t qi = 0; qi < gqueue.size(); ++qi) {
      for (const auto nxt : adj[gqueue[qi]]) {
        if (targets.contains(nxt))
          return true;
        if (gmark[nxt] != gstamp) {
          gmark[nxt] = gstamp;
          gqueue.push_back(nxt);
        }
      }
    }
    return false;
  };

  std::map<std::size_t, std::string> state_owner;
  std::map<std::string, std::vector<std::size_t>> storage_by_res;
  for (const auto &s : h.storage) {
    auto &vec = storage_by_res[s.resource];
    for (const auto q : s.payload) {
      state_owner.try_emplace(q.index, s.resource);
      vec.push_back(q.index);
    }
    for (const auto q : s.control) {
      state_owner.try_emplace(q.index, s.resource);
      vec.push_back(q.index);
    }
  }
  for (const auto &[k, v] : h.bindings)
    if (v.index < ir.values.size() && ir.values[v.index].op == Op::State)
      state_owner.try_emplace(v.index, k);

  std::set<std::size_t> request_hold_vals;
  for (const auto &[k, v] : h.bindings)
    if (k.starts_with("source/") && k.ends_with("/request.hold"))
      request_hold_vals.insert(v.index);

  std::set<std::size_t> marker_control_vals;
  for (const auto &[rk, nids] : res_nodes) {
    (void)nids;
    if (rk.first == "marker.control")
      if (const auto it = h.bindings.find(rk.second); it != h.bindings.end())
        marker_control_vals.insert(it->second.index);
  }

  std::set<std::size_t> forward_barriers;
  for (const auto &[k, v] : h.bindings) {
    if (marker_control_vals.contains(v.index))
      continue;
    if (k.ends_with(".valid") || k.ends_with("_valid") || k.ends_with(".select") ||
        k.ends_with(".route_target") || k.ends_with(".route_address") ||
        k.ends_with("/offer_write") || k.ends_with("/offer_error") || k.ends_with("/offer_valid") ||
        k.ends_with("/emit_valid") || k.ends_with("/emit_result") || k.ends_with("/emit_route") ||
        k.ends_with(".packet_write") || k.ends_with(".packet_error") ||
        k.ends_with(".packet_level") || k.ends_with(".packet_upgrade") || k.ends_with(".pending") ||
        k.ends_with(".busy") || k.ends_with(".burst_final_packet") || k.ends_with(".input_last") ||
        k.ends_with(".refused") || k.ends_with(".return_result") || k.ends_with(".return_error") ||
        k.find(".field") != std::string::npos || k.ends_with("/ser.is_last") ||
        k.ends_with("/ser.low_used") || k.ends_with("/ser.group") || k.ends_with(".owner") ||
        k.ends_with(".winner") ||
        (k.starts_with("graph/") &&
         (k.find(".valid") != std::string::npos || k.find(".last") != std::string::npos ||
          k.find(".level") != std::string::npos))) {
      forward_barriers.insert(v.index);
    }
  }

  std::map<std::size_t, std::vector<ResKey>> stall_of;
  std::map<ResKey, std::vector<std::size_t>> res_stalls;
  const auto reg_rev = [&](const std::string &bind_key, const ResKey &rk) {
    if (const auto it = h.bindings.find(bind_key); it != h.bindings.end()) {
      auto &sv = res_stalls[rk];
      if (std::ranges::find(sv, it->second.index) == sv.end())
        sv.push_back(it->second.index);
    }
  };
  const auto reg_stall = [&](const std::string &bind_key, const ResKey &rk) {
    if (const auto it = h.bindings.find(bind_key); it != h.bindings.end()) {
      auto &vec = stall_of[it->second.index];
      if (std::ranges::find(vec, rk) == vec.end())
        vec.push_back(rk);
      reg_rev(bind_key, rk);
    }
  };

  std::map<std::string, std::vector<ResKey>> grants_by_output;
  for (const auto &[rk, nids] : res_nodes) {
    (void)nids;
    if (rk.first == "grant.held")
      grants_by_output[grant_output(rk.second)].push_back(rk);
  }

  for (const auto &[rk, nids] : res_nodes) {
    (void)nids;
    const auto &[kind, b] = rk;
    if (kind == "occupancy.pipe" || kind == "occupancy.endpoint_pipe") {
      reg_stall(b + ".input.ready", rk);
    } else if (kind == "occupancy.adapter") {
      reg_stall("dep/" + b + ".input.ready", rk);
    } else if (kind == "occupancy.crossing") {
      reg_stall(b + "/input.ready", rk);
    } else if (kind == "link.word") {
      reg_stall("view/" + b + ".out.ready", rk);
      reg_rev("view/" + b + ".in.ready", rk);
    } else if (kind == "grant.held") {
      const auto out = grant_output(b);
      reg_rev(out + ".held", rk);
      reg_rev(b + ".ready", rk);
      const auto &peers = grants_by_output.at(out);
      for (const auto &other : peers)
        if (other != rk)
          reg_stall(b + ".ready", other);
      if (peers.size() == 1)
        reg_stall(out + ".held", rk);
    } else if (kind == "output.wire") {
      reg_rev(b + ".ready", rk);
    } else if (kind == "join.held") {
      reg_stall(b + ".held", rk);
      reg_stall("dep/" + b + ".write.ready", rk);
      reg_stall("dep/" + b + ".read.ready", rk);
    } else if (kind == "source.merge") {
      reg_stall("dep/" + b + ".write.ready", rk);
      reg_stall("dep/" + b + ".read.ready", rk);
    } else if (kind == "source.entry") {
      reg_stall("dep/" + b + ".in.ready", rk);
    } else if (kind == "source.fragment") {
      reg_stall("dep/" + b + ".out.ready", rk);
    } else if (kind == "source.pool") {
      reg_stall("dep/" + b + ".count", rk);
      reg_stall("dep/" + b + ".write_state", rk);
      reg_stall("dep/" + b + ".read_state", rk);
    } else if (kind == "source.id_table") {
      reg_stall("dep/" + b + ".count0", rk);
      const auto prefix = b.substr(0, b.rfind("/id_table")) + "/request.ids.e";
      for (const auto &[k, v] : h.bindings) {
        (void)v;
        if (k.starts_with(prefix) && k.ends_with(".count"))
          reg_stall(k, rk);
      }
    } else if (kind == "source.return") {
      for (const char *suf :
           {".write.ready", ".read.ready", ".release", ".release_write", ".release_read",
            ".wrsp.valid", ".rrsp.valid", ".write.valid", ".read.valid"})
        reg_rev("dep/" + b + suf, rk);
    } else if (kind == "source.staging") {
      reg_stall("dep/" + b + ".ready", rk);
      reg_stall("dep/" + b + ".write.ready", rk);
      reg_stall("dep/" + b + ".read.ready", rk);
    } else if (kind == "gather.single" || kind == "gather.tag") {
      reg_stall("dep/" + b + ".in.ready", rk);
      reg_stall("dep/" + b + ".write.in.ready", rk);
      reg_stall("dep/" + b + ".read.in.ready", rk);
    } else if (kind == "marker.control" || kind == "marker.packet") {
      reg_stall(b, rk);
    } else if (kind == "target.join") {
      reg_stall("dep/" + b + ".ready", rk);
    } else if (kind == "target.pool") {
      for (const char *suf :
           {".ready", ".write.ready", ".read.ready", ".wreq.ready", ".rreq.ready", ".count"})
        reg_stall("dep/" + b + suf, rk);
    } else if (kind == "target.head") {
      reg_stall("dep/" + b + ".ready", rk);
      reg_stall("dep/" + b + ".wrsp.ready", rk);
      reg_stall("dep/" + b + ".rrsp.ready", rk);
    } else if (kind == "merge.single") {
      for (const char *suf :
           {".up_wreq.ready", ".up_rreq.ready", ".down_wrsp.ready", ".down_rrsp.ready"})
        reg_stall("dep/" + b + suf, rk);
    } else if (kind == "merge.stored") {
      reg_stall("dep/" + b + ".state", rk);
      reg_rev("dep/" + b + ".rrsp.ready", rk);
      reg_rev("dep/" + b + ".wrsp.ready", rk);
    } else if (kind == "log_bank.output") {
      reg_stall("dep/" + b + ".in.ready", rk);
    } else if (kind == "logger.slot") {
      reg_stall(b + ".hold", rk);
      reg_stall(b + ".valid", rk);
    } else if (kind == "logger.assembly") {
      reg_rev(b, rk);
      reg_rev(b + "_last", rk);
      const auto pref = "dep/" + b + ".word";
      for (const auto &[k, v] : h.bindings) {
        (void)v;
        if (k.starts_with(pref) && k.ends_with(".ready"))
          reg_stall(k, rk);
      }
    } else if (kind == "observe.head") {
      reg_stall(b + "/ready", rk);
      reg_stall("dep/" + b + ".ready", rk);
    }
  }

  std::vector<std::uint32_t> mark(ir.values.size(), 0);
  std::uint32_t stamp = 0;
  std::vector<std::size_t> stack;

  const auto walk_ready_multi = [&](const std::vector<std::size_t> &starts, bool follow_state,
                                    auto &&visit) {
    ++stamp;
    stack.clear();
    for (const auto s : starts) {
      if (mark[s] == stamp)
        continue;
      mark[s] = stamp;
      if (!visit(s, 0U))
        stack.push_back(s);
    }
    while (!stack.empty()) {
      const auto at = stack.back();
      stack.pop_back();
      const auto &v = ir.values[at];
      const auto push = [&](std::size_t nxt) {
        if (mark[nxt] == stamp)
          return;
        mark[nxt] = stamp;
        if (!visit(nxt, 1U))
          stack.push_back(nxt);
      };
      if (v.op == Op::State) {
        if (follow_state)
          push(ir.states[v.state.index].next.index);
        continue;
      }
      if (v.op == Op::Input || v.op == Op::Constant || v.op == Op::ClockGate)
        continue;
      if (!follow_state && (v.op == Op::Equal || v.op == Op::UnsignedLess)) {
        for (unsigned k = 0; k < operand_count(v.op); ++k) {
          const auto nxt = v.operands[k].index;
          if (stall_of.contains(nxt))
            push(nxt);
        }
        continue;
      }
      if (!follow_state && v.width > 1)
        continue;
      for (unsigned k = 0; k < operand_count(v.op); ++k) {
        const auto nxt = v.operands[k].index;
        if (!follow_state && ir.values[nxt].width > 1 && !stall_of.contains(nxt))
          continue;
        push(nxt);
      }
    }
    return stamp;
  };
  const auto walk_ready = [&](std::size_t start, bool follow_state, auto &&visit) {
    return walk_ready_multi({start}, follow_state, visit);
  };
  const auto walk_all_multi = [&](const std::vector<std::size_t> &starts, bool follow_state,
                                  auto &&visit) {
    ++stamp;
    stack.clear();
    for (const auto s : starts) {
      if (mark[s] == stamp)
        continue;
      mark[s] = stamp;
      if (!visit(s, 0U))
        stack.push_back(s);
    }
    while (!stack.empty()) {
      const auto at = stack.back();
      stack.pop_back();
      const auto &v = ir.values[at];
      const auto push = [&](std::size_t nxt) {
        if (mark[nxt] == stamp)
          return;
        mark[nxt] = stamp;
        if (!visit(nxt, 1U))
          stack.push_back(nxt);
      };
      if (v.op == Op::State) {
        if (follow_state)
          push(ir.states[v.state.index].next.index);
        continue;
      }
      if (v.op == Op::Input || v.op == Op::Constant || v.op == Op::ClockGate)
        continue;
      for (unsigned k = 0; k < operand_count(v.op); ++k)
        push(v.operands[k].index);
    }
    return stamp;
  };
  const auto any_marked = [&](const std::vector<std::size_t> &vals, std::uint32_t st) {
    return std::ranges::any_of(vals, [&](std::size_t id) { return mark[id] == st; });
  };

  std::set<std::tuple<std::string, ResKey, ResKey>> reported;
  const auto report = [&](const std::string &dir, const ResKey &A, const ResKey &B,
                          const std::string &via) {
    if (!reported.insert({dir, A, B}).second)
      return;
    res.mismatches.push_back(dir + ": " + B.first + " (" + B.second + ", via " + via + ") reads " +
                             A.first + " (" + A.second + "), no graph path A ->* B");
  };
  const auto x1_suppressed = [&](const ResKey &A) {
    if (A.first != "grant.held")
      return false;
    const auto out = grant_output(A.second);
    if (!out.starts_with("graph/rsp/") && !out.starts_with("graph/rsp_read/") &&
        !out.starts_with("graph/rsp_write/") && !out.starts_with("graph/rrsp/") &&
        !out.starts_with("graph/wrsp/"))
      return false;
    const auto ep = out.find(">endpoint/");
    if (ep == std::string::npos)
      return false;
    auto src = out.substr(ep + 10);
    if (const auto slash = src.find('/'); slash != std::string::npos)
      src.resize(slash);
    return active_exclusions.contains({"X1", "source/" + src});
  };
  const auto same_split_phase = [](const ResKey &A, const ResKey &B) {
    return A.second == B.second && ((A.first == "source.entry" && B.first == "source.fragment") ||
                                    (A.first == "source.fragment" && B.first == "source.entry"));
  };

  // Forward F1 & F2.
  const auto check_comb_ready = [&](const ResKey &B, const std::string &root_key) {
    const auto it = h.bindings.find(root_key);
    if (it == h.bindings.end())
      return;
    walk_ready(it->second.index, false, [&](std::size_t id, unsigned depth) {
      if (depth > 0 && forward_barriers.contains(id))
        return true;
      if (const auto sit = stall_of.find(id); sit != stall_of.end()) {
        bool hit_other = false;
        for (const auto &A : sit->second) {
          if (A == B || same_split_phase(A, B))
            continue;
          if (depth == 0 && graph_reaches_any(res_nodes.at(B), res_nodes.at(A)))
            continue;
          if (A.first == "source.fragment" && B.first != "occupancy.endpoint_pipe")
            continue;
          hit_other = true;
          if (A.first == "join.held" && !graph_reaches_any(res_nodes.at(A), res_nodes.at(B))) {
            if (one_stream_joins.contains(A.second)) {
              ++res.exempt["one_stream_join"];
              continue;
            }
            if (graph_reaches_any(res_nodes.at(B), res_nodes.at(A)) ||
                (B.first == "grant.held" &&
                 std::ranges::any_of(
                     grants_by_output.at(grant_output(B.second)), [&](const ResKey &peer) {
                       return graph_reaches_any(res_nodes.at(peer), res_nodes.at(A));
                     }))) {
              ++res.exempt["direction_select"];
              continue;
            }
          }
          ++res.f2_hits;
          if (!graph_reaches_any(res_nodes.at(A), res_nodes.at(B)) && !x1_suppressed(A))
            report("F2", A, B, root_key);
        }
        if (hit_other)
          return true;
      }
      return false;
    });
  };

  for (const auto &[B, nids] : res_nodes) {
    (void)nids;
    const auto &[kind, b] = B;
    if (kind == "occupancy.pipe" || kind == "occupancy.endpoint_pipe") {
      ++res.f1_checked;
      const auto in_it = h.bindings.find(b + ".input.ready");
      const auto out_it = h.bindings.find(b + ".output.ready");
      if (in_it != h.bindings.end() && out_it != h.bindings.end()) {
        bool reached = false;
        walk_ready(in_it->second.index, true, [&](std::size_t id, unsigned depth) {
          if (id == out_it->second.index) {
            reached = true;
            return true;
          }
          if (depth == 0)
            return false;
          if (forward_barriers.contains(id) || request_hold_vals.contains(id))
            return true;
          if (const auto so = state_owner.find(id); so != state_owner.end() && so->second != b)
            return true;
          return false;
        });
        if (!reached)
          res.mismatches.push_back("F1: pipe " + b + " input.ready does not reach output.ready");
      }
      check_comb_ready(B, b + ".output.ready");
    } else if (kind == "occupancy.adapter") {
      ++res.f1_checked;
      const auto in_it = h.bindings.find("dep/" + b + ".input.ready");
      const auto out_it = h.bindings.find("dep/" + b + ".output.ready");
      if (in_it != h.bindings.end() && out_it != h.bindings.end()) {
        bool reached = false;
        walk_ready(in_it->second.index, true, [&](std::size_t id, unsigned depth) {
          if (id == out_it->second.index) {
            reached = true;
            return true;
          }
          if (depth == 0)
            return false;
          if (forward_barriers.contains(id) || request_hold_vals.contains(id))
            return true;
          if (const auto so = state_owner.find(id); so != state_owner.end() && so->second != b)
            return true;
          return false;
        });
        if (!reached)
          res.mismatches.push_back("F1: adapter " + b + " input.ready does not reach output.ready");
      }
      check_comb_ready(B, "dep/" + b + ".output.ready");
    } else if (kind == "occupancy.crossing") {
      ++res.f1_checked;
      const auto in_it = h.bindings.find(b + "/input.ready");
      const auto out_it = h.bindings.find(b + "/output.ready");
      if (in_it != h.bindings.end() && out_it != h.bindings.end()) {
        bool reached = false;
        walk_ready(in_it->second.index, true, [&](std::size_t id, unsigned depth) {
          if (id == out_it->second.index) {
            reached = true;
            return true;
          }
          if (depth == 0)
            return false;
          if (forward_barriers.contains(id) || request_hold_vals.contains(id))
            return true;
          if (const auto so = state_owner.find(id);
              so != state_owner.end() && so->second != b && so->second != b + "/receive")
            return true;
          return false;
        });
        if (!reached)
          res.mismatches.push_back("F1: crossing " + b +
                                   " input.ready does not reach output.ready");
      }
      check_comb_ready(B, b + "/output.ready");
    } else if (kind == "grant.held") {
      check_comb_ready(B, grant_output(b) + ".ready");
    } else if (kind == "output.wire") {
      check_comb_ready(B, b + ".ready");
    } else if (kind == "join.held") {
      check_comb_ready(B, "dep/" + b + ".out.ready");
    } else if (kind == "link.word") {
      check_comb_ready(B, "view/" + b + ".out.ready");
    } else if (kind == "source.merge") {
      for (const char *suf : {".write.ready", ".read.ready", ".sink.ready", ".out.ready"})
        check_comb_ready(B, "dep/" + b + suf);
    } else if (kind == "source.entry") {
      check_comb_ready(B, "dep/" + b + ".in.ready");
      check_comb_ready(B, "dep/" + b + ".out.ready");
    } else if (kind == "source.fragment") {
      check_comb_ready(B, "dep/" + b + ".out.ready");
    } else if (kind == "gather.single" || kind == "gather.tag") {
      for (const char *suf : {".out.ready", ".write.out.ready", ".read.out.ready"})
        check_comb_ready(B, "dep/" + b + suf);
    } else if (kind == "target.join" || kind == "target.head") {
      check_comb_ready(B, "dep/" + b + ".ready");
    } else if (kind == "log_bank.output") {
      check_comb_ready(B, "dep/" + b + ".out.ready");
    } else if (kind == "logger.assembly") {
      const auto pref = "dep/" + b + ".word";
      for (const auto &[k, v] : h.bindings) {
        (void)v;
        if (k.starts_with(pref) && k.ends_with(".ready"))
          check_comb_ready(B, k);
      }
    } else if (kind == "observe.head") {
      check_comb_ready(B, b + "/ready");
      check_comb_ready(B, "dep/" + b + ".ready");
    }
  }

  // Forward F3 (endpoint-local state, unit-turn hold, and M3 continuation).
  const auto owns_prefix = [](std::string_view resource, std::string_view prefix,
                              std::string_view name) {
    return resource.starts_with(prefix) && resource.substr(prefix.size()).starts_with(name) &&
           (resource.size() == prefix.size() + name.size() ||
            resource[prefix.size() + name.size()] == '/');
  };
  std::map<std::size_t, ResKey> valid_source_of;
  for (const auto &[rk, nids] : res_nodes) {
    (void)nids;
    if (rk.first == "source.fragment") {
      if (const auto it = h.bindings.find("dep/" + rk.second + ".out.valid");
          it != h.bindings.end())
        valid_source_of.try_emplace(it->second.index, rk);
    } else if (rk.first == "link.word") {
      if (const auto it = h.bindings.find("view/" + rk.second + ".out.valid");
          it != h.bindings.end())
        valid_source_of.try_emplace(it->second.index, rk);
    }
  }

  for (const auto &[B, nids] : res_nodes) {
    (void)nids;
    const auto &[kind, b] = B;
    if (kind == "target.pool") {
      const auto comp = res_component.at(B);
      const auto tname = comp.substr(7);
      for (const char *suf :
           {".ready", ".write.ready", ".read.ready", ".wreq.ready", ".rreq.ready"}) {
        const auto root_key = "dep/" + b + suf;
        const auto it = h.bindings.find(root_key);
        if (it == h.bindings.end())
          continue;
        walk_ready(it->second.index, true, [&](std::size_t id, unsigned depth) {
          if (depth == 0)
            return false;
          if (forward_barriers.contains(id) || request_hold_vals.contains(id))
            return true;
          if (const auto sit = stall_of.find(id); sit != stall_of.end()) {
            bool hit = false;
            for (const auto &A : sit->second) {
              if (A == B)
                continue;
              const auto &kA = A.first;
              if (kA != "target.head" && kA != "occupancy.endpoint_pipe" &&
                  kA != "occupancy.crossing" && kA != "log_bank.output" && kA != "merge.stored" &&
                  kA != "merge.single")
                continue;
              if (res_component.at(A) != comp)
                continue;
              if (kA == "occupancy.endpoint_pipe" &&
                  (A.second.ends_with("/pipe/arrival") || A.second.ends_with("/pipe/dispatch"))) {
                hit = true;
                continue;
              }
              hit = true;
              ++res.f3_hits;
              if (!graph_reaches_any(res_nodes.at(A), res_nodes.at(B)))
                report("F3", A, B, root_key);
            }
            if (hit)
              return true;
          }
          if (const auto so = state_owner.find(id); so != state_owner.end()) {
            const bool mine = owns_prefix(so->second, "target/", tname) ||
                              owns_prefix(so->second, "burst_service/", tname) ||
                              owns_prefix(so->second, "log_bank/", tname) ||
                              owns_prefix(so->second, "cut/log_bank/", tname);
            if (!mine)
              return true;
          }
          return false;
        });
      }
    } else if (kind == "source.staging") {
      const auto comp = res_component.at(B);
      const auto sname = comp.substr(7);
      for (const char *suf : {".ready", ".write.ready", ".read.ready"}) {
        const auto root_key = "dep/" + b + suf;
        const auto it = h.bindings.find(root_key);
        if (it == h.bindings.end())
          continue;
        walk_ready(it->second.index, true, [&](std::size_t id, unsigned depth) {
          if (depth == 0)
            return false;
          if (forward_barriers.contains(id) || request_hold_vals.contains(id))
            return true;
          if (const auto sit = stall_of.find(id); sit != stall_of.end()) {
            bool stop = false;
            for (const auto &A : sit->second) {
              if (A == B)
                continue;
              if (res_component.at(A) == comp &&
                  (A.first == "source.merge" || A.first == "source.entry" ||
                   A.first == "source.pool" || A.first == "source.id_table")) {
                stop = true;
                continue;
              }
              if (A.first == "occupancy.endpoint_pipe" && res_component.at(A) == comp) {
                if (request_stage_pipe(A.second)) {
                  ++res.exempt["staging_request_state"];
                  stop = true;
                  continue;
                }
                ++res.f3_hits;
                if (!graph_reaches_any(res_nodes.at(A), res_nodes.at(B)))
                  report("F3", A, B, root_key);
                return true;
              }
            }
            if (stop)
              return true;
          }
          if (const auto so = state_owner.find(id); so != state_owner.end()) {
            if (!owns_prefix(so->second, "source/", sname))
              return true;
          }
          return false;
        });
      }
    } else if (kind == "source.entry") {
      const auto comp = res_component.at(B);
      const auto sname = comp.substr(7);
      const auto hold_it = h.bindings.find("source/" + sname + "/request.hold");
      const auto in_it = h.bindings.find("dep/" + b + ".in.ready");
      if (hold_it != h.bindings.end() && in_it != h.bindings.end()) {
        bool reads_hold = false;
        walk_ready(in_it->second.index, false, [&](std::size_t id, unsigned) {
          if (id == hold_it->second.index) {
            reads_hold = true;
            return true;
          }
          return false;
        });
        if (reads_hold) {
          // The turn stops only a word that takes a unit (split_requests): with every AND of a
          // direction's unit-taking condition cut away, this ready reads no state of the turn.
          // The other direction's condition counts too, because a join behind the source reads
          // whether that direction offers a word.
          ++res.turn_checked;
          const auto stem = "dep/source/" + sname + "/request";
          const auto takes = h.bindings.find(stem + "/write.takes"),
                     other = h.bindings.find(stem + "/read.takes");
          if (takes == h.bindings.end() || other == h.bindings.end()) {
            res.mismatches.push_back("TURN: no unit-taking condition bound for " + b);
          } else {
            const auto free = fan_in(ir, {in_it->second.index}, false, [&](std::size_t id) {
              const auto &v = ir.values[id];
              return v.op == Op::BitAnd && std::ranges::any_of(v.operands, [&](ValueId operand) {
                       return operand.index == takes->second.index ||
                              operand.index == other->second.index;
                     });
            });
            for (const char *state : {".hold", ".owner", ".last_read"})
              if (const auto it = h.bindings.find("source/" + sname + "/request" + state);
                  it == h.bindings.end() || free[it->second.index])
                res.mismatches.push_back("TURN: " + b + " reads request" + state +
                                         " for a word that takes no unit");
          }
          const auto hold_next = ir.states[ir.values[hold_it->second.index].state.index].next.index;
          walk_ready(hold_next, false, [&](std::size_t id, unsigned depth) {
            if (depth > 0 && forward_barriers.contains(id))
              return true;
            if (const auto sit = stall_of.find(id); sit != stall_of.end()) {
              bool hit = false;
              for (const auto &A : sit->second) {
                if (A == B || same_split_phase(A, B))
                  continue;
                if (A.first == "source.fragment")
                  continue;
                if (A.first == "source.entry" && res_component.at(A) == comp)
                  continue;
                hit = true;
                ++res.f3_hits;
                if (!graph_reaches_any(res_nodes.at(A), res_nodes.at(B)))
                  report("F3", A, B, "source/" + sname + "/request.hold");
              }
              if (hit)
                return true;
            }
            return false;
          });
        }
      }
    } else if (kind == "occupancy.endpoint_pipe") {
      const auto comp = res_component.at(B);
      const bool is_target = comp.starts_with("target/");
      const auto ename = comp.substr(7);
      if (const auto out_it = h.bindings.find(b + ".output.ready"); out_it != h.bindings.end()) {
        walk_ready(out_it->second.index, true, [&](std::size_t id, unsigned depth) {
          if (depth == 0)
            return false;
          if (forward_barriers.contains(id) || request_hold_vals.contains(id))
            return true;
          if (const auto sit = stall_of.find(id); sit != stall_of.end()) {
            bool hit = false;
            for (const auto &A : sit->second) {
              if (A == B || res_component.at(A) != comp)
                continue;
              const auto &kA = A.first;
              if (kA == "source.pool" || kA == "source.id_table" || kA == "marker.control") {
                hit = true;
                continue;
              }
              if (kA != "target.head" && kA != "target.pool" && kA != "source.merge" &&
                  kA != "source.entry" && kA != "source.fragment" && kA != "source.staging" &&
                  kA != "occupancy.endpoint_pipe")
                continue;
              hit = true;
              ++res.f3_hits;
              if (!graph_reaches_any(res_nodes.at(A), res_nodes.at(B)))
                report("F3", A, B, b + ".output.ready");
            }
            if (hit)
              return true;
          }
          if (const auto so = state_owner.find(id); so != state_owner.end()) {
            bool mine = false;
            if (is_target) {
              mine = owns_prefix(so->second, "target/", ename) ||
                     owns_prefix(so->second, "burst_service/", ename);
            } else {
              const auto place = b.substr(b.rfind("/pipe/") + 6);
              const bool write_ch =
                  place == "aw" || place == "w" || place == "b" || place == "packets/write";
              const bool read_ch = place == "ar" || place == "r" || place == "packets/read";
              if (write_ch && owns_prefix(so->second, "source/" + ename + "/", "read"))
                mine = false;
              else if (read_ch && owns_prefix(so->second, "source/" + ename + "/", "write"))
                mine = false;
              else
                mine = owns_prefix(so->second, "source/", ename);
            }
            if (!mine)
              return true;
          }
          return false;
        });
      }
    } else if (kind == "marker.control") {
      const auto comp = res_component.at(B);
      const ResKey pkt{"marker.packet", comp + "/marker.data_held"};
      if (res_nodes.contains(pkt)) {
        if (const auto ci = h.bindings.find(b), pi = h.bindings.find(pkt.second);
            ci != h.bindings.end() && pi != h.bindings.end()) {
          const auto st = walk_all_multi({ci->second.index}, true, [&](std::size_t id, unsigned d) {
            if (d == 0)
              return false;
            if (const auto so = state_owner.find(id); so != state_owner.end())
              return !owns_prefix(so->second, "source/", comp.substr(7));
            return false;
          });
          if (mark[pi->second.index] == st) {
            ++res.f3_hits;
            if (!graph_reaches_any(res_nodes.at(pkt), res_nodes.at(B)))
              report("F3", pkt, B, b);
          }
        }
      }
    } else if (kind == "join.held") {
      // Write-packet continuation into a target join (M3): write.valid traces to source.fragment
      // or link.word.
      if (const auto wi = h.bindings.find("dep/" + b + "/write.valid"); wi != h.bindings.end()) {
        walk_all_multi({wi->second.index}, false, [&](std::size_t id, unsigned depth) {
          if (const auto vit = valid_source_of.find(id); vit != valid_source_of.end()) {
            const auto &from = vit->second;
            if (from.first == "source.fragment") {
              const auto target = b.substr(14, b.rfind("/join") - 14);
              const auto source = from.second.substr(7, from.second.find('/', 7) - 7);
              if (!routed.contains({source, target})) {
                ++res.exempt["unrouted_source"];
                return true;
              }
              if (one_stream_joins.contains(b) && from.second.ends_with("/read")) {
                ++res.exempt["one_stream_join"];
                return true;
              }
            }
            ++res.f3_hits;
            if (!graph_reaches_any(res_nodes.at(from), res_nodes.at(B)))
              report("F3", from, B, "dep/" + b + "/write.valid");
            return true;
          }
          return depth > 0 && ir.values[id].op == Op::State;
        });
      }
    }
  }

  // Reverse direction: expand linear helpers (grant.{before,after,other}, target.behind) and check
  // every direct hardware edge per rule (batched by destination (kind, binding)).
  struct DestGroup {
    std::uint32_t rep_vid = 0;
    std::vector<std::tuple<std::uint32_t, std::uint32_t, DependencyRule>> edges;
  };
  const auto res_key_of = [](const DependencyNode &n) -> ResKey {
    if (n.kind == "grant.held")
      return {n.kind, n.binding + ".hop/" + grant_input(n.key)};
    return {n.kind, n.binding};
  };
  std::map<ResKey, DestGroup> incoming_by_v;
  const auto add_direct = [&](std::uint32_t from, std::uint32_t to, DependencyRule r) {
    const auto &vn = g.nodes[to];
    auto &grp = incoming_by_v[res_key_of(vn)];
    if (grp.edges.empty())
      grp.rep_vid = to;
    grp.edges.push_back({from, to, r});
  };
  for (const auto &e : g.edges) {
    const auto &u = g.nodes[e.from], &v = g.nodes[e.to];
    if (u.kind.starts_with("endpoint.") || v.kind.starts_with("endpoint."))
      continue;
    if (is_helper_dependency_node(u))
      continue;
    if (!is_helper_dependency_node(v)) {
      add_direct(e.from, e.to, e.rule);
      continue;
    }
    std::set<std::uint32_t> seen{e.to};
    std::vector<std::uint32_t> q{e.to};
    for (std::size_t qi = 0; qi < q.size(); ++qi) {
      for (const auto &[nxt, r] : typed_adj[q[qi]]) {
        if (is_helper_dependency_node(g.nodes[nxt])) {
          if (seen.insert(nxt).second)
            q.push_back(nxt);
        } else {
          add_direct(e.from, nxt, r);
        }
      }
    }
  }

  const auto ready_roots = [&](const DependencyNode &n) {
    std::vector<std::size_t> roots;
    const auto add = [&](const std::string &k) {
      if (const auto it = h.bindings.find(k); it != h.bindings.end())
        roots.push_back(it->second.index);
    };
    const auto &b = n.binding;
    if (n.kind == "occupancy.pipe" || n.kind == "occupancy.endpoint_pipe") {
      add(b + ".output.ready");
    } else if (n.kind == "occupancy.adapter") {
      add("dep/" + b + ".output.ready");
    } else if (n.kind == "occupancy.crossing") {
      add(b + "/output.ready");
    } else if (n.kind == "grant.held" || n.kind == "output.wire") {
      add(b + ".ready");
    } else if (n.kind == "join.held") {
      add("dep/" + b + ".out.ready");
    } else if (n.kind == "link.word") {
      add("view/" + b + ".out.ready");
      add("view/" + b + ".in.ready");
    } else if (n.kind == "source.merge") {
      for (const char *suf : {".out.ready", ".sink.ready", ".write.ready", ".read.ready"})
        add("dep/" + b + suf);
    } else if (n.kind == "source.entry") {
      add("dep/" + b + ".in.ready");
      add("dep/" + b + ".out.ready");
    } else if (n.kind == "source.fragment") {
      add("dep/" + b + ".out.ready");
    } else if (n.kind == "source.pool") {
      add("dep/" + b + ".count");
      add("dep/" + b + ".write_state");
      add("dep/" + b + ".read_state");
    } else if (n.kind == "source.id_table") {
      add("dep/" + b + ".count0");
      const auto prefix = b.substr(0, b.rfind("/id_table")) + "/request.ids.e";
      for (const auto &[k, v] : h.bindings)
        if (k.starts_with(prefix) && k.ends_with(".count"))
          roots.push_back(v.index);
    } else if (n.kind == "source.return") {
      for (const char *suf :
           {".write.ready", ".read.ready", ".release", ".release_write", ".release_read"})
        add("dep/" + b + suf);
    } else if (n.kind == "source.staging") {
      add("dep/" + b + ".ready");
      add("dep/" + b + ".write.ready");
      add("dep/" + b + ".read.ready");
    } else if (n.kind == "gather.single" || n.kind == "gather.tag") {
      for (const char *suf : {".out.ready", ".write.out.ready", ".read.out.ready"})
        add("dep/" + b + suf);
    } else if (n.kind == "marker.control" || n.kind == "marker.packet") {
      const auto base = n.component + "/marker";
      add("dep/" + base + ".out.ready");
      add("dep/" + base + ".in.ready");
      add(b);
    } else if (n.kind == "target.join") {
      add("dep/" + b + ".ready");
      add("dep/" + b.substr(0, b.rfind("/join")) + "/join.out.ready");
    } else if (n.kind == "target.pool") {
      for (const char *suf :
           {".ready", ".write.ready", ".read.ready", ".wreq.ready", ".rreq.ready", ".count"})
        add("dep/" + b + suf);
    } else if (n.kind == "target.head") {
      add("dep/" + b + ".ready");
      add("dep/" + b + ".wrsp.ready");
      add("dep/" + b + ".rrsp.ready");
    } else if (n.kind == "merge.single") {
      for (const char *suf : {".up_wreq.ready", ".up_rreq.ready", ".up_wrsp.ready",
                              ".up_rrsp.ready", ".down_wrsp.ready", ".down_rrsp.ready"})
        add("dep/" + b + suf);
    } else if (n.kind == "merge.stored") {
      add("dep/" + b + ".rrsp.ready");
      add("dep/" + b + ".wrsp.ready");
      add("dep/" + b + ".state");
    } else if (n.kind == "log_bank.output") {
      add("dep/" + b + ".out.ready");
    } else if (n.kind == "logger.slot") {
      add(b + ".hold");
      add(b + ".valid");
    } else if (n.kind == "logger.assembly") {
      add(b);
      add(b + "_last");
      const auto pref = "dep/" + b + ".word";
      for (const auto &[k, v] : h.bindings)
        if (k.starts_with(pref) && k.ends_with(".ready"))
          roots.push_back(v.index);
    } else if (n.kind == "observe.head") {
      add(b + "/ready");
      add("dep/" + b + ".ready");
      add(b + "/pending");
      add("dep/" + b + ".pending");
    }
    return roots;
  };

  std::map<std::string, std::size_t> input_ports;
  for (std::size_t i = 0; i < ir.values.size(); ++i)
    if (ir.values[i].op == Op::Input)
      input_ports.try_emplace(ir.ports[ir.values[i].input_port.index].name, i);

  const auto allow_comp = [&](const std::string &comp, std::size_t id) {
    const auto so = state_owner.find(id);
    if (so == state_owner.end())
      return true;
    if (comp.starts_with("target/")) {
      const auto tname = comp.substr(7);
      return owns_prefix(so->second, "target/", tname) ||
             owns_prefix(so->second, "burst_service/", tname) ||
             owns_prefix(so->second, "log_bank/", tname) ||
             owns_prefix(so->second, "cut/log_bank/", tname);
    }
    if (comp.starts_with("source/"))
      return owns_prefix(so->second, "source/", comp.substr(7));
    if (comp.starts_with("observe/")) {
      const auto oname = comp.substr(8);
      return owns_prefix(so->second, "observe/", oname) ||
             owns_prefix(so->second, "log_bank/", oname) ||
             so->second.find("/" + oname + "/") != std::string::npos;
    }
    return so->second == comp;
  };
  const auto get_stalls = [&](const DependencyNode &n) -> const std::vector<std::size_t> & {
    static const std::vector<std::size_t> empty;
    const auto it = res_stalls.find(res_key_of(n));
    return it == res_stalls.end() ? empty : it->second;
  };

  for (auto &[rk_v, grp] : incoming_by_v) {
    (void)rk_v;
    auto &edges_in = grp.edges;
    std::ranges::sort(edges_in);
    edges_in.erase(std::unique(edges_in.begin(), edges_in.end()), edges_in.end());
    const auto &v = g.nodes[grp.rep_vid];
    const auto v_roots = ready_roots(v);
    std::vector<bool> ok(edges_in.size(), false);

    if (!v_roots.empty()) {
      const auto st_comb = walk_ready_multi(v_roots, false, [&](std::size_t id, unsigned depth) {
        return depth > 0 && forward_barriers.contains(id);
      });
      for (std::size_t idx = 0; idx < edges_in.size(); ++idx) {
        const auto uid = std::get<0>(edges_in[idx]);
        const auto rule = std::get<2>(edges_in[idx]);
        if (rule == DependencyRule::Contention || rule == DependencyRule::Downstream ||
            rule == DependencyRule::ReturnStage || rule == DependencyRule::Occupancy ||
            rule == DependencyRule::SourceUnit) {
          if (any_marked(get_stalls(g.nodes[uid]), st_comb))
            ok[idx] = true;
        }
      }
    }

    bool need_comp = false;
    for (std::size_t idx = 0; idx < edges_in.size(); ++idx) {
      if (ok[idx])
        continue;
      const auto rule = std::get<2>(edges_in[idx]);
      if (rule == DependencyRule::PoolWait || rule == DependencyRule::SourceUnit ||
          rule == DependencyRule::ReturnStage || rule == DependencyRule::MergeOrder ||
          rule == DependencyRule::Occupancy || rule == DependencyRule::StoredRequest ||
          rule == DependencyRule::StoredWord || rule == DependencyRule::Contention)
        need_comp = true;
    }
    if (need_comp && !v_roots.empty()) {
      const auto st_comp = walk_ready_multi(v_roots, true, [&](std::size_t id, unsigned depth) {
        if (depth == 0)
          return false;
        if (forward_barriers.contains(id))
          return true;
        return ir.values[id].op == Op::State && !allow_comp(v.component, id);
      });
      for (std::size_t idx = 0; idx < edges_in.size(); ++idx) {
        if (ok[idx])
          continue;
        const auto uid = std::get<0>(edges_in[idx]);
        const auto rule = std::get<2>(edges_in[idx]);
        const auto &u = g.nodes[uid];
        if ((rule == DependencyRule::PoolWait && v.kind == "target.pool") ||
            (rule == DependencyRule::SourceUnit && u.kind != "target.head" &&
             u.kind != "source.return" &&
             !(v.kind == "source.entry" && u.kind != "source.pool" && u.kind != "source.id_table" &&
               u.kind != "marker.control")) ||
            rule == DependencyRule::ReturnStage || rule == DependencyRule::MergeOrder ||
            rule == DependencyRule::StoredRequest || rule == DependencyRule::StoredWord ||
            (rule == DependencyRule::Contention && v.kind == "merge.stored") ||
            (rule == DependencyRule::Occupancy && !u.kind.starts_with("env.") &&
             u.component == v.component)) {
          if (any_marked(get_stalls(u), st_comp))
            ok[idx] = true;
          // An engine waits until its final packet has left the packets pipe: its state reads the
          // output register of that pipe, and so does the port stage in front of the engine.
          else if (rule == DependencyRule::Occupancy && u.kind == "occupancy.endpoint_pipe" &&
                   u.binding.find("/pipe/packets") != std::string::npos)
            if (const auto kept = storage_by_res.find(u.binding);
                kept != storage_by_res.end() && any_marked(kept->second, st_comp))
              ok[idx] = true;
        }
      }
    }

    bool need_full_ready = false;
    for (std::size_t idx = 0; idx < edges_in.size(); ++idx) {
      if (ok[idx])
        continue;
      const auto rule = std::get<2>(edges_in[idx]);
      if (rule == DependencyRule::Contention || rule == DependencyRule::Downstream ||
          (rule == DependencyRule::PoolWait && v.kind != "target.pool") ||
          rule == DependencyRule::Occupancy || rule == DependencyRule::Environment)
        need_full_ready = true;
    }
    if (need_full_ready && !v_roots.empty()) {
      const auto st_full = walk_ready_multi(v_roots, true, [&](std::size_t id, unsigned depth) {
        return depth > 0 && forward_barriers.contains(id);
      });
      for (std::size_t idx = 0; idx < edges_in.size(); ++idx) {
        if (ok[idx])
          continue;
        const auto uid = std::get<0>(edges_in[idx]);
        const auto rule = std::get<2>(edges_in[idx]);
        const auto &u = g.nodes[uid];
        if (rule == DependencyRule::Contention || rule == DependencyRule::Downstream ||
            (rule == DependencyRule::PoolWait && v.kind != "target.pool")) {
          if (any_marked(get_stalls(u), st_full))
            ok[idx] = true;
        } else if (rule == DependencyRule::Occupancy) {
          if (!u.kind.starts_with("env.")) {
            if (any_marked(get_stalls(u), st_full))
              ok[idx] = true;
          } else if (u.kind == "env.target_request" || u.kind == "env.consumer") {
            const auto ename = u.key.substr(0, u.key.find('/'));
            const std::string pref =
                u.kind == "env.consumer" ? "nl_i_" + ename + "_" : "nl_t_" + ename + "_";
            std::vector<std::size_t> eports;
            for (const auto &[pname, pid] : input_ports)
              if (pname.starts_with(pref) && pname.ends_with("ready"))
                eports.push_back(pid);
            ok[idx] = eports.empty() || any_marked(eports, st_full);
          } else {
            ok[idx] = true;
          }
        } else if (rule == DependencyRule::Environment) {
          const auto ename = u.key.substr(0, u.key.find('/'));
          if (u.kind == "env.consumer") {
            std::vector<std::size_t> eports;
            for (const auto &[pname, pid] : input_ports)
              if (pname.starts_with("nl_i_" + ename + "_") &&
                  (pname.ends_with("rready") || pname.ends_with("bready") ||
                   pname.ends_with("d_ready")))
                eports.push_back(pid);
            if (eports.empty()) {
              ok[idx] = std::ranges::any_of(input_ports, [&](const auto &kv) {
                return kv.first.starts_with("nl_i_" + ename + "_");
              });
            } else {
              ok[idx] = any_marked(eports, st_full);
            }
          } else if (u.kind == "env.target_request") {
            std::vector<std::size_t> eports;
            for (const auto &[pname, pid] : input_ports)
              if (pname.starts_with("nl_t_" + ename + "_") &&
                  (pname.ends_with("ready") || pname.ends_with("ack_i") ||
                   pname.ends_with("err_i") || pname.ends_with("stall_i")))
                eports.push_back(pid);
            ok[idx] = eports.empty() || any_marked(eports, st_full);
          } else if (u.kind == "env.source_data") {
            ok[idx] = std::ranges::any_of(input_ports, [&](const auto &kv) {
              return kv.first.starts_with("nl_i_" + ename + "_");
            });
          } else if (u.kind == "env.bank_done" || u.kind == "env.logger_wait") {
            ok[idx] = true;
          }
        }
      }
    }

    bool need_held_all = false;
    for (std::size_t idx = 0; idx < edges_in.size(); ++idx)
      if (!ok[idx] && (std::get<2>(edges_in[idx]) == DependencyRule::Continuation ||
                       std::get<2>(edges_in[idx]) == DependencyRule::SourceData))
        need_held_all = true;
    if (need_held_all) {
      std::vector<std::size_t> hroots;
      if (v.kind == "grant.held" || v.kind == "join.held") {
        if (const auto hi = h.bindings.find(v.binding + ".held"); hi != h.bindings.end())
          hroots.push_back(ir.states[ir.values[hi->second.index].state.index].next.index);
      } else if (v.kind == "output.wire") {
        if (const auto vi = h.bindings.find(v.binding + ".valid"); vi != h.bindings.end())
          hroots.push_back(vi->second.index);
        else
          hroots = v_roots;
      } else if (v.kind == "marker.control" || v.kind == "marker.packet") {
        if (const auto mi = h.bindings.find(v.binding); mi != h.bindings.end())
          hroots.push_back(mi->second.index);
      } else {
        hroots = v_roots;
      }
      if (!hroots.empty()) {
        const auto st_all =
            walk_all_multi(hroots, true, [&](std::size_t, unsigned) { return false; });
        for (std::size_t idx = 0; idx < edges_in.size(); ++idx) {
          if (ok[idx])
            continue;
          const auto uid = std::get<0>(edges_in[idx]);
          const auto rule = std::get<2>(edges_in[idx]);
          const auto &u = g.nodes[uid];
          if (rule == DependencyRule::SourceData) {
            const auto &sname = u.key;
            for (const char *suf :
                 {"_wvalid", "_wlast", "_awvalid", "_arvalid", "_pwrite", "_psel", "_hwrite",
                  "_htrans", "_we", "_stb", "_cyc", "_a_valid", "_a_opcode"})
              if (const auto it = input_ports.find("nl_i_" + sname + suf);
                  it != input_ports.end() && mark[it->second] == st_all) {
                ok[idx] = true;
                break;
              }
          } else if (rule == DependencyRule::Continuation) {
            if (v.kind == "marker.control" && u.kind == "marker.packet") {
              if (const auto pi = h.bindings.find(u.binding);
                  pi != h.bindings.end() && mark[pi->second.index] == st_all)
                ok[idx] = true;
            } else {
              std::vector<std::size_t> u_sigs = get_stalls(u);
              const auto add_u = [&](const std::string &k) {
                if (const auto it = h.bindings.find(k); it != h.bindings.end())
                  u_sigs.push_back(it->second.index);
              };
              const auto &ub = u.binding;
              if (u.kind == "source.merge" || u.kind == "source.entry" ||
                  u.kind == "source.fragment")
                add_u("dep/" + ub + ".out.valid");
              else if (u.kind == "target.head")
                add_u("dep/" + ub + ".valid");
              else if (u.kind == "occupancy.pipe" || u.kind == "occupancy.endpoint_pipe")
                add_u(ub + ".output.valid");
              else if (u.kind == "occupancy.adapter")
                add_u("dep/" + ub + ".output.valid");
              else if (u.kind == "occupancy.crossing")
                add_u(ub + "/output.valid");
              if (any_marked(u_sigs, st_all))
                ok[idx] = true;
              else if (const auto sit = storage_by_res.find(ub);
                       sit != storage_by_res.end() && any_marked(sit->second, st_all))
                ok[idx] = true;
              else if (u.kind == "link.word") {
                const auto slash = u.key.find('/');
                const auto gt = u.key.find('>');
                if (slash != std::string::npos && gt != std::string::npos) {
                  const auto from_node = u.key.substr(slash + 1, gt - slash - 1);
                  if (h.bindings.contains(v.binding + ".hop/node/" + from_node + ".ready") ||
                      h.bindings.contains(v.binding + ".hop/endpoint/" + from_node + ".ready"))
                    ok[idx] = true;
                }
              } else if (u.kind == "grant.held" || u.kind == "output.wire") {
                const auto st_u =
                    walk_ready_multi(ready_roots(u), true, [&](std::size_t id, unsigned depth) {
                      return depth > 0 && forward_barriers.contains(id);
                    });
                if (any_marked(get_stalls(v), st_u))
                  ok[idx] = true;
              }
            }
          }
        }
      }
    }

    if (v.kind == "source.return") {
      std::vector<std::size_t> v_sigs;
      for (const char *suf : {".release", ".release_write", ".release_read", ".wrsp.valid",
                              ".rrsp.valid", ".write.valid", ".read.valid"})
        if (const auto it = h.bindings.find("dep/" + v.binding + suf); it != h.bindings.end())
          v_sigs.push_back(it->second.index);
      if (!v_sigs.empty()) {
        const auto st_ret =
            walk_all_multi(v_sigs, true, [&](std::size_t, unsigned) { return false; });
        for (std::size_t idx = 0; idx < edges_in.size(); ++idx) {
          if (ok[idx])
            continue;
          const auto uid = std::get<0>(edges_in[idx]);
          const auto rule = std::get<2>(edges_in[idx]);
          const auto &u = g.nodes[uid];
          if (rule == DependencyRule::SourceUnit && u.kind == "target.head") {
            if (const auto it = h.bindings.find("dep/" + u.binding + ".valid");
                it != h.bindings.end() && mark[it->second.index] == st_ret)
              ok[idx] = true;
          }
        }
      }
    }

    if (v.kind == "source.pool" || v.kind == "source.id_table" || v.kind == "source.merge") {
      bool need_pool_all = false;
      for (std::size_t idx = 0; idx < edges_in.size(); ++idx)
        if (!ok[idx] && std::get<2>(edges_in[idx]) == DependencyRule::SourceUnit)
          need_pool_all = true;
      if (need_pool_all && !v_roots.empty()) {
        const auto st_pa = walk_all_multi(v_roots, true, [&](std::size_t id, unsigned depth) {
          return depth > 0 && ir.values[id].op == Op::State && !allow_comp(v.component, id);
        });
        for (std::size_t idx = 0; idx < edges_in.size(); ++idx)
          if (!ok[idx] && std::get<2>(edges_in[idx]) == DependencyRule::SourceUnit &&
              any_marked(get_stalls(g.nodes[std::get<0>(edges_in[idx])]), st_pa))
            ok[idx] = true;
      }
    }

    if (v.kind == "source.entry") {
      bool need_c5 = false, need_unpooled = false;
      for (std::size_t idx = 0; idx < edges_in.size(); ++idx)
        if (!ok[idx] && std::get<2>(edges_in[idx]) == DependencyRule::SourceUnit) {
          if (g.nodes[std::get<0>(edges_in[idx])].kind == "source.pool")
            need_unpooled = true;
          else
            need_c5 = true;
        }
      if (need_unpooled) {
        if (const auto vi = h.bindings.find("dep/" + v.binding + ".out.valid");
            vi != h.bindings.end()) {
          const auto st_uv =
              walk_all_multi({vi->second.index}, true, [&](std::size_t id, unsigned depth) {
                return depth > 0 && ir.values[id].op == Op::State && !allow_comp(v.component, id);
              });
          for (std::size_t idx = 0; idx < edges_in.size(); ++idx)
            if (!ok[idx] && std::get<2>(edges_in[idx]) == DependencyRule::SourceUnit &&
                g.nodes[std::get<0>(edges_in[idx])].kind == "source.pool" &&
                any_marked(get_stalls(g.nodes[std::get<0>(edges_in[idx])]), st_uv))
              ok[idx] = true;
        }
      }
      if (need_c5) {
        const auto sname = v.component.substr(7);
        const auto hi = h.bindings.find("source/" + sname + "/request.hold");
        const auto ii = h.bindings.find("dep/" + v.binding + ".in.ready");
        if (hi != h.bindings.end() && ii != h.bindings.end()) {
          const auto st_in = walk_ready(ii->second.index, false, [&](std::size_t id, unsigned d) {
            return d > 0 && forward_barriers.contains(id);
          });
          if (mark[hi->second.index] == st_in) {
            const auto hnext = ir.states[ir.values[hi->second.index].state.index].next.index;
            const auto st_hn = walk_ready(hnext, true, [&](std::size_t id, unsigned d) {
              return d > 0 && forward_barriers.contains(id);
            });
            for (std::size_t idx = 0; idx < edges_in.size(); ++idx)
              if (!ok[idx] && std::get<2>(edges_in[idx]) == DependencyRule::SourceUnit &&
                  any_marked(get_stalls(g.nodes[std::get<0>(edges_in[idx])]), st_hn))
                ok[idx] = true;
          }
        }
      }
    }

    std::optional<std::uint32_t> st_tr_cache, st_lg_cache;
    for (std::size_t idx = 0; idx < edges_in.size(); ++idx) {
      if (ok[idx])
        continue;
      const auto uid = std::get<0>(edges_in[idx]);
      const auto rule = std::get<2>(edges_in[idx]);
      const auto &u = g.nodes[uid];
      if (rule == DependencyRule::QueueOrder && u.kind == "target.head" &&
          v.kind == "target.head" && u.component == v.component) {
        const auto tname = u.component.substr(7);
        ok[idx] = h.bindings.contains("burst_service/" + tname + "/r.slot1.valid") &&
                  h.bindings.contains("dep/" + u.binding + ".ready");
      } else if (rule == DependencyRule::Environment && u.kind == "env.target_response") {
        const auto ename = u.key.substr(0, u.key.find('/'));
        std::vector<std::size_t> eports;
        for (const auto &[pname, pid] : input_ports)
          if (pname.starts_with("nl_t_" + ename + "_") &&
              (pname.ends_with("valid") || pname.ends_with("ready") || pname.ends_with("ack_i") ||
               pname.ends_with("err_i")))
            eports.push_back(pid);
        if (eports.empty()) {
          ok[idx] = !v_roots.empty();
        } else {
          if (!st_tr_cache) {
            std::vector<std::size_t> vs;
            if (const auto it = h.bindings.find("dep/" + v.binding + ".valid");
                it != h.bindings.end())
              vs.push_back(it->second.index);
            st_tr_cache = walk_all_multi(vs.empty() ? v_roots : vs, true,
                                         [&](std::size_t, unsigned) { return false; });
          }
          ok[idx] = any_marked(eports, *st_tr_cache);
        }
      } else if (rule == DependencyRule::Occupancy && u.kind == "occupancy.crossing" &&
                 v.kind == "target.head") {
        if (!st_tr_cache) {
          std::vector<std::size_t> vs;
          if (const auto it = h.bindings.find("dep/" + v.binding + ".valid");
              it != h.bindings.end())
            vs.push_back(it->second.index);
          st_tr_cache = walk_all_multi(vs.empty() ? v_roots : vs, true,
                                       [&](std::size_t, unsigned) { return false; });
        }
        if (const auto it = h.bindings.find(u.binding + "/output.valid"); it != h.bindings.end())
          ok[idx] = mark[it->second.index] == *st_tr_cache;
      } else if (rule == DependencyRule::Occupancy &&
                 (v.kind == "logger.slot" || v.kind == "logger.assembly" ||
                  v.kind == "observe.head" || u.kind == "logger.slot" ||
                  u.kind == "logger.assembly")) {
        if (!st_lg_cache)
          st_lg_cache = walk_all_multi(v_roots, true, [&](std::size_t, unsigned) { return false; });
        ok[idx] = any_marked(get_stalls(u), *st_lg_cache);
      }
    }

    for (std::size_t idx = 0; idx < edges_in.size(); ++idx) {
      const auto &[uid, vid_cur, rule] = edges_in[idx];
      const auto &u = g.nodes[uid];
      const auto &vn = g.nodes[vid_cur];
      const std::string rname(dependency_rule(rule).id);
      if (ok[idx]) {
        ++res.rev_ok[rname];
      } else {
        ++res.rev_miss[rname];
        res.mismatches.push_back("REV " + rname + ": " + u.kind + " (" + u.key + ") -> " + vn.kind +
                                 " (" + vn.key + ") has no netlist witness");
      }
    }
  }
  return res;
}
} // namespace

namespace {
// The definitions of one directory, by file name.
std::vector<std::pair<std::string, std::string>> definitions_in(const std::filesystem::path &dir) {
  std::vector<std::pair<std::string, std::string>> out;
  for (const auto &entry : std::filesystem::directory_iterator(dir))
    if (entry.path().extension() == ".yaml")
      out.emplace_back(entry.path().filename().string(), read_text(entry.path()));
  std::ranges::sort(out);
  return out;
}
// Every shape of tests/run_liveness_formal.py, as its --write-shapes option writes them. The
// test liveness_shapes is the fixture that fills the directory.
std::vector<std::pair<std::string, std::string>> exported_liveness_shapes() {
  const char *dir = std::getenv("NOCLOOM_LIVENESS_SHAPES");
  INFO("NOCLOOM_LIVENESS_SHAPES names the directory of the test liveness_shapes");
  REQUIRE(dir != nullptr);
  auto shapes = definitions_in(dir);
  REQUIRE(shapes.size() >= 14);
  for (const char *needed :
       {"L2s_read_write.yaml", "L7s_single_answer.yaml", "L10_joined_write.yaml"})
    REQUIRE(std::ranges::count(shapes, needed, [](const auto &s) { return s.first; }) == 1);
  return shapes;
}
// A definition with separate read and write paths in the whole network, where the generator
// takes it: some definitions have a part that separate paths do not allow.
std::optional<NetworkPlan> separate_variant(const std::string &text) {
  const auto parsed = config::parse(text + "\nread_write: separate\n", "shape");
  if (!parsed)
    return std::nullopt;
  auto plan = build_network_plan(parsed.value().definition);
  if (!plan)
    return std::nullopt;
  try {
    if (!lower_axi4_exchange_composition(plan.value()))
      return std::nullopt;
  } catch (const std::exception &) {
    return std::nullopt;
  }
  return std::move(plan).value();
}
struct QueueOrderWitness {
  std::size_t waits = 0;
  std::vector<std::string> missing;
};
// M4 with grants held across reads: a held response grant waits for the next word of its target,
// which stands behind that target's front word. The netlist form: the release of the grant reads
// the candidate of that target's input, and the candidate reads the target's one head with no
// register between, whatever the destination of the word in it.
QueueOrderWitness queue_order_witness(const ExchangeHardware &h, const DependencyGraph &g) {
  QueueOrderWitness out;
  std::vector<std::vector<const DependencyEdge *>> from(g.nodes.size());
  for (const auto &e : g.edges)
    from[e.from].push_back(&e);
  const auto value = [&](const std::string &key) -> std::optional<std::size_t> {
    const auto it = h.bindings.find(key);
    return it == h.bindings.end() ? std::nullopt : std::optional{it->second.index};
  };
  for (std::uint32_t head = 0; head < g.nodes.size(); ++head) {
    if (g.nodes[head].kind != "target.head")
      continue;
    std::set<std::uint32_t> behind, grants;
    std::vector<std::uint32_t> todo;
    for (const auto *e : from[head])
      if (e->rule == DependencyRule::QueueOrder && behind.insert(e->to).second)
        todo.push_back(e->to);
    while (!todo.empty()) {
      const auto at = todo.back();
      todo.pop_back();
      for (const auto *e : from[at])
        if (e->rule == DependencyRule::QueueOrder && g.nodes[e->to].kind == "target.behind") {
          if (behind.insert(e->to).second)
            todo.push_back(e->to);
        } else if (e->rule == DependencyRule::Continuation) {
          grants.insert(e->to);
        }
    }
    const auto offered = value("dep/" + g.nodes[head].binding + ".valid");
    for (const auto grant : grants) {
      const auto &v = g.nodes[grant];
      ++out.waits;
      const auto output =
          v.kind == "grant.held" ? v.binding : v.binding.substr(0, v.binding.rfind(".hop/"));
      const auto candidate = value(output + ".hop/" + grant_input(v.key) + ".valid");
      const auto held = value(output + ".held");
      bool seen = offered && candidate && fan_in(h.ir, {*candidate}, false)[*offered];
      if (seen && v.kind == "grant.held")
        seen = held && h.ir.values[*held].op == Op::State &&
               fan_in(h.ir, {h.ir.states[h.ir.values[*held].state.index].next.index},
                      false)[*candidate];
      if (!seen)
        out.missing.push_back(g.nodes[head].key + " -> " + v.key);
    }
  }
  return out;
}
} // namespace

TEST_CASE("Private AXI read guards do not read write response state", "[dependency]") {
  auto yaml = shape_text(Ends{64, 2, 1, 2});
  for (const bool split : {false, true}) {
    INFO(split);
    if (split)
      yaml.insert(1, "read_write: separate, ");
    const auto plan = plan_of(yaml);
    const auto source = lower_axi4_initiator(initiator_profile(plan, 0));
    const auto target = lower_axi4_outlet(axi4_outlet_profile(plan, 0));
    REQUIRE(source);
    REQUIRE(target);
    const auto &src = source.value();
    const auto ready = std::ranges::find_if(src.ir.drivers, [&](const Driver &d) {
      return src.ir.ports[d.port.index].name == "nl_rrsp_ready";
    });
    REQUIRE(ready != src.ir.drivers.end());
    const auto verify = [](const NodeHardware &h, ValueId guard, std::string_view pin) {
      CHECK(independent_guard(h, guard, "w.", "wrsp", pin));
      auto coupled = h;
      const auto other = std::ranges::find_if(h.ir.values, [&](const Value &v) {
        return v.op == Op::Input && h.ir.ports[v.input_port.index].endpoint == "axi" &&
               h.ir.ports[v.input_port.index].signal == pin;
      });
      REQUIRE(other != h.ir.values.end());
      const ValueId opposite{static_cast<std::size_t>(other - h.ir.values.begin())};
      const ValueId changed{coupled.ir.values.size()};
      coupled.ir.values.push_back({.width = 1, .op = Op::BitAnd, .operands = {guard, opposite}});
      CHECK_FALSE(independent_guard(coupled, changed, "w.", "wrsp", pin));
    };
    verify(src, ready->value, "bready");
    const auto &dst = target.value();
    const auto target_ready = std::ranges::find_if(dst.ir.drivers, [&](const Driver &d) {
      const auto &port = dst.ir.ports[d.port.index];
      return port.endpoint == "axi" && port.signal == "rready";
    });
    REQUIRE(target_ready != dst.ir.drivers.end());
    verify(dst, target_ready->value, "bvalid");
  }
}

TEST_CASE("Hardware wait graph matches lowered netlist cones in both directions",
          "[.dependency-hw-cone]") {
  HardwareConeSummary total;
  const auto check_one = [&](const std::string &label, const NetworkPlan &plan) {
    INFO(label);
    const auto hardware = lower_axi4_exchange_composition(plan);
    REQUIRE(hardware);
    const auto r = hardware_cone_check(hardware.value(), plan.dependency);
    total.hw_nodes += r.hw_nodes;
    total.f1_checked += r.f1_checked;
    total.f2_hits += r.f2_hits;
    total.f3_hits += r.f3_hits;
    total.turn_checked += r.turn_checked;
    for (const auto &[k, c] : r.rev_ok)
      total.rev_ok[k] += c;
    for (const auto &[k, c] : r.rev_miss)
      total.rev_miss[k] += c;
    for (const auto &[k, c] : r.exempt)
      total.exempt[k] += c;
    for (const auto &m : r.mismatches)
      UNSCOPED_INFO(m);
    CHECK(r.mismatches.empty());
  };

  // Each example as written and, where planning takes it, with separate read and write paths.
  std::size_t separate_examples = 0;
  for (const auto &file : example_files())
    if (!file.filename().string().starts_with("scale_")) {
      const auto text = read_text(file);
      check_one(file.filename().string(), plan_of(text));
      if (const auto plan = separate_variant(text)) {
        check_one(file.filename().string() + " with separate paths", *plan);
        ++separate_examples;
      }
    }
  CHECK(separate_examples >= 12);
  for (const auto &shape : model_shapes())
    check_one("model_shape", plan_of(shape));
  for (const auto &[name, text] : exported_liveness_shapes())
    check_one(name, plan_of(text));
  // Shapes no example has: protocols, separate paths with joins, widths and stages, mixed links.
  const auto shapes =
      definitions_in(std::filesystem::path(NOCLOOM_SOURCE_DIR) / "tests/data/dependency_cone");
  REQUIRE(shapes.size() == 22);
  for (const auto &[name, text] : shapes)
    check_one(name, plan_of(text));

  // Extra shapes exercising endpoint pipes, upsize merges, stored words, separate paths with
  // joins, mixed separate pipelined links, and error loggers.
  check_one("endpoint_pipes_all",
            plan_of("{schema_version: 10, name: ep_all, address_width: 32, clock_gating: false,"
                    " reset_ports: [{name: reset_n}], test_ports: [{name: test}],"
                    " clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n,"
                    " test_port: test}], initiators: [{name: s0, clock_domain: main,"
                    " protocol: axi4, data_width: 32, id_width: 2, len_width: 4,"
                    " max_outstanding: 2, pipes: {issue: true, response: {slice: full}}}],"
                    " targets: [{name: t0, clock_domain: main, protocol: axi4, data_width: 32,"
                    " attributes: amba, id_width: 4, len_width: 4, max_outstanding: 2,"
                    " pipes: {arrival: {slice: full}, dispatch: true, request: {slice: full},"
                    " response: {slice: full}}, mappings: [{base: '0x0', size: '0x1000'}]}],"
                    " connectivity: all, output: {backend: verilog, language: verilog_2001}}"));
  // A single-slot source can answer misses locally or send them to the target.
  // Vary the target capacity independently of the position of the admission gate.
  struct AdmissionCase {
    std::string_view protocol = "axi4";
    unsigned slots = 2;
    bool fallback = true, arrival = true, dispatch = true, ports = true, split = false;
  };
  const auto check_admission = [&](const AdmissionCase &config) {
    const auto &[protocol, slots, fallback, arrival, dispatch, ports, split] = config;
    CAPTURE(protocol, slots, fallback, arrival, dispatch, ports, split);
    std::ostringstream y;
    y << "{schema_version: 10, name: admission, address_width: 32, clock_gating: false, "
         "reset_ports: [{name: reset_n}], test_ports: [{name: test}], "
         "clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, "
         "test_port: test}], initiators: [{name: s0, clock_domain: main, protocol: axi4, "
         "data_width: 32, id_width: 2, len_width: 4, max_outstanding: 1"
      << (fallback ? ", default_target: t0" : "")
      << "}], targets: [{name: t0, clock_domain: main, protocol: " << protocol
      << ", data_width: 32, "
         "attributes: amba, id_width: 4, len_width: 4, max_outstanding: "
      << slots << (split ? ", capacity_split: {reads: 1, writes: 1}" : "")
      << ", pipes: {dispatch: " << (dispatch ? "true" : "false")
      << (arrival ? ", arrival: {slice: full}" : "")
      << (ports ? ", request: {slice: full}, response: {slice: full}" : "")
      << "}, mappings: [{base: '0x0', size: '0x1000'}]}], connectivity: all, "
         "output: {backend: verilog, language: verilog_2001}}";
    const auto plan = plan_of(y.str());
    REQUIRE(default_target(plan, "s0").has_value() == fallback);
    check_one("target_admission", plan);
    const auto &g = plan.dependency;
    const std::string_view expected = !dispatch ? "t0"
                                      : arrival ? "target/t0/pipe/arrival"
                                                : "t0/dispatch";
    const auto waits_at = [&](std::string_view key) {
      return std::ranges::any_of(g.edges, [&](const DependencyEdge &e) {
        return e.rule == DependencyRule::PoolWait && g.nodes[e.from].kind == "target.head" &&
               g.nodes[e.to].key == key;
      });
    };
    CHECK(waits_at(expected));
    if (dispatch)
      CHECK(waits_at("t0") == (slots == 32 || split));
  };
  for (const auto slots : {1U, 2U, 32U})
    for (const bool fallback : {false, true})
      for (const bool arrival : {false, true})
        for (const bool dispatch : {false, true})
          for (const bool ports : {false, true})
            check_admission({.slots = slots,
                             .fallback = fallback,
                             .arrival = arrival,
                             .dispatch = dispatch,
                             .ports = ports});
  check_admission({.split = true});
  for (const auto protocol : {"axi3", "axi5", "ace5_lite"}) {
    check_admission({.protocol = protocol, .arrival = false, .ports = false});
    check_admission({.protocol = protocol});
  }
  check_one(
      "dispatch_atomic_engine",
      plan_of("{schema_version: 10, name: atomic_dispatch, address_width: 32, "
              "reset_ports: [{name: reset_n}], test_ports: [{name: test}], "
              "clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, "
              "test_port: test}], initiators: [{name: s0, clock_domain: main, protocol: axi5, "
              "data_width: 64, id_width: 4, len_width: 8, max_outstanding: 4, "
              "axi5: {atomic: true}}], targets: [{name: t0, clock_domain: main, protocol: axi4, "
              "data_width: 64, len_width: 8, attributes: amba, max_outstanding: 4, "
              "atomic: network, pipes: {dispatch: true}, "
              "mappings: [{base: '0x0', size: '0x10000'}]}], connectivity: all, "
              "output: {backend: verilog, language: verilog_2001}}"));
  check_one("separate_lite_join",
            plan_of("{schema_version: 10, name: sep_join, address_width: 32, clock_gating: false,"
                    " read_write: separate, reset_ports: [{name: reset_n}],"
                    " test_ports: [{name: test}], clock_domains: [{name: main,"
                    " clock_port: clk_main, reset_port: reset_n, test_port: test}],"
                    " initiators: [{name: s0, clock_domain: main, protocol: axi4, data_width: 32,"
                    " id_width: 1, len_width: 4, max_outstanding: 2}, {name: s1,"
                    " clock_domain: main, protocol: axi4, data_width: 32, id_width: 1,"
                    " len_width: 4, max_outstanding: 2}], targets: [{name: t0,"
                    " clock_domain: main, protocol: axi4, data_width: 32, attributes: amba,"
                    " id_width: 4, len_width: 4, max_outstanding: 2,"
                    " mappings: [{base: '0x0', size: '0x1000'}]}, {name: t1, clock_domain: main,"
                    " protocol: axi4_lite, data_width: 32, attributes: amba, max_outstanding: 2,"
                    " mappings: [{base: '0x1000', size: '0x1000'}]}], connectivity: all,"
                    " output: {backend: verilog, language: verilog_2001}}"));
  check_one("mixed_separate_pipe",
            plan_of("{schema_version: 10, name: mix_pipe, address_width: 32, clock_gating: false,"
                    " arbitration: {policy: round_robin}, reset_ports: [{name: reset_n}],"
                    " test_ports: [{name: test}], clock_domains: [{name: main,"
                    " clock_port: clk_main, reset_port: reset_n, test_port: test}],"
                    " initiators: [{name: s0, clock_domain: main, protocol: axi4, data_width: 32,"
                    " id_width: 1, len_width: 4, max_outstanding: 2}, {name: s1,"
                    " clock_domain: main, protocol: axi4, data_width: 32, id_width: 1,"
                    " len_width: 4, max_outstanding: 2}], targets: [{name: t0,"
                    " clock_domain: main, protocol: axi4, data_width: 32, attributes: amba,"
                    " id_width: 4, len_width: 4, max_outstanding: 2,"
                    " mappings: [{base: '0x0', size: '0x1000'}]}], connectivity: all,"
                    " topology: {request: {nodes: [{name: qa}, {name: qb}],"
                    " links: [{from: qa, to: qb, read_write: separate, pipeline: {slice: full}}],"
                    " entries: [{endpoint: s0, node: qa}, {endpoint: s1, node: qa}],"
                    " exits: [{endpoint: t0, node: qb}]}, response: mirror},"
                    " output: {backend: verilog, language: verilog_2001}}"));

  check_one("merged_reads_stored_word",
            plan_of("{schema_version: 10, name: merged_reads, address_width: 32,"
                    " clock_gating: false, arbitration: {policy: round_robin},"
                    " reset_ports: [{name: reset_n}], test_ports: [{name: test}],"
                    " clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n,"
                    " test_port: test}], initiators: [{name: s0, clock_domain: main,"
                    " protocol: axi4, data_width: 32, id_width: 1, len_width: 4,"
                    " max_outstanding: 2}, {name: s1, clock_domain: main, protocol: axi4,"
                    " data_width: 32, id_width: 1, len_width: 4, max_outstanding: 2}],"
                    " targets: [{name: t0, clock_domain: main, protocol: axi4, data_width: 64,"
                    " attributes: amba, id_width: 4, len_width: 4, max_outstanding: 2,"
                    " mappings: [{base: '0x0', size: '0x1000'}]}], connectivity: all,"
                    " output: {backend: verilog, language: verilog_2001}}"));

  // M4 stands only in a graph with grants held across reads: one hop and several hops.
  for (const auto &ends : {single_id, Ends{64, 4, 0, 4, false, true}}) {
    const auto held_plan = plan_of(ends);
    const auto hardware = lower_axi4_exchange_composition(held_plan);
    REQUIRE(hardware);
    DependencyGraph held_graph;
    checked(held_plan, held(held_plan), &held_graph);
    const auto witness = queue_order_witness(hardware.value(), held_graph);
    for (const auto &m : witness.missing)
      INFO("M4 without a netlist witness: " << m);
    CHECK(witness.waits > 0);
    CHECK(witness.missing.empty());
    // The head of the other target is no witness: its word never enters this grant's input.
    auto crossed = held_graph;
    for (auto &n : crossed.nodes)
      if (n.kind == "target.head")
        n.binding = n.binding == "burst_service/t0/head" ? "burst_service/t1/head"
                                                         : "burst_service/t0/head";
    CHECK(queue_order_witness(hardware.value(), crossed).missing.size() == witness.waits);
  }

  CHECK(total.f1_checked > 0);
  CHECK(total.f2_hits > 1000);
  CHECK(total.f3_hits > 500);
  CHECK(total.turn_checked > 0);
  for (const auto name : cone_exemptions) {
    INFO("exemption: " << name);
    CHECK(total.exempt[std::string(name)] > 0);
  }
  CHECK(total.exempt.size() == cone_exemptions.size());
  for (const char *rule_id :
       {"M1", "M2", "M3", "M6", "M7", "M8", "M11", "M14", "M15", "M16", "M17", "M18"}) {
    INFO("rule: " << rule_id);
    CHECK(total.rev_ok[rule_id] > 0);
    CHECK(total.rev_miss[rule_id] == 0);
  }
}

TEST_CASE("Hardware netlist cone check covers the matrix and scale networks",
          "[.dependency-hw-cone-matrix]") {
  const auto check_file = [](const std::filesystem::path &file) {
    INFO(file.filename().string());
    const auto plan = plan_of(read_text(file));
    const auto hardware = lower_axi4_exchange_composition(plan);
    REQUIRE(hardware);
    const auto r = hardware_cone_check(hardware.value(), plan.dependency);
    for (const auto &m : r.mismatches)
      INFO(m);
    CHECK(r.mismatches.empty());
  };
  const auto matrix_dir =
      std::filesystem::path(NOCLOOM_SOURCE_DIR) / "tests/data/dependency_matrix";
  std::vector<std::filesystem::path> matrix_files;
  for (const auto &entry : std::filesystem::directory_iterator(matrix_dir))
    if (entry.path().extension() == ".yaml")
      matrix_files.push_back(entry.path());
  std::ranges::sort(matrix_files);
  REQUIRE(matrix_files.size() == 10);
  for (const auto &file : matrix_files)
    check_file(file);
  for (const auto &file : example_files())
    if (file.filename().string().starts_with("scale_"))
      check_file(file);
}

TEST_CASE("Dropped edges, wrong bindings and reversed pipes fail the hardware cone check",
          "[dependency]") {
  // 1. Drop M3 continuation edges (marker.control and join.held).
  {
    const auto plan = plan_of(
        read_text(std::filesystem::path(NOCLOOM_SOURCE_DIR) / "examples/axi4_qos_profiles.yaml"));
    const auto hw = lower_axi4_exchange_composition(plan);
    REQUIRE(hw);
    REQUIRE(hardware_cone_check(hw.value(), plan.dependency).mismatches.empty());
    auto dropped = plan.dependency;
    const auto n = std::erase_if(dropped.edges, [](const DependencyEdge &e) {
      return e.rule == DependencyRule::Continuation;
    });
    REQUIRE(n > 0);
    CHECK_FALSE(hardware_cone_check(hw.value(), dropped).mismatches.empty());
  }

  // 2. Drop M15 crossing occupancy edges on a clocked network.
  {
    const auto plan = plan_of(
        read_text(std::filesystem::path(NOCLOOM_SOURCE_DIR) / "examples/axi4_graph_clocked.yaml"));
    const auto hw = lower_axi4_exchange_composition(plan);
    REQUIRE(hw);
    REQUIRE(hardware_cone_check(hw.value(), plan.dependency).mismatches.empty());
    auto dropped = plan.dependency;
    const auto n = std::erase_if(dropped.edges, [&](const DependencyEdge &e) {
      return e.rule == DependencyRule::Occupancy &&
             (dropped.nodes[e.from].kind == "occupancy.crossing" ||
              dropped.nodes[e.to].kind == "occupancy.crossing");
    });
    REQUIRE(n > 0);
    CHECK_FALSE(hardware_cone_check(hw.value(), dropped).mismatches.empty());
  }

  // 3. Drop M6 pool wait edges.
  {
    const auto plan = plan_of(Ends{32, 2, 2, 2});
    const auto hw = lower_axi4_exchange_composition(plan);
    REQUIRE(hw);
    REQUIRE(hardware_cone_check(hw.value(), plan.dependency).mismatches.empty());
    auto dropped = plan.dependency;
    const auto n = std::erase_if(
        dropped.edges, [](const DependencyEdge &e) { return e.rule == DependencyRule::PoolWait; });
    REQUIRE(n > 0);
    CHECK_FALSE(hardware_cone_check(hw.value(), dropped).mismatches.empty());

    // 4. Point a hardware node binding at the wrong value.
    auto bad_bind = plan.dependency;
    const auto target_node =
        std::ranges::find(bad_bind.nodes, "target.pool", &DependencyNode::kind);
    REQUIRE(target_node != bad_bind.nodes.end());
    target_node->binding = "burst_service/no_such/pool";
    CHECK_FALSE(hardware_cone_check(hw.value(), bad_bind).mismatches.empty());
  }

  // 5. Reversed M15 endpoint pipe edge (source.merge -> source/s0/pipe/r) caught by reverse check.
  {
    const auto plan = plan_of(
        "{schema_version: 10, name: rev_pipe, address_width: 32, clock_gating: false,"
        " reset_ports: [{name: reset_n}], test_ports: [{name: test}],"
        " clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n,"
        " test_port: test}], initiators: [{name: s0, clock_domain: main, protocol: axi4,"
        " data_width: 32, id_width: 2, len_width: 4, max_outstanding: 2,"
        " pipes: {response: {slice: full}}}], targets: [{name: t0, clock_domain: main,"
        " protocol: axi4, data_width: 32, attributes: amba, id_width: 4, len_width: 4,"
        " max_outstanding: 2, mappings: [{base: '0x0', size: '0x1000'}]}], connectivity: all,"
        " output: {backend: verilog, language: verilog_2001}}");
    const auto hw = lower_axi4_exchange_composition(plan);
    REQUIRE(hw);
    REQUIRE(hardware_cone_check(hw.value(), plan.dependency).mismatches.empty());
    auto forged = plan.dependency;
    const auto find_id = [&](std::string_view kind, std::string_view key) {
      const auto it = std::ranges::find_if(
          forged.nodes, [&](const DependencyNode &n) { return n.kind == kind && n.key == key; });
      REQUIRE(it != forged.nodes.end());
      return static_cast<std::uint32_t>(it - forged.nodes.begin());
    };
    forged.edges.push_back({find_id("source.merge", "s0"),
                            find_id("occupancy.endpoint_pipe", "source/s0/pipe/r"),
                            DependencyRule::Occupancy, 0});
    CHECK_FALSE(hardware_cone_check(hw.value(), forged).mismatches.empty());
  }

  // 6. Drop Class 4 merge.single -> target.pool edge.
  {
    const auto plan = plan_of(
        "{schema_version: 10, name: mut_merge, address_width: 32, clock_gating: false,"
        " reset_ports: [{name: reset_n}], test_ports: [{name: test}],"
        " clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n,"
        " test_port: test}], initiators: [{name: s0, clock_domain: main, protocol: axi4,"
        " data_width: 32, id_width: 2, len_width: 4, max_outstanding: 2}], targets: [{name: t0,"
        " clock_domain: main, protocol: axi4, data_width: 64, attributes: amba, id_width: 4,"
        " len_width: 4, max_outstanding: 2, mappings: [{base: '0x0', size: '0x1000'}]}],"
        " connectivity: all, output: {backend: verilog, language: verilog_2001}}");
    const auto hw = lower_axi4_exchange_composition(plan);
    REQUIRE(hw);
    REQUIRE(hardware_cone_check(hw.value(), plan.dependency).mismatches.empty());
    auto dropped = plan.dependency;
    const auto n = std::erase_if(dropped.edges, [&](const DependencyEdge &e) {
      return e.rule == DependencyRule::Occupancy && dropped.nodes[e.from].kind == "merge.single" &&
             dropped.nodes[e.to].kind == "target.pool";
    });
    REQUIRE(n > 0);
    CHECK_FALSE(hardware_cone_check(hw.value(), dropped).mismatches.empty());
  }

  // 7. Drop Class 5 owner-downstream SourceUnit edges and M3 join continuation on separate paths.
  {
    const auto plan =
        plan_of("{schema_version: 10, name: mut_sep, address_width: 32, clock_gating: false,"
                " read_write: separate, reset_ports: [{name: reset_n}], test_ports: [{name: test}],"
                " clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n,"
                " test_port: test}], initiators: [{name: s0, clock_domain: main, protocol: axi4,"
                " data_width: 32, id_width: 1, len_width: 4, max_outstanding: 2}, {name: s1,"
                " clock_domain: main, protocol: axi4, data_width: 32, id_width: 1, len_width: 4,"
                " max_outstanding: 2}], targets: [{name: t0, clock_domain: main, protocol: axi4,"
                " data_width: 32, attributes: amba, id_width: 4, len_width: 4, max_outstanding: 2,"
                " mappings: [{base: '0x0', size: '0x1000'}]}, {name: t1, clock_domain: main,"
                " protocol: axi4_lite, data_width: 32, attributes: amba, max_outstanding: 2,"
                " mappings: [{base: '0x1000', size: '0x1000'}]}], connectivity: all,"
                " output: {backend: verilog, language: verilog_2001}}");
    const auto hw = lower_axi4_exchange_composition(plan);
    REQUIRE(hw);
    REQUIRE(hardware_cone_check(hw.value(), plan.dependency).mismatches.empty());
    auto dropped_c5 = plan.dependency;
    const auto n_c5 = std::erase_if(dropped_c5.edges, [&](const DependencyEdge &e) {
      return e.rule == DependencyRule::SourceUnit &&
             dropped_c5.nodes[e.to].kind == "source.entry" &&
             dropped_c5.nodes[e.from].kind != "source.pool" &&
             dropped_c5.nodes[e.from].kind != "source.id_table";
    });
    REQUIRE(n_c5 > 0);
    CHECK_FALSE(hardware_cone_check(hw.value(), dropped_c5).mismatches.empty());
    auto dropped_m3 = plan.dependency;
    const auto n_m3 = std::erase_if(dropped_m3.edges, [](const DependencyEdge &e) {
      return e.rule == DependencyRule::Continuation;
    });
    REQUIRE(n_m3 > 0);
    CHECK_FALSE(hardware_cone_check(hw.value(), dropped_m3).mismatches.empty());
  }

  const auto cone_dir = std::filesystem::path(NOCLOOM_SOURCE_DIR) / "tests/data/dependency_cone";
  const auto reports = [](const HardwareConeSummary &r, std::string_view start) {
    return std::ranges::any_of(r.mismatches,
                               [&](const std::string &m) { return m.starts_with(start); });
  };
  {
    const auto plan = plan_of(read_text(cone_dir / "separate_upsize_contexts.yaml"));
    const auto hw = lower_axi4_exchange_composition(plan);
    REQUIRE(hw);
    REQUIRE_FALSE(plan.dependency.model.present);
    REQUIRE(hardware_cone_check(hw.value(), plan.dependency).mismatches.empty());
    const std::array rules{DependencyRule::Contention, DependencyRule::Downstream,
                           DependencyRule::PoolWait, DependencyRule::StoredRequest,
                           DependencyRule::StoredWord};
    auto stripped = plan.dependency;
    REQUIRE(std::erase_if(stripped.edges, [&](const auto &e) {
              return std::ranges::find(rules, e.rule) != rules.end();
            }) > 0);
    CHECK(check_dependency_graph(stripped).findings.empty());
    CHECK_FALSE(hardware_cone_check(hw.value(), stripped).mismatches.empty());
    for (const auto rule : rules) {
      // This shape's M14 and M15 path from a head through the merge also covers its M6 wait.
      if (rule == DependencyRule::PoolWait)
        continue;
      INFO(dependency_rule(rule).id);
      auto dropped = plan.dependency;
      REQUIRE(std::erase_if(dropped.edges, [&](const auto &e) { return e.rule == rule; }) > 0);
      CHECK(check_dependency_graph(dropped).findings.empty());
      CHECK_FALSE(hardware_cone_check(hw.value(), dropped).mismatches.empty());
    }
    auto split = plan.dependency;
    const auto stored = std::ranges::find_if(split.nodes, [](const auto &n) {
      return n.kind == "merge.stored" && n.key == "t0/s0/read";
    });
    REQUIRE(stored != split.nodes.end());
    const auto original = static_cast<std::uint32_t>(stored - split.nodes.begin());
    auto duplicate = *stored;
    duplicate.key = "t0/s0";
    const auto lost = static_cast<std::uint32_t>(split.nodes.size());
    split.nodes.push_back(duplicate);
    for (auto &edge : split.edges)
      if (edge.to == original)
        edge.to = lost;
    std::ranges::sort(split.edges, {},
                      [](const auto &edge) { return std::tie(edge.from, edge.to, edge.rule); });
    CHECK(reports(hardware_cone_check(hw.value(), split), "STORED:"));
  }
  // 8. The unit turn on every word of a direction, not only on a word that takes a unit: the
  // stop of the write direction loses its unit-taking term in the lowered hardware.
  {
    const auto plan = plan_of(read_text(cone_dir / "separate_joined_targets.yaml"));
    const auto hw = lower_axi4_exchange_composition(plan);
    REQUIRE(hw);
    const auto clean = hardware_cone_check(hw.value(), plan.dependency);
    REQUIRE(clean.mismatches.empty());
    REQUIRE(clean.turn_checked == 4);
    auto forged = hw.value();
    const auto takes = forged.bindings.at("dep/source/s0/request/write.takes").index;
    std::size_t stops = 0;
    for (auto &v : forged.ir.values)
      for (unsigned k = 0; v.op == Op::BitAnd && k < 2; ++k)
        if (v.operands[k].index == takes &&
            forged.ir.values[v.operands[1 - k].index].op == Op::BitNot) {
          v.operands[k] = v.operands[1 - k];
          ++stops;
          break;
        }
    REQUIRE(stops == 1);
    CHECK(reports(hardware_cone_check(forged, plan.dependency), "TURN:"));

    // 9. The bindings of the write and the read word at a target's join exchanged, then two
    // response grants on different outputs that share the same target inputs exchanged.
    auto crossed = plan.dependency;
    std::vector<DependencyNode *> words;
    for (auto &n : crossed.nodes)
      if (n.kind == "target.join" && n.key.starts_with("t0/"))
        words.push_back(&n);
    REQUIRE(words.size() == 2);
    std::swap(words[0]->binding, words[1]->binding);
    CHECK(reports(hardware_cone_check(hw.value(), crossed), "BIND target.join"));

    auto peer_grants = plan.dependency;
    const auto grant_at_key = [&](std::string_view suffix) {
      const auto it = std::ranges::find_if(peer_grants.nodes, [&](const DependencyNode &n) {
        return n.kind == "grant.held" && n.key.ends_with(suffix);
      });
      REQUIRE(it != peer_grants.nodes.end());
      return it;
    };
    std::swap(grant_at_key(">s0/endpoint/t2")->binding, grant_at_key(">s1/endpoint/t0")->binding);
    CHECK(reports(hardware_cone_check(hw.value(), peer_grants), "BIND duplicate grant"));
  }

  // 10. The bindings of a request grant and a response grant exchanged, then of two adapters of
  // one link.
  {
    const auto plan = plan_of(
        read_text(std::filesystem::path(NOCLOOM_SOURCE_DIR) / "examples/axi4_graph_stages.yaml"));
    const auto hw = lower_axi4_exchange_composition(plan);
    REQUIRE(hw);
    const auto first = [](DependencyGraph &g, std::string_view kind, std::string_view start) {
      const auto it = std::ranges::find_if(g.nodes, [&](const DependencyNode &n) {
        return n.kind == kind && n.binding.starts_with(start);
      });
      REQUIRE(it != g.nodes.end());
      return it;
    };
    auto grants = plan.dependency;
    std::swap(first(grants, "grant.held", "graph/req/")->binding,
              first(grants, "grant.held", "graph/rsp/")->binding);
    CHECK(reports(hardware_cone_check(hw.value(), grants), "BIND grant"));
    auto adapters = plan.dependency;
    const auto adapter = first(adapters, "occupancy.adapter", "adapter/");
    const auto next = std::ranges::find_if(adapters.nodes, [&](const DependencyNode &n) {
      return n.kind == "occupancy.adapter" && n.binding != adapter->binding;
    });
    REQUIRE(next != adapters.nodes.end());
    std::swap(adapter->binding, next->binding);
    CHECK(reports(hardware_cone_check(hw.value(), adapters), "BIND stage"));
  }

  // 11. Separate paths with an adapter on the entry link: the adapter stalls the words inside a
  // packet as it stalls a head.
  {
    const auto plan = plan_of(read_text(cone_dir / "separate_downsize.yaml"));
    const auto hw = lower_axi4_exchange_composition(plan);
    REQUIRE(hw);
    REQUIRE(hardware_cone_check(hw.value(), plan.dependency).mismatches.empty());
    auto dropped = plan.dependency;
    const auto n = std::erase_if(dropped.edges, [&](const DependencyEdge &e) {
      return e.rule == DependencyRule::Occupancy &&
             dropped.nodes[e.from].kind == "occupancy.adapter" &&
             dropped.nodes[e.to].kind == "source.fragment";
    });
    REQUIRE(n > 0);
    CHECK_FALSE(hardware_cone_check(hw.value(), dropped).mismatches.empty());
  }

  // 12. Separate paths over two hops into joined targets: the packet that holds a target's join
  // waits for its next word from the source.
  {
    const auto plan = plan_of(read_text(cone_dir / "separate_two_hops_joined.yaml"));
    const auto hw = lower_axi4_exchange_composition(plan);
    REQUIRE(hw);
    REQUIRE(hardware_cone_check(hw.value(), plan.dependency).mismatches.empty());
    auto dropped = plan.dependency;
    const auto n = std::erase_if(dropped.edges, [&](const DependencyEdge &e) {
      return e.rule == DependencyRule::Continuation &&
             dropped.nodes[e.from].kind == "source.fragment" &&
             dropped.nodes[e.to].kind == "join.held";
    });
    REQUIRE(n == 6);
    CHECK(reports(hardware_cone_check(hw.value(), dropped), "F3: join.held"));
  }
}

TEST_CASE("The unit turn on every word of a split source closes a wait at a joined target",
          "[dependency]") {
  // The shape L10_joined_write of tests/run_liveness_formal.py.
  const auto plan =
      plan_of("{schema_version: 10, name: live, address_width: 32, clock_gating: false,"
              " arbitration: {policy: round_robin}, read_write: separate,"
              " reset_ports: [{name: reset_n}], test_ports: [{name: test}],"
              " clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n,"
              " test_port: test}], initiators: [{name: s0, clock_domain: main, protocol: axi4,"
              " data_width: 32, id_width: 1, len_width: 4, max_outstanding: 2}],"
              " targets: [{name: t0, clock_domain: main, protocol: axi4_lite, data_width: 32,"
              " attributes: amba, max_outstanding: 2, mappings: [{base: '0x0', size: '0x1000'}]}],"
              " connectivity: all, output: {backend: verilog, language: verilog_2001}}");
  CHECK(plan.dependency_report.findings.empty());
  auto g = plan.dependency;
  const auto id = [&](std::string_view kind, std::string_view key) {
    const auto it = std::ranges::find_if(
        g.nodes, [&](const DependencyNode &n) { return n.kind == kind && n.key == key; });
    REQUIRE(it != g.nodes.end());
    return static_cast<std::uint32_t>(it - g.nodes.begin());
  };
  const auto read_head = id("source.entry", "s0/read"), piece = id("source.fragment", "s0/write");
  // A head waits for what the direction that owns the turn waits for. The fault of the case
  // L10_piece_turn_hang makes a word inside a write packet wait the same way.
  std::vector<DependencyEdge> turn;
  for (const auto &e : g.edges)
    if (e.to == read_head && e.rule != DependencyRule::SourceUnit &&
        e.rule != DependencyRule::Environment)
      turn.push_back({e.from, piece, DependencyRule::SourceUnit, 0});
  REQUIRE_FALSE(turn.empty());
  g.edges.insert(g.edges.end(), turn.begin(), turn.end());
  const auto report = check_dependency_graph(g);
  REQUIRE_FALSE(report.findings.empty());
  const auto in_cycle = kinds(g, report.findings.front());
  CHECK(in_cycle.contains("join.held"));
  CHECK(in_cycle.contains("target.join"));
  CHECK(in_cycle.contains("source.fragment"));
}

TEST_CASE("The graph with an exclusion's condition broken agrees with the faulted RTL",
          "[dependency]") {
  // Baseline 2-initiator, 2-target interleaving AXI4 shape (single_id: id=0, read+write, k=2).
  // Under held response grants, the true graph reports a wait cycle.
  const auto plan = plan_of(single_id);
  DependencyGraph baseline;
  const auto base_report = checked(plan, held(plan), &baseline);
  REQUIRE_FALSE(base_report.findings.empty());

  // X1: wrongly suppressing response contention M1 at both sources' final response outputs hides
  // the holding cycle even though two targets answer each source simultaneously.
  {
    auto x1_wrong = baseline;
    const auto is_rsp_final = [&](std::uint32_t id) {
      const auto &n = x1_wrong.nodes[id];
      return n.key.starts_with("rsp/") && n.key.find(">s") != std::string::npos;
    };
    const auto removed = std::erase_if(x1_wrong.edges, [&](const DependencyEdge &e) {
      return e.rule == DependencyRule::Contention && (is_rsp_final(e.from) || is_rsp_final(e.to));
    });
    REQUIRE(removed > 0);
    CHECK(check_dependency_graph(x1_wrong).findings.empty());
  }

  // X2 and X3: the graph has no wait between the two directions of a target (X2) or a source
  // (X3). The shape is L2_read_write. Each control adds a wait of one direction for the other, as
  // the cases X2_one_way and X3_one_way do at the ports. Alone such a wait closes nothing: the
  // network must add the wait the other way.
  {
    const auto rw_plan = plan_of(Ends{64, 2, 1, 2});
    CHECK(rw_plan.dependency_report.findings.empty());
    CHECK(std::ranges::any_of(rw_plan.dependency.excluded, [](const auto &x) {
      return x.rule == "X2" && x.subject == "target/t0";
    }));
    CHECK(std::ranges::any_of(rw_plan.dependency.excluded, [](const auto &x) {
      return x.rule == "X3" && x.subject == "source/s0";
    }));
    // X3: s0 takes no read word while the response of its write is still at t0. The network
    // keeps that response behind the read in the response order of s0, so the wait closes.
    auto x3_facts = dependency_facts(rw_plan);
    x3_facts.edges.push_back({{"target.head", "t0/s0"}, {"source.staging", "s0"}});
    DependencyGraph x3_graph;
    const auto x3_report = checked(rw_plan, x3_facts, &x3_graph);
    REQUIRE_FALSE(x3_report.findings.empty());
    CHECK(kinds(x3_graph, x3_report.findings.front()).contains("gather.tag"));
    // X2: t0 offers no read word to s1 while the response of a write of s0 is still there. No
    // wait of the network leads from that read back to the write: the graph stays acyclic, as
    // the RTL keeps its progress.
    auto x2_facts = dependency_facts(rw_plan);
    x2_facts.edges.push_back({{"target.head", "t0/s0"}, {"target.head", "t0/s1"}});
    CHECK(checked(rw_plan, x2_facts).findings.empty());
  }

  // X4, X5, X6: each omits interleaved target queue order (M4). Wrongly setting interleaved=false
  // on a 2-context interleaving AXI4 target drops M4 and turns the holding cycle into no_cycle.
  {
    auto x456_facts = held(plan);
    x456_facts.interleaved.assign(x456_facts.interleaved.size(), false);
    DependencyGraph x456_graph;
    const auto report = checked(plan, x456_facts, &x456_graph);
    CHECK(report.findings.empty());
    CHECK(std::ranges::any_of(x456_graph.excluded, [](const auto &x) { return x.rule == "X4"; }));
    // Actual single-outstanding AXI4 target (X5) and APB target (X6) stay acyclic under held.
    const auto one_ctx = plan_of(Ends{64, 2, 1, 1});
    CHECK(checked(one_ctx, held(one_ctx)).findings.empty());
    CHECK(std::ranges::any_of(one_ctx.dependency.excluded,
                              [](const auto &x) { return x.rule == "X5"; }));
    const auto apb_plan =
        plan_of(read_text(std::filesystem::path(NOCLOOM_SOURCE_DIR) / "examples/apb_shared.yaml"));
    CHECK(checked(apb_plan, held(apb_plan)).findings.empty());
    CHECK(std::ranges::any_of(apb_plan.dependency.excluded,
                              [](const auto &x) { return x.rule == "X6"; }));
  }

  // X7: the graph carries no clock gate, so a lost wake-up has no graph form. The file lists the
  // exclusion, and the RTL control is the case X7_broken.
  {
    const auto gated = plan_of(
        "{schema_version: 10, name: x7_gated, address_width: 32, clock_gating: true,"
        " reset_ports: [{name: reset_n}], test_ports: [{name: test}],"
        " clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: "
        "test}],"
        " initiators: [{name: s0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 1,"
        " len_width: 8, max_outstanding: 2, access: read_only}], targets: [{name: t0,"
        " clock_domain: main, protocol: axi4, data_width: 256, attributes: amba, id_width: 4,"
        " len_width: 8, max_outstanding: 2, mappings: [{base: '0x0', size: '0x1000'}]}],"
        " connectivity: all, output: {backend: verilog, language: verilog_2001}}");
    CHECK(gated.dependency_report.findings.empty());
    CHECK(std::ranges::any_of(gated.dependency.excluded, [](const auto &x) {
      return x.rule == "X7" && x.subject == "network" && x.liveness == "L4_gated_merge";
    }));
  }
}
