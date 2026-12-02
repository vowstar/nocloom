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
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <nlohmann/json.hpp>
#include <nocloom/config.hpp>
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

TEST_CASE("Every example has no cycle, ranks that rise and exclusions with a liveness shape",
          "[dependency]") {
  for (const auto &file : example_files()) {
    INFO(file.filename().string());
    const auto plan = plan_of(read_text(file));
    CHECK(plan.dependency_report.findings.empty());
    for (const auto &e : plan.dependency.edges)
      CHECK(plan.dependency.nodes[e.from].rank < plan.dependency.nodes[e.to].rank);
    for (const auto &x : plan.dependency.excluded)
      CHECK_FALSE(x.liveness.empty());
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

TEST_CASE("A report fails planning only when the rollout switch rejects", "[dependency]") {
  const auto plan = plan_of(single_id);
  DependencyGraph graph;
  const auto report = checked(plan, held(plan), &graph);
  CHECK_FALSE(dependency_rejects);
  CHECK(dependency_gate(graph, report, false));
  const auto gated = dependency_gate(graph, report, true);
  REQUIRE_FALSE(gated);
  CHECK(gated.diagnostics().front().code == "NCL_DEPENDENCY_CYCLE");
  CHECK_FALSE(gated.diagnostics().front().notes.empty());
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

TEST_CASE("Every exclusion names a liveness shape of the formal test", "[dependency]") {
  const auto shapes = read_text(std::string(NOCLOOM_SOURCE_DIR) + "/tests/run_liveness_formal.py");
  std::set<std::string> rules;
  for (const auto &file : example_files())
    for (const auto &x : plan_of(read_text(file)).dependency.excluded) {
      rules.insert(x.rule);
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
  CHECK(total.compared > 100);
  CHECK(total.released > 0);
  CHECK(total.held > 0);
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
    if (stem == "mesh_xy_all") {
      const auto count_kind = [&](std::string_view kind) {
        return std::ranges::count(plan.dependency.nodes, kind, &DependencyNode::kind);
      };
      CHECK(count_kind("occupancy.pipe") == 96);
      CHECK(count_kind("occupancy.adapter") == 96);
      CHECK(count_kind("occupancy.crossing") == 128);
    }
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
  CHECK_FALSE(dependency_rejects);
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
