// External components (docs/external-components.md): the declaration, its checks, the edges it
// adds to the dependency graph and the output that states them.
#include "core/network_plan.hpp"
#include <algorithm>
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>
#include <nocloom/config.hpp>
#include <nocloom/generation.hpp>
#include <sstream>

using namespace nocloom;
using namespace nocloom::detail;

namespace {
// A bridge outside the network: its target port `bridge_in` takes requests of `cpu`, its
// initiator port `bridge_out` sends them on to `mem`. Shape selects the routes.
struct Bridge {
  // The bridge can reach its own target port.
  bool loops = false;
  // Both request routes pass one link, and both response routes pass one link.
  bool shared = false;
  // More initiators that reach bridge_in, named cpu1 and up.
  unsigned more = 0;
  // The text of external_components, or empty for none.
  std::string components = "{name: bridge, initiators: [bridge_out], targets: [bridge_in], "
                           "waits: [{channel: {target: bridge_in, direction: request}, "
                           "waits_for: {initiator: bridge_out, direction: request}}]}";
  bool atomic = false;
};
std::string bridge_text(const Bridge &b) {
  std::ostringstream y;
  y << "schema_version: 10\nname: bridged\naddress_width: 32\n"
    << "reset_ports: [{name: reset_n}]\ntest_ports: [{name: test}]\n"
    << "clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]\n"
    << "initiators:\n";
  std::vector<std::string> initiators{"cpu", "bridge_out"};
  for (unsigned n = 1; n <= b.more; ++n)
    initiators.push_back("cpu" + std::to_string(n));
  for (const auto &name : initiators)
    y << "  - {name: " << name << ", clock_domain: main, "
      << (b.atomic && name == "bridge_out" ? "protocol: axi5, axi5: {atomic: true}, "
                                           : "protocol: axi4, ")
      << "data_width: 32, id_width: 2, len_width: 8}\n";
  y << "targets:\n";
  unsigned base = 0;
  for (const auto *name : {"bridge_in", "mem"})
    y << "  - {name: " << name << ", clock_domain: main, protocol: axi4, data_width: 32, "
      << (b.atomic && std::string_view{name} == "mem" ? "atomic: network, " : "")
      << "attributes: amba, id_width: 4, len_width: 8, mappings: [{base: '0x" << base++
      << "0000', size: '0x10000'}]}\n";
  y << "connectivity:\n  cpu: [bridge_in]\n  bridge_out: [" << (b.loops ? "bridge_in, mem" : "mem")
    << "]\n";
  std::string entries, exits;
  for (const auto &name : initiators) {
    if (name.starts_with("cpu") && name != "cpu")
      y << "  " << name << ": [bridge_in]\n";
    entries += std::string(entries.empty() ? "" : ", ") + "{endpoint: " + name + ", node: qa}";
    exits += std::string(exits.empty() ? "" : ", ") + "{endpoint: " + name + ", node: rb}";
  }
  if (b.shared)
    y << "topology:\n"
      << "  request:\n    nodes: [{name: qa}, {name: qb}]\n    links: [{from: qa, to: qb}]\n"
      << "    entries: [" << entries << "]\n"
      << "    exits: [{endpoint: bridge_in, node: qb}, {endpoint: mem, node: qb}]\n"
      << "  response:\n    nodes: [{name: ra}, {name: rb}]\n    links: [{from: ra, to: rb}]\n"
      << "    entries: [{endpoint: bridge_in, node: ra}, {endpoint: mem, node: ra}]\n"
      << "    exits: [" << exits << "]\n";
  if (!b.components.empty())
    y << "external_components:\n  - " << b.components << "\n";
  y << "output: {backend: verilog, language: verilog_2001}\n";
  return y.str();
}
ParsedDefinition parsed(const std::string &text) {
  auto result = config::parse(text, "bridged");
  INFO((result ? std::string() : result.diagnostics().front().message));
  REQUIRE(result);
  return std::move(result).value();
}
NetworkPlan plan_of(const Bridge &b) {
  auto plan = build_network_plan(parsed(bridge_text(b)).definition);
  INFO((plan ? std::string() : plan.diagnostics().front().message));
  REQUIRE(plan);
  return std::move(plan).value();
}
// Builds a dependency graph with b's declared components through the builder API, so report
// checks can inspect cyclic graphs that planning now rejects.
std::pair<DependencyGraph, DependencyReport> graph_of(const Bridge &b) {
  const auto full = parsed(bridge_text(b)).definition;
  auto plain = b;
  plain.components.clear();
  const auto base = plan_of(plain);
  auto facts = dependency_facts(base);
  facts.components = full.external_components;
  auto g = build_dependency_graph(base, facts);
  auto report = check_dependency_graph(g);
  return {std::move(g), std::move(report)};
}
std::vector<Diagnostic> rejected_yaml(const std::string &text,
                                      const ValidationOptions &limits = {}) {
  const auto definition = parsed(text);
  auto options = definition.options;
  options.validation = limits;
  const auto status = validate(definition.definition, options, &definition.sources);
  REQUIRE_FALSE(status);
  const auto generated = generate(definition.definition, options, &definition.sources);
  REQUIRE_FALSE(generated);
  REQUIRE(generated.diagnostics().size() == status.diagnostics().size());
  for (std::size_t i = 0; i < status.diagnostics().size(); ++i) {
    const auto &a = generated.diagnostics()[i], &b = status.diagnostics()[i];
    CHECK(a.code == b.code);
    CHECK(a.field == b.field);
    CHECK(a.message == b.message);
    CHECK(a.notes == b.notes);
    CHECK(a.location.has_value() == b.location.has_value());
    if (a.location && b.location) {
      CHECK(a.location->line == b.location->line);
      CHECK(a.location->column == b.location->column);
    }
  }
  return status.diagnostics();
}
std::uint32_t node_of(const DependencyGraph &g, const std::string &kind, const std::string &key) {
  const auto it = std::ranges::find_if(
      g.nodes, [&](const DependencyNode &n) { return n.kind == kind && n.key == key; });
  REQUIRE(it != g.nodes.end());
  return static_cast<std::uint32_t>(it - g.nodes.begin());
}
bool has_edge(const DependencyGraph &g, std::uint32_t from, std::uint32_t to, DependencyRule rule) {
  return std::ranges::find(g.edges, DependencyEdge{from, to, rule, 0}) != g.edges.end();
}
// The first diagnostic of a definition that validation must reject, with its place in the text.
Diagnostic rejected(const std::string &components, const Bridge &shape = {}) {
  auto b = shape;
  b.components = components;
  const auto definition = parsed(bridge_text(b));
  const auto status = validate(definition.definition, definition.options, &definition.sources);
  REQUIRE_FALSE(status);
  return status.diagnostics().front();
}
const std::string request_wait = "{channel: {target: bridge_in, direction: request}, "
                                 "waits_for: {initiator: bridge_out, direction: request}}";
const std::string response_wait = "{channel: {initiator: bridge_out, direction: response}, "
                                  "waits_for: {target: bridge_in, direction: response}}";
const std::string buffered_wait = "{channel: {initiator: bridge_out, direction: response}, "
                                  "waits_for: {target: bridge_in, direction: response}, "
                                  "buffer: {admission: reserve_before_request, "
                                  "release: after_awaited_transfer}}";
std::string component(const std::string &waits,
                      const std::string &ends = "initiators: [bridge_out], targets: [bridge_in]") {
  return "{name: bridge, " + ends + ", waits: [" + waits + "]}";
}
} // namespace

TEST_CASE("YAML and a C++ definition state the same external component", "[external-components]") {
  Bridge b;
  b.components = component(request_wait + ", " + response_wait);
  const auto definition = parsed(bridge_text(b));
  const ExternalComponent expected{
      "bridge",
      {"bridge_out"},
      {"bridge_in"},
      {{{EndpointRole::Target, "bridge_in", ChannelDirection::Request},
        {EndpointRole::Initiator, "bridge_out", ChannelDirection::Request}},
       {{EndpointRole::Initiator, "bridge_out", ChannelDirection::Response},
        {EndpointRole::Target, "bridge_in", ChannelDirection::Response}}}};
  REQUIRE(definition.definition.external_components.size() == 1);
  CHECK(definition.definition.external_components.front() == expected);
  // The same definition built in C++ generates the same files.
  b.components.clear();
  auto built = parsed(bridge_text(b)).definition;
  built.external_components.push_back(expected);
  CHECK(built == definition.definition);
  const auto from_yaml = generate(definition.definition), from_api = generate(built);
  REQUIRE(from_yaml);
  REQUIRE(from_api);
  CHECK(from_yaml.value() == from_api.value());
}

TEST_CASE("A declared wait is an edge of the dependency graph", "[external-components]") {
  Bridge b;
  b.components = component(request_wait + ", " + response_wait);
  const auto plan = plan_of(b);
  const auto &g = plan.dependency;
  CHECK(plan.dependency_report.findings.empty());
  const auto in_request = node_of(g, "endpoint.target.req", "bridge_in");
  const auto out_request = node_of(g, "endpoint.source.req", "bridge_out");
  const auto in_response = node_of(g, "endpoint.target.rsp", "bridge_in");
  const auto out_response = node_of(g, "endpoint.source.rsp", "bridge_out");
  // The awaited channel blocks the waiting one.
  CHECK(has_edge(g, out_request, in_request, DependencyRule::External));
  CHECK(has_edge(g, in_response, out_response, DependencyRule::External));
  CHECK_FALSE(has_edge(g, in_request, out_request, DependencyRule::External));
  CHECK(g.declared == std::vector<DeclaredWait>{{0, 0, out_request, in_request},
                                                {0, 1, in_response, out_response}});
  for (const auto &e : g.edges)
    CHECK(g.nodes[e.from].rank < g.nodes[e.to].rank);
  // Without the declaration the graph has the same nodes and no such edge.
  b.components.clear();
  const auto plain = plan_of(b).dependency;
  CHECK(plain.nodes.size() == g.nodes.size());
  CHECK(plain.edges.size() + 2 == g.edges.size());
  CHECK(plain.declared.empty());
  CHECK(std::ranges::none_of(
      plain.edges, [](const DependencyEdge &e) { return e.rule == DependencyRule::External; }));
}

TEST_CASE("A declared wait withdraws the endpoint assumption it breaks", "[external-components]") {
  using Premises = std::vector<DependencyPremise>;
  const std::string reason = "external_component_bridge_declares_a_wait";
  Bridge b;
  CHECK(plan_of(b).dependency.unmet == Premises{{"room", "target/bridge_in", reason}});
  b.components = component(response_wait);
  CHECK(plan_of(b).dependency.unmet == Premises{{"room", "source/bridge_out", reason}});
  // A response that the target keeps back: the target does not answer by itself.
  b.components = component("{channel: {target: bridge_in, direction: response}, "
                           "waits_for: {initiator: bridge_out, direction: request}}");
  CHECK(plan_of(b).dependency.unmet == Premises{{"answer", "target/bridge_in", reason},
                                                {"pool_fair", "target/bridge_in", reason}});
  // A request that starts later breaks no clause, and a component without waits none.
  b.components = component("{channel: {initiator: bridge_out, direction: request}, "
                           "waits_for: {target: bridge_in, direction: response}}");
  CHECK(plan_of(b).dependency.unmet.empty());
  b.components = component("");
  CHECK(plan_of(b).dependency.unmet.empty());
  b.components.clear();
  CHECK(plan_of(b).dependency.unmet.empty());
}

TEST_CASE("One channel can wait for two channels", "[external-components]") {
  // bridge_in takes a request only after the network takes a request of bridge_out and a
  // response of mem: two waits of one channel, which withdraw one endpoint assumption.
  Bridge b;
  b.components = component(request_wait + ", {channel: {target: bridge_in, direction: request}, "
                                          "waits_for: {target: mem, direction: response}}",
                           "initiators: [bridge_out], targets: [bridge_in, mem]");
  // Validation keeps both: they share the channel, not the awaited one.
  const auto definition = parsed(bridge_text(b));
  CHECK(validate(definition.definition, definition.options, &definition.sources));
  const auto plan = plan_of(b);
  const auto &g = plan.dependency;
  CHECK(plan.dependency_report.findings.empty());
  const auto in_request = node_of(g, "endpoint.target.req", "bridge_in");
  CHECK(has_edge(g, node_of(g, "endpoint.source.req", "bridge_out"), in_request,
                 DependencyRule::External));
  CHECK(
      has_edge(g, node_of(g, "endpoint.target.rsp", "mem"), in_request, DependencyRule::External));
  CHECK(g.unmet == std::vector<DependencyPremise>{
                       {"room", "target/bridge_in", "external_component_bridge_declares_a_wait"}});
}

TEST_CASE("A bridge that reaches its own target closes a cycle", "[external-components]") {
  Bridge b;
  b.loops = true;
  const auto diagnostics = rejected_yaml(bridge_text(b));
  REQUIRE(diagnostics.size() == 1);
  CHECK(diagnostics.front().code == "NCL_COMPONENT_WAIT_CYCLE");
  CHECK(diagnostics.front().field == "external_components[0].waits[0]");
  CHECK(diagnostics.front().message == "Declared waits and network routes form a cycle");
  CHECK(diagnostics.front().location);
  const auto [graph, report] = graph_of(b);
  REQUIRE(report.findings.size() == 1);
  const auto &finding = report.findings.front();
  CHECK(finding.level == "endpoint");
  CHECK(std::ranges::find(finding.rules, DependencyRule::External) != finding.rules.end());
  CHECK(std::ranges::all_of(graph.nodes, [](const auto &n) { return n.rank == 0; }));
  // The routes alone have no cycle.
  b.components.clear();
  CHECK(plan_of(b).dependency_report.findings.empty());
}

TEST_CASE("A declared wait closes a cycle through a shared link", "[external-components]") {
  Bridge b;
  b.shared = true;
  const auto request_diags = rejected_yaml(bridge_text(b));
  REQUIRE(request_diags.size() == 1);
  CHECK(request_diags.front().code == "NCL_COMPONENT_WAIT_CYCLE");
  CHECK(request_diags.front().field == "external_components[0].waits[0]");
  CHECK(request_diags.front().location);
  const auto [g, report] = graph_of(b);
  REQUIRE(report.findings.size() == 1);
  const auto &finding = report.findings.front();
  CHECK(finding.level == "endpoint");
  // The cycle passes the declared wait and the link that both request routes take.
  const auto on_cycle = [&](const std::string &kind, const std::string &key) {
    return std::ranges::find(finding.cycle, node_of(g, kind, key)) != finding.cycle.end();
  };
  CHECK(on_cycle("endpoint.target.req", "bridge_in"));
  CHECK(on_cycle("endpoint.source.req", "bridge_out"));
  // The graph keys a link by the positions of its switches: qa is req_node0, qb is req_node1.
  CHECK(on_cycle("endpoint.link", "req/req_node0>req_node1"));
  CHECK(std::ranges::count(finding.rules, DependencyRule::External) == 1);
  // The response wait closes the same kind of cycle on the shared response link.
  b.components = component(response_wait);
  const auto response_diags = rejected_yaml(bridge_text(b));
  REQUIRE(response_diags.size() == 1);
  CHECK(response_diags.front().code == "NCL_COMPONENT_WAIT_CYCLE");
  CHECK(response_diags.front().field == "external_components[0].waits[0]");
  const auto [response_g, response_report] = graph_of(b);
  REQUIRE(response_report.findings.size() == 1);
  const auto &cycle = response_report.findings.front().cycle;
  CHECK(std::ranges::find(cycle, node_of(response_g, "endpoint.link", "rsp/rsp_node0>rsp_node1")) !=
        cycle.end());
  // Moving one route off the shared request link qa -> qb removes the request cycle.
  auto moved = bridge_text(Bridge{.shared = true});
  const std::string req_nodes = "nodes: [{name: qa}, {name: qb}]";
  moved.replace(moved.find(req_nodes), req_nodes.size(),
                "nodes: [{name: qa}, {name: qb}, {name: qc}]");
  const std::string req_links = "links: [{from: qa, to: qb}]";
  moved.replace(moved.find(req_links), req_links.size(),
                "links: [{from: qa, to: qb}, {from: qa, to: qc}, {from: qc, to: qb}]");
  const std::string rsp_section = "  response:";
  moved.replace(moved.find(rsp_section), rsp_section.size(),
                "  routes:\n"
                "    - {initiator: cpu, target: bridge_in, request: [qa, qc, qb], response: [ra, "
                "rb]}\n"
                "    - {initiator: bridge_out, target: mem, request: [qa, qb], response: [ra, "
                "rb]}\n" +
                    rsp_section);
  const auto moved_def = parsed(moved);
  CHECK(validate(moved_def.definition, moved_def.options, &moved_def.sources));
  // Either other change removes it too: no declaration, or automatic separate routes.
  b.components.clear();
  CHECK(plan_of(b).dependency_report.findings.empty());
  CHECK(plan_of(Bridge{}).dependency_report.findings.empty());
}

TEST_CASE("The report of a declared cycle names the routes and the declaration of each wait",
          "[external-components]") {
  Bridge b;
  b.shared = true;
  const auto request_diags = rejected_yaml(bridge_text(b));
  REQUIRE(request_diags.size() == 1);
  CHECK(request_diags.front().code == "NCL_COMPONENT_WAIT_CYCLE");
  // One line for each wait of the cycle, from the declared wait in cycle order, then the fix.
  const std::vector<std::string> expected{
      "target bridge_in request waits for initiator bridge_out request in external component "
      "bridge at external_components[0].waits[0]",
      "request link qb -> bridge_in waits for target bridge_in request in 1 request route: "
      "cpu to bridge_in",
      "request output qb -> bridge_in waits for request link qb -> bridge_in in 1 request route: "
      "cpu to bridge_in",
      "request link qa -> qb waits for request output qb -> bridge_in in 1 request route: "
      "cpu to bridge_in",
      "request output qa -> qb waits for request link qa -> qb in 2 request routes: "
      "bridge_out to mem, cpu to bridge_in",
      "request link bridge_out -> qa waits for request output qa -> qb in 1 request route: "
      "bridge_out to mem",
      "initiator bridge_out request waits for request link bridge_out -> qa in 1 request route: "
      "bridge_out to mem",
      "Fix: take every listed route of one wait off its link or output, or change the component "
      "so that a declared wait of this cycle does not exist."};
  CHECK(request_diags.front().notes == expected);
  // The response side names response routes, the initiator first.
  b.components = component(response_wait);
  const auto response_diags = rejected_yaml(bridge_text(b));
  REQUIRE(response_diags.size() == 1);
  const auto &answer = response_diags.front().notes;
  const auto has = [&](const std::string &line) {
    INFO(line);
    return std::ranges::find(answer, line) != answer.end();
  };
  CHECK(has("initiator bridge_out response waits for target bridge_in response in external "
            "component bridge at external_components[0].waits[0]"));
  CHECK(has("response output ra -> rb waits for response link ra -> rb in 2 response routes: "
            "bridge_out to mem, cpu to bridge_in"));
  // A bridge that reaches its own target: its own route closes the cycle through the crossbar
  // links and output, so moving the route to another link cannot break the cycle.
  Bridge loop;
  loop.loops = true;
  const auto direct_diags = rejected_yaml(bridge_text(loop));
  REQUIRE(direct_diags.size() == 1);
  CHECK(direct_diags.front().notes ==
        std::vector<std::string>{
            "target bridge_in request waits for initiator bridge_out request in external "
            "component bridge at external_components[0].waits[0]",
            "request link crossbar -> bridge_in waits for target bridge_in request in 2 request "
            "routes: bridge_out to bridge_in, cpu to bridge_in",
            "request output crossbar -> bridge_in waits for request link crossbar -> bridge_in in "
            "2 request routes: bridge_out to bridge_in, cpu to bridge_in",
            "request link bridge_out -> crossbar waits for request output crossbar -> bridge_in in "
            "1 request route: bridge_out to bridge_in",
            "initiator bridge_out request waits for request link bridge_out -> crossbar in 2 "
            "request routes: bridge_out to bridge_in, bridge_out to mem",
            "Fix: disconnect the endpoint pair of every listed route of one wait, or change the "
            "component so that a declared wait of this cycle does not exist."});
}

TEST_CASE("A wait of a declared cycle lists routes up to contributor_limit and counts the others",
          "[external-components]") {
  Bridge b;
  b.shared = true;
  b.more = 9;
  const auto text = bridge_text(b);
  const auto def_diags = rejected_yaml(text);
  REQUIRE(def_diags.size() == 1);
  const auto &lines = def_diags.front().notes;
  // Eleven routes take the shared link: ten into the bridge and the one out of it.
  const std::string all = "request output qa -> qb waits for request link qa -> qb in 11 request "
                          "routes: bridge_out to mem, cpu to bridge_in, cpu1 to bridge_in, cpu2 "
                          "to bridge_in, cpu3 to bridge_in, cpu4 to bridge_in, cpu5 to bridge_in, "
                          "cpu6 to bridge_in and 3 more";
  CHECK(std::ranges::find(lines, all) != lines.end());
  // The link into the bridge has the ten routes of its initiators.
  const std::string ten = "request link qb -> bridge_in waits for target bridge_in request in 10 "
                          "request routes: cpu to bridge_in, cpu1 to bridge_in, cpu2 to "
                          "bridge_in, cpu3 to bridge_in, cpu4 to bridge_in, cpu5 to bridge_in, "
                          "cpu6 to bridge_in, cpu7 to bridge_in and 2 more";
  CHECK(std::ranges::find(lines, ten) != lines.end());
  // contributor_limit cuts the listed routes and counts the rest; 0 lists every route.
  const auto two = rejected_yaml(text, ValidationOptions{.cycle_limit = 4, .contributor_limit = 2});
  REQUIRE(two.size() == 1);
  CHECK(std::ranges::find(two.front().notes,
                          "request output qa -> qb waits for request link qa -> qb in 11 request "
                          "routes: bridge_out to mem, cpu to bridge_in and 9 more") !=
        two.front().notes.end());
  const auto every =
      rejected_yaml(text, ValidationOptions{.cycle_limit = 4, .contributor_limit = 0});
  REQUIRE(every.size() == 1);
  CHECK(std::ranges::find(every.front().notes,
                          "request output qa -> qb waits for request link qa -> qb in 11 request "
                          "routes: bridge_out to mem, cpu to bridge_in, cpu1 to bridge_in, cpu2 "
                          "to bridge_in, cpu3 to bridge_in, cpu4 to bridge_in, cpu5 to bridge_in, "
                          "cpu6 to bridge_in, cpu7 to bridge_in, cpu8 to bridge_in, cpu9 to "
                          "bridge_in") != every.front().notes.end());
}

TEST_CASE("The read path of a mixed link is named for reads", "[external-components]") {
  // The shared request link qa to qb has a read path and a write path. Validation rejects the
  // cycle; the builder API lets us swap the write path for the read path and check its name.
  Bridge b;
  b.shared = true;
  auto text = bridge_text(b);
  const std::string link = "links: [{from: qa, to: qb}]";
  text.replace(text.find(link), link.size(), "links: [{from: qa, to: qb, read_write: separate}]");
  const auto rejected_mixed = rejected_yaml(text);
  REQUIRE(rejected_mixed.size() == 1);
  CHECK(rejected_mixed.front().code == "NCL_COMPONENT_WAIT_CYCLE");
  const auto full = parsed(text).definition;
  auto plain_def = full;
  plain_def.external_components.clear();
  auto plan = build_network_plan(plain_def);
  REQUIRE(plan);
  auto facts = dependency_facts(plan.value());
  facts.components = full.external_components;
  const auto g = build_dependency_graph(plan.value(), facts);
  const auto view_report = check_endpoint_view(g);
  REQUIRE(view_report.cycles.size() == 1);
  auto finding = view_report.cycles.front().finding;
  const auto write = node_of(g, "endpoint.link", "req/req_node0>req_node1");
  const auto read = node_of(g, "endpoint.link", "req/req_node0>req_node1/read");
  const auto at = std::ranges::find(finding.cycle, write);
  REQUIRE(at != finding.cycle.end());
  *at = read;
  for (std::size_t i = 0; i < finding.cycle.size(); ++i)
    CHECK(has_edge(g, finding.cycle[i], finding.cycle[(i + 1) % finding.cycle.size()],
                   finding.rules[i]));
  const auto lines = dependency_explanation(g, finding);
  const auto has = [&](const std::string &line) {
    INFO(line);
    return std::ranges::find(lines, line) != lines.end();
  };
  CHECK(has("request link qa -> qb for reads waits for request output qb -> bridge_in in 1 "
            "request route: cpu to bridge_in"));
  CHECK(has("request output qa -> qb waits for request link qa -> qb for reads in 2 request "
            "routes: bridge_out to mem, cpu to bridge_in"));
}

TEST_CASE("The routes of an edge are kept only with a declaration", "[external-components]") {
  Bridge b;
  const auto with = plan_of(b).dependency;
  CHECK_FALSE(with.causes.empty());
  CHECK_FALSE(with.shown.empty());
  CHECK(std::ranges::is_sorted(with.causes, {},
                               [](const auto &c) { return std::pair{c.from, c.to}; }));
  b.components.clear();
  const auto without = plan_of(b).dependency;
  CHECK(without.causes.empty());
  CHECK(without.shown.empty());
  // The declaration adds its edge and nothing else to the graph.
  CHECK(without.nodes.size() == with.nodes.size());
  CHECK(without.edges.size() + 1 == with.edges.size());
}

TEST_CASE("A buffer of whole responses takes the wait off the response", "[external-components]") {
  Bridge b;
  b.shared = true;
  b.components = component(response_wait);
  const auto unbuffered = rejected_yaml(bridge_text(b));
  REQUIRE(unbuffered.size() == 1);
  CHECK(unbuffered.front().code == "NCL_COMPONENT_WAIT_CYCLE");
  b.components = component(buffered_wait);
  const auto plan = plan_of(b);
  CHECK(plan.dependency_report.findings.empty());
  const auto &g = plan.dependency;
  const auto in_response = node_of(g, "endpoint.target.rsp", "bridge_in");
  const auto out_response = node_of(g, "endpoint.source.rsp", "bridge_out");
  const auto out_request = node_of(g, "endpoint.source.req", "bridge_out");
  // The response has no wait. The next request waits for the room in its place.
  CHECK_FALSE(has_edge(g, in_response, out_response, DependencyRule::External));
  CHECK(has_edge(g, in_response, out_request, DependencyRule::External));
  CHECK(g.declared ==
        std::vector<DeclaredWait>{{0, 0, in_response, out_request, out_response, 1024ULL, 1ULL}});
  // The buffer takes every response, so no endpoint assumption goes.
  CHECK(g.unmet.empty());
  // A buffer on the response leaves the request wait: the shared request link still closes it.
  b.components = component(request_wait + ", " + buffered_wait);
  const auto both = rejected_yaml(bridge_text(b));
  REQUIRE(both.size() == 1);
  CHECK(both.front().code == "NCL_COMPONENT_WAIT_CYCLE");
  CHECK(both.front().field == "external_components[0].waits[0]");
  CHECK(both.front().notes.front() ==
        "target bridge_in request waits for initiator bridge_out request in external component "
        "bridge at external_components[0].waits[0]");
  CHECK(std::ranges::none_of(both.front().notes, [](const std::string &line) {
    return line.find("response") != std::string::npos;
  }));
  // On separate links both waits leave no cycle.
  b.shared = false;
  CHECK(plan_of(b).dependency_report.findings.empty());
}

TEST_CASE("A declared cycle reports the cyclic wait even after a buffered wait",
          "[external-components]") {
  // waits[0] is a buffered response wait (bridge_in.rsp -> bridge_out.req): its waiting node
  // bridge_out.req is on the request cycle while its awaited node bridge_in.rsp is not.
  // waits[1] is the request wait (bridge_out.req -> bridge_in.req) that closes the cycle.
  Bridge b;
  b.shared = true;
  b.components = "{name: bridge, initiators: [bridge_out], targets: [bridge_in], waits: [\n"
                 "      " +
                 buffered_wait + ",\n      " + request_wait + "]}";
  const auto text = bridge_text(b);
  const auto diagnostics = rejected_yaml(text);
  REQUIRE(diagnostics.size() == 1);
  CHECK(diagnostics.front().code == "NCL_COMPONENT_WAIT_CYCLE");
  CHECK(diagnostics.front().field == "external_components[0].waits[1]");
  REQUIRE(diagnostics.front().location);
  const auto req_pos = text.find(request_wait);
  REQUIRE(req_pos != std::string::npos);
  const auto req_line = static_cast<unsigned>(
      std::count(text.begin(), text.begin() + static_cast<long>(req_pos), '\n') + 1);
  CHECK(diagnostics.front().location->line == req_line);
  REQUIRE_FALSE(diagnostics.front().notes.empty());
  CHECK(diagnostics.front().notes.front() ==
        "target bridge_in request waits for initiator bridge_out request in external component "
        "bridge at external_components[0].waits[1]");
  CHECK(std::ranges::none_of(diagnostics.front().notes, [](const std::string &line) {
    return line.find("response") != std::string::npos ||
           line.find("outside the network") != std::string::npos;
  }));
}

TEST_CASE("The wait that a buffer leaves on the request can close a cycle",
          "[external-components]") {
  // The bridge answers on bridge_in only after the network takes its request on bridge_out,
  // and it sends that request only with room that a response on bridge_in sets free. No route
  // gives a wait of this cycle, so only the component can remove it.
  Bridge b;
  b.components = component(buffered_wait + ", {channel: {target: bridge_in, direction: response}, "
                                           "waits_for: {initiator: bridge_out, direction: "
                                           "request}}");
  const auto diagnostics = rejected_yaml(bridge_text(b));
  REQUIRE(diagnostics.size() == 1);
  CHECK(diagnostics.front().code == "NCL_COMPONENT_WAIT_CYCLE");
  CHECK(diagnostics.front().field == "external_components[0].waits[0]");
  const std::string at = " in external component bridge at external_components[0].waits[";
  CHECK(diagnostics.front().notes ==
        std::vector<std::string>{
            "initiator bridge_out request waits for target bridge_in response" + at + "0]",
            "target bridge_in response waits for initiator bridge_out request" + at + "1]",
            "Fix: change the component so that a declared wait of this cycle does not exist."});
}

TEST_CASE("Disjoint component wait cycles are all reported and respect cycle_limit",
          "[external-components]") {
  // Three independent loops on separate pairs: each forms its own strongly connected set, and the
  // shortest cycle of the first does not touch the second or third declared wait.
  const std::string text =
      "schema_version: 10\nname: three_cycles\naddress_width: 32\n"
      "reset_ports: [{name: reset_n}]\ntest_ports: [{name: test}]\n"
      "clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]\n"
      "initiators:\n"
      "  - {name: s0, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: "
      "8}\n"
      "  - {name: s1, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: "
      "8}\n"
      "  - {name: s2, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: "
      "8}\n"
      "targets:\n"
      "  - {name: t0, clock_domain: main, protocol: axi4, data_width: 32, attributes: amba, "
      "id_width: 4, len_width: 8, mappings: [{base: '0x0', size: '0x1000'}]}\n"
      "  - {name: t1, clock_domain: main, protocol: axi4, data_width: 32, attributes: amba, "
      "id_width: 4, len_width: 8, mappings: [{base: '0x1000', size: '0x1000'}]}\n"
      "  - {name: t2, clock_domain: main, protocol: axi4, data_width: 32, attributes: amba, "
      "id_width: 4, len_width: 8, mappings: [{base: '0x2000', size: '0x1000'}]}\n"
      "connectivity:\n  s0: [t0]\n  s1: [t1]\n  s2: [t2]\n"
      "external_components:\n"
      "  - {name: b0, initiators: [s0], targets: [t0], waits: [{channel: {target: t0, direction: "
      "request}, waits_for: {initiator: s0, direction: request}}]}\n"
      "  - {name: b1, initiators: [s1], targets: [t1], waits: [{channel: {target: t1, direction: "
      "request}, waits_for: {initiator: s1, direction: request}}]}\n"
      "  - {name: b2, initiators: [s2], targets: [t2], waits: [{channel: {target: t2, direction: "
      "request}, waits_for: {initiator: s2, direction: request}}]}\n"
      "output: {backend: verilog, language: verilog_2001}\n";
  const auto all = rejected_yaml(text);
  REQUIRE(all.size() == 3);
  for (std::size_t i = 0; i < 3; ++i) {
    CHECK(all[i].code == "NCL_COMPONENT_WAIT_CYCLE");
    CHECK(all[i].field == "external_components[" + std::to_string(i) + "].waits[0]");
    CHECK(all[i].location);
  }
  CHECK(all[0].location->line < all[1].location->line);
  CHECK(all[1].location->line < all[2].location->line);
  CHECK(std::ranges::none_of(all[0].notes, [](const std::string &line) {
    return line.find("external_components[1]") != std::string::npos ||
           line.find("external_components[2]") != std::string::npos;
  }));
  const auto one = rejected_yaml(text, ValidationOptions{.cycle_limit = 1, .contributor_limit = 8});
  REQUIRE(one.size() == 1);
  CHECK(one.front().field == "external_components[0].waits[0]");
  CHECK(one.front().notes.back() == "and 2 more cycles of declared waits");
  const auto two = rejected_yaml(text, ValidationOptions{.cycle_limit = 2, .contributor_limit = 8});
  REQUIRE(two.size() == 2);
  CHECK(two[1].field == "external_components[1].waits[0]");
  CHECK(two[1].notes.back() == "and 1 more cycle of declared waits");
}

TEST_CASE("A shared-link cycle through response_blocks_accept is rejected",
          "[external-components]") {
  // bridge_in answers only after bridge_out sends its request, while bridge_in's pending response
  // blocks bridge_in from taking the next request on the shared request link qa -> qb.
  Bridge b;
  b.shared = true;
  b.components = component("{channel: {target: bridge_in, direction: response}, "
                           "waits_for: {initiator: bridge_out, direction: request}}");
  const auto diagnostics = rejected_yaml(bridge_text(b));
  REQUIRE(diagnostics.size() == 1);
  CHECK(diagnostics.front().code == "NCL_COMPONENT_WAIT_CYCLE");
  CHECK(diagnostics.front().field == "external_components[0].waits[0]");
  CHECK(std::ranges::find(diagnostics.front().notes,
                          "target bridge_in request waits for target bridge_in response in 1 "
                          "request route: cpu to bridge_in") != diagnostics.front().notes.end());
}

TEST_CASE("A read of several transfers carries the wait of its target to its response path",
          "[external-components]") {
  // cpu reads the bridge inlet and mem. The inlet answers only after the network takes the request
  // of the bridge outlet, which goes to mem. An AXI4-Lite inlet answers a burst word by word, and
  // the words return as one packet that keeps the response port of cpu. An answer of mem to cpu
  // then waits behind the packet, mem keeps its slot, and the request of the outlet waits for mem.
  const auto text = [](const std::string &cpu, const std::string &inlet, const std::string &more) {
    return "schema_version: 10\nname: held\naddress_width: 32\n"
           "reset_ports: [{name: reset_n}]\ntest_ports: [{name: test}]\n"
           "clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: "
           "test}]\n"
           "initiators:\n"
           "  - {name: cpu, clock_domain: main, protocol: axi4, data_width: 32, len_width: 8, " +
           cpu +
           "}\n"
           "  - {name: bridge_out, clock_domain: main, protocol: axi4, data_width: 32, id_width: "
           "2, len_width: 8}\n"
           "targets:\n"
           "  - {name: bridge_in, clock_domain: main, data_width: 32, attributes: amba, " +
           inlet +
           ", mappings: [{base: '0x0', size: '0x10000'}]}\n"
           "  - {name: mem, clock_domain: main, protocol: axi4, data_width: 32, attributes: amba, "
           "id_width: 4, len_width: 8, mappings: [{base: '0x10000', size: '0x10000'}]}\n"
           "connectivity:\n  cpu: [bridge_in, mem]\n  bridge_out: [mem]\n" +
           more +
           "external_components:\n"
           "  - {name: bridge, initiators: [bridge_out], targets: [bridge_in], waits: [{channel: "
           "{target: bridge_in, direction: response}, waits_for: {initiator: bridge_out, "
           "direction: request}}]}\n"
           "output: {backend: verilog, language: verilog_2001}\n";
  };
  const auto accepted = [&](const std::string &yaml) {
    const auto def = parsed(yaml);
    return static_cast<bool>(validate(def.definition, def.options, &def.sources));
  };
  const std::string lite = "protocol: axi4_lite", several = "id_width: 2, max_outstanding: 4";
  const auto diagnostics = rejected_yaml(text(several, lite, ""));
  REQUIRE(diagnostics.size() == 1);
  CHECK(diagnostics.front().code == "NCL_COMPONENT_WAIT_CYCLE");
  CHECK(diagnostics.front().field == "external_components[0].waits[0]");
  const auto &notes = diagnostics.front().notes;
  CHECK(std::ranges::any_of(notes, [](const std::string &note) {
    return note.find("waits for initiator bridge_out request in a read of target bridge_in by "
                     "initiator cpu that takes several transfers and keeps this path between "
                     "them, external component bridge at external_components[0].waits[0]") !=
           std::string::npos;
  }));
  REQUIRE_FALSE(notes.empty());
  CHECK(notes.back() ==
        "Fix: limit the read packets of cpu at bridge_in to one transfer with "
        "transport.packet_limits, set max_outstanding of cpu to 1, or change the component so "
        "that a declared wait of this cycle does not exist.");
  // One request in flight: no other answer to cpu exists while the read returns.
  CHECK(accepted(text("id_width: 2, max_outstanding: 1", lite, "")));
  // Each read packet is one transfer of the inlet.
  CHECK(accepted(text(several, lite,
                      "transport:\n  packet_limits:\n    - {source: cpu, target: bridge_in, "
                      "max_bytes: 4}\n")));
  // The limit does not cut a FIXED burst, which the inlet serves one beat at a time.
  const auto fixed = rejected_yaml(text(several, lite + ", fixed_bursts: single",
                                        "transport:\n  packet_limits:\n    - {source: cpu, "
                                        "target: bridge_in, max_bytes: 4}\n"));
  REQUIRE(fixed.size() == 1);
  CHECK(fixed.front().code == "NCL_COMPONENT_WAIT_CYCLE");
  REQUIRE_FALSE(fixed.front().notes.empty());
  CHECK(fixed.front().notes.back() ==
        "Fix: set max_outstanding of cpu to 1, or change the component so that a declared wait of "
        "this cycle does not exist.");
  // A full AXI inlet takes the burst as one transfer.
  CHECK(accepted(text(several, "protocol: axi4, id_width: 4, len_width: 8", "")));
  // Separate paths: the write answers of mem pass the read packet, a read answer of another ID
  // does not.
  CHECK_FALSE(accepted("read_write: separate\n" + text(several, lite, "")));
  CHECK(accepted("read_write: separate\n" + text("id_width: 0, max_outstanding: 4", lite, "")));
  // An APB inlet is the same as an AXI4-Lite one.
  CHECK_FALSE(accepted(text(several, "protocol: apb4", "")));
}

TEST_CASE("Component wait cycles are checked across separate paths, route classes and target flows",
          "[external-components]") {
  // Separate read and write paths: shared request link closes a cycle; separating routes removes
  // it.
  Bridge separate;
  separate.shared = true;
  const auto sep_text = "read_write: separate\n" + bridge_text(separate);
  const auto sep_diags = rejected_yaml(sep_text);
  REQUIRE(sep_diags.size() == 1);
  CHECK(sep_diags.front().code == "NCL_COMPONENT_WAIT_CYCLE");
  Bridge sep_open;
  const auto sep_open_def = parsed("read_write: separate\n" + bridge_text(sep_open));
  CHECK(validate(sep_open_def.definition, sep_open_def.options, &sep_open_def.sources));

  // Two route classes on cpu: class 0 takes qa -> qc -> qb, class 1 shares qa -> qb with
  // bridge_out -> mem.
  const std::string route_class_yaml =
      "schema_version: 10\nname: rc_cycle\naddress_width: 32\n"
      "reset_ports: [{name: reset_n}]\ntest_ports: [{name: test}]\n"
      "clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]\n"
      "initiators:\n"
      "  - {name: cpu, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: "
      "8, route_classes: [lo, hi], default_class: hi, id_ranges: [{first: 0, last: 1, class: "
      "lo}]}\n"
      "  - {name: bridge_out, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, "
      "len_width: 8}\n"
      "targets:\n"
      "  - {name: bridge_in, clock_domain: main, protocol: axi4, data_width: 32, attributes: amba, "
      "id_width: 4, len_width: 8, mappings: [{base: '0x0', size: '0x10000'}]}\n"
      "  - {name: mem, clock_domain: main, protocol: axi4, data_width: 32, attributes: amba, "
      "id_width: 4, len_width: 8, mappings: [{base: '0x10000', size: '0x10000'}]}\n"
      "connectivity:\n  cpu: [bridge_in]\n  bridge_out: [mem]\n"
      "topology:\n"
      "  request:\n    nodes: [{name: qa}, {name: qb}, {name: qc}]\n"
      "    links: [{from: qa, to: qb}, {from: qa, to: qc}, {from: qc, to: qb}]\n"
      "    entries: [{endpoint: cpu, node: qa}, {endpoint: bridge_out, node: qa}]\n"
      "    exits: [{endpoint: bridge_in, node: qb}, {endpoint: mem, node: qb}]\n"
      "  response:\n    nodes: [{name: ra}, {name: rb}]\n    links: [{from: ra, to: rb}]\n"
      "    entries: [{endpoint: bridge_in, node: ra}, {endpoint: mem, node: ra}]\n"
      "    exits: [{endpoint: cpu, node: rb}, {endpoint: bridge_out, node: rb}]\n"
      "  routes:\n"
      "    - {initiator: cpu, source_path: 0, target: bridge_in, request: [qa, qc, qb], response: "
      "[ra, rb]}\n"
      "    - {initiator: cpu, source_path: 1, target: bridge_in, request: [qa, qb], response: [ra, "
      "rb]}\n"
      "    - {initiator: bridge_out, target: mem, request: [qa, qb], response: [ra, rb]}\n"
      "external_components:\n  - " +
      component(request_wait) + "\noutput: {backend: verilog, language: verilog_2001}\n";
  const auto rc_diags = rejected_yaml(route_class_yaml);
  REQUIRE(rc_diags.size() == 1);
  CHECK(rc_diags.front().code == "NCL_COMPONENT_WAIT_CYCLE");
  CHECK(std::ranges::any_of(rc_diags.front().notes, [](const std::string &line) {
    return line.find("cpu flow 1 to bridge_in") != std::string::npos;
  }));

  // Two target flows on bridge_in: flow 0 takes qa -> qc -> qb, flow 1 shares qa -> qb with
  // bridge_out -> mem.
  const std::string target_flow_yaml =
      "schema_version: 10\nname: tf_cycle\naddress_width: 32\n"
      "reset_ports: [{name: reset_n}]\ntest_ports: [{name: test}]\n"
      "clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: test}]\n"
      "initiators:\n"
      "  - {name: cpu, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, len_width: "
      "8}\n"
      "  - {name: bridge_out, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, "
      "len_width: 8}\n"
      "targets:\n"
      "  - {name: bridge_in, clock_domain: main, protocol: axi4, data_width: 32, attributes: amba, "
      "id_width: 4, len_width: 8, flows: 2, mappings: [{base: '0x0', size: '0x8000'}, {base: "
      "'0x8000', size: '0x8000', flow: 1}]}\n"
      "  - {name: mem, clock_domain: main, protocol: axi4, data_width: 32, attributes: amba, "
      "id_width: 4, len_width: 8, mappings: [{base: '0x10000', size: '0x10000'}]}\n"
      "connectivity:\n  cpu: [bridge_in]\n  bridge_out: [mem]\n"
      "topology:\n"
      "  request:\n    nodes: [{name: qa}, {name: qb}, {name: qc}]\n"
      "    links: [{from: qa, to: qb}, {from: qa, to: qc}, {from: qc, to: qb}]\n"
      "    entries: [{endpoint: cpu, node: qa}, {endpoint: bridge_out, node: qa}]\n"
      "    exits: [{endpoint: bridge_in, node: qb}, {endpoint: mem, node: qb}]\n"
      "  response:\n    nodes: [{name: ra}, {name: rb}]\n    links: [{from: ra, to: rb}]\n"
      "    entries: [{endpoint: bridge_in, node: ra}, {endpoint: mem, node: ra}]\n"
      "    exits: [{endpoint: cpu, node: rb}, {endpoint: bridge_out, node: rb}]\n"
      "  routes:\n"
      "    - {initiator: cpu, target: bridge_in, target_path: 0, request: [qa, qc, qb], response: "
      "[ra, rb]}\n"
      "    - {initiator: cpu, target: bridge_in, target_path: 1, request: [qa, qb], response: [ra, "
      "rb]}\n"
      "    - {initiator: bridge_out, target: mem, request: [qa, qb], response: [ra, rb]}\n"
      "external_components:\n  - " +
      component(request_wait) + "\noutput: {backend: verilog, language: verilog_2001}\n";
  const auto tf_diags = rejected_yaml(target_flow_yaml);
  REQUIRE(tf_diags.size() == 1);
  CHECK(tf_diags.front().code == "NCL_COMPONENT_WAIT_CYCLE");
  CHECK(std::ranges::any_of(tf_diags.front().notes, [](const std::string &line) {
    return line.find("cpu to bridge_in flow 1") != std::string::npos;
  }));
}

TEST_CASE("An undeclared cycle in the endpoint view fails as an internal plan fault",
          "[external-components]") {
  Bridge plain;
  plain.components.clear();
  auto g = plan_of(plain).dependency;
  g.edges.push_back({node_of(g, "endpoint.source.req", "cpu"),
                     node_of(g, "endpoint.target.req", "bridge_in"), DependencyRule::RequestPath,
                     0});
  const auto view_report = check_endpoint_view(g);
  REQUIRE(view_report.cycles.size() == 1);
  CHECK_FALSE(view_report.cycles.front().declared_wait);
  const auto gated = endpoint_view_gate(g, view_report);
  REQUIRE_FALSE(gated);
  REQUIRE(gated.diagnostics().size() == 1);
  CHECK(gated.diagnostics().front().code == "NCL_INTERNAL_PLAN");
  CHECK(gated.diagnostics().front().field == "network.dependency");
  CHECK(gated.diagnostics().front().message ==
        "Route waits form a cycle that the route check did not reject");
}

TEST_CASE("The dependency file states a buffer and the wait that it removes",
          "[external-components]") {
  Bridge b;
  b.components = component(request_wait + ", " + buffered_wait);
  const auto definition = parsed(bridge_text(b));
  const auto &waits = definition.definition.external_components.front().waits;
  REQUIRE(waits.size() == 2);
  CHECK_FALSE(waits[0].buffer);
  CHECK(waits[1].buffer ==
        WaitBuffer{BufferAdmission::ReserveBeforeRequest, BufferRelease::AfterAwaitedTransfer});
  const auto files = generate(definition.definition);
  REQUIRE(files);
  const auto text = std::ranges::find_if(
      files.value(), [](const Artifact &a) { return a.path.ends_with(".dependency.json"); });
  REQUIRE(text != files.value().end());
  const auto file = nlohmann::json::parse(text->text);
  const auto &listed = file.at("external_components")[0].at("waits");
  CHECK_FALSE(listed[0].contains("buffer"));
  CHECK_FALSE(listed[0].contains("min_bytes"));
  CHECK_FALSE(listed[0].contains("min_write_responses"));
  CHECK_FALSE(listed[0].contains("removed"));
  CHECK(listed[1].at("buffer") == nlohmann::json{{"admission", "reserve_before_request"},
                                                 {"release", "after_awaited_transfer"}});
  CHECK(listed[1].at("min_bytes") == 1024);
  CHECK(listed[1].at("min_write_responses") == 1);
  const auto &nodes = file.at("nodes");
  const auto kind = [&](const nlohmann::json &index) {
    return nodes[index.get<std::size_t>()].at("kind").get<std::string>();
  };
  // The removed wait ends at the response, the edge that stands for it at the request.
  CHECK(kind(listed[1].at("removed")[0]) == "endpoint.target.rsp");
  CHECK(kind(listed[1].at("removed")[1]) == "endpoint.source.rsp");
  CHECK(kind(listed[1].at("edge")[0]) == "endpoint.target.rsp");
  CHECK(kind(listed[1].at("edge")[1]) == "endpoint.source.req");
  const auto has = [&](const nlohmann::json &pair) {
    return std::ranges::find(file.at("edges"), nlohmann::json{pair[0], pair[1], "external_wait",
                                                              0}) != file.at("edges").end();
  };
  CHECK(has(listed[1].at("edge")));
  CHECK_FALSE(has(listed[1].at("removed")));
  // Only the request wait withdraws an assumption.
  CHECK(file.at("completion").at("unmet").size() == 1);
  CHECK(file.at("completion").at("unmet")[0].at("subject") == "target/bridge_in");
}

TEST_CASE("Joint R and B reservation removes an atomic wait on a shared response link",
          "[external-components]") {
  Bridge b{.shared = true, .components = component(response_wait), .atomic = true};
  const auto unbuffered = rejected_yaml(bridge_text(b));
  REQUIRE(unbuffered.size() == 1);
  CHECK(unbuffered.front().code == "NCL_COMPONENT_WAIT_CYCLE");

  b.components = component(response_wait.substr(0, response_wait.size() - 1) +
                           ", buffer: {admission: reserve_b_only, "
                           "release: after_awaited_transfer}}");
  const auto only_b = config::parse(bridge_text(b), "bridged");
  REQUIRE_FALSE(only_b);
  CHECK(only_b.diagnostics().front().code == "NCL_SCHEMA_TYPE");
  CHECK(only_b.diagnostics().front().field == "external_components[0].waits[0].buffer.admission");

  b.components = component(buffered_wait);
  const auto files = generate(parsed(bridge_text(b)).definition);
  INFO((files ? std::string() : files.diagnostics().front().message));
  REQUIRE(files);
  const auto artifact = std::ranges::find_if(
      files.value(), [](const Artifact &a) { return a.path.ends_with(".dependency.json"); });
  REQUIRE(artifact != files.value().end());
  const auto file = nlohmann::json::parse(artifact->text);
  const auto &wait = file.at("external_components")[0].at("waits")[0];
  CHECK(wait.at("min_bytes") == 1024);
  CHECK(wait.at("min_write_responses") == 1);
  const auto &edge = wait.at("edge");
  const auto &removed = wait.at("removed");
  const auto &nodes = file.at("nodes");
  CHECK(removed[0] == edge[0]);
  CHECK(nodes.at(edge[0].get<std::size_t>()).at("kind") == "endpoint.target.rsp");
  CHECK(nodes.at(edge[1].get<std::size_t>()).at("kind") == "endpoint.source.req");
  CHECK(nodes.at(removed[1].get<std::size_t>()).at("kind") == "endpoint.source.rsp");
  const auto has_wait = [&](const nlohmann::json &pair) {
    return std::ranges::find(file.at("edges"), nlohmann::json{pair[0], pair[1], "external_wait",
                                                              0}) != file.at("edges").end();
  };
  CHECK(has_wait(edge));
  CHECK_FALSE(has_wait(removed));
  CHECK(file.at("completion").at("unmet").empty());
}

TEST_CASE("Buffered waits state read byte and write response room from the initiator port",
          "[external-components]") {
  using Room = std::pair<std::uint64_t, std::uint64_t>;
  const auto room_of = [&](const std::string &bridge_out_spec,
                           const std::string &bridge_in_spec =
                               "{name: bridge_in, clock_domain: main, protocol: axi4, "
                               "data_width: 32, attributes: amba, id_width: 4, len_width: 8, "
                               "mappings: [{base: '0x0', size: '0x10000'}]}",
                           const std::string &mem_spec =
                               "{name: mem, clock_domain: main, protocol: axi4, data_width: "
                               "32, attributes: amba, id_width: 4, len_width: 8, mappings: "
                               "[{base: '0x10000', size: '0x10000'}]}",
                           const std::string &extra = "") -> Room {
    const std::string yaml =
        "schema_version: 10\nname: sized\naddress_width: 32\n"
        "reset_ports: [{name: reset_n}]\ntest_ports: [{name: test}]\n"
        "clock_domains: [{name: main, clock_port: clk_main, reset_port: reset_n, test_port: "
        "test}]\n" +
        extra +
        "initiators:\n"
        "  - {name: cpu, clock_domain: main, protocol: axi4, data_width: 32, id_width: 2, "
        "len_width: 8}\n"
        "  - " +
        bridge_out_spec + "\ntargets:\n  - " + bridge_in_spec + "\n  - " + mem_spec +
        "\nconnectivity:\n  cpu: [bridge_in]\n  bridge_out: [mem]\n"
        "external_components:\n  - " +
        component(buffered_wait) + "\noutput: {backend: verilog, language: verilog_2001}\n";
    INFO(bridge_out_spec);
    const auto def = parsed(yaml);
    const auto files = generate(def.definition);
    INFO((files ? std::string() : files.diagnostics().front().message));
    REQUIRE(files);
    const auto dep = std::ranges::find_if(
        files.value(), [](const Artifact &a) { return a.path.ends_with(".dependency.json"); });
    REQUIRE(dep != files.value().end());
    const auto wait = nlohmann::json::parse(dep->text).at("external_components")[0].at("waits")[0];
    REQUIRE(wait.contains("min_bytes"));
    REQUIRE(wait.contains("min_write_responses"));
    return {wait.at("min_bytes").get<std::uint64_t>(),
            wait.at("min_write_responses").get<std::uint64_t>()};
  };

  // Downsizing bridge: 64-bit target bridge_in and 32-bit initiator bridge_out must use the
  // initiator width (1024), not the target width (2048).
  const std::string target_64 =
      "{name: bridge_in, clock_domain: main, protocol: axi4, data_width: 64, attributes: amba, "
      "id_width: 4, len_width: 8, mappings: [{base: '0x0', size: '0x10000'}]}";
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: axi4, data_width: 32, "
                "id_width: 2, len_width: 8}",
                target_64) == Room{1024, 1});
  // Upsizing bridge: 32-bit target bridge_in and 64-bit initiator bridge_out uses 64-bit width.
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: axi4, data_width: 64, "
                "id_width: 2, len_width: 8}") == Room{2048, 1});

  // Full AXI protocols: 2^len_bits beats bounded by the 4 KiB AXI boundary, plus one B entry.
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: axi4, data_width: 32, "
                "id_width: 2, len_width: 4}") == Room{64, 1});
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: axi4, data_width: 128, "
                "id_width: 2, len_width: 8}") == Room{4096, 1});
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: axi4, data_width: 256, "
                "id_width: 2, len_width: 8}") == Room{4096, 1});
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: axi3, data_width: 32, "
                "id_width: 2, len_width: 4}") == Room{64, 1});
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: axi3, data_width: 64, "
                "id_width: 2, len_width: 4}") == Room{128, 1});
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: axi5, data_width: 64, "
                "id_width: 2, len_width: 8}") == Room{2048, 1});
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: ace5_lite, data_width: 64, "
                "id_width: 2, len_width: 8}") == Room{2048, 1});

  // Single-beat protocols: one beat of the initiator port width, plus one write response entry.
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: axi4_lite, data_width: 32}") ==
        Room{4, 1});
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: axi4_lite, data_width: 64}") ==
        Room{8, 1});
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: apb4, data_width: 8}") ==
        Room{1, 1});
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: apb4, data_width: 16}") ==
        Room{2, 1});
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: apb4, data_width: 32}") ==
        Room{4, 1});
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: wishbone, data_width: 32, "
                "address_unit: byte, cycles: classic}") == Room{4, 1});
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: wishbone, data_width: 64, "
                "address_unit: byte, cycles: pipelined}") == Room{8, 1});

  // AHB-Lite and AHB5: up to 16 beats of port width (bounded by 1 KiB), plus one write response.
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: ahb_lite, data_width: 32}") ==
        Room{64, 1});
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: ahb5, data_width: 64}") ==
        Room{128, 1});

  // TileLink: one beat for TL-UL, max_transfer_bytes for TL-UH, plus one write response entry.
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: tl_ul, data_width: 32}") ==
        Room{4, 1});
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: tl_uh, data_width: 32, "
                "max_transfer_bytes: 256, size_width: 4}") == Room{256, 1});

  // One-direction AXI initiators: write_only requires one B entry (no read payload), and
  // read_only requires read payload room (no write responses).
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: axi4, data_width: 32, "
                "id_width: 2, len_width: 8, access: write_only}") == Room{0, 1});
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: axi4_lite, data_width: 32, "
                "access: write_only}") == Room{0, 1});
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: axi4, data_width: 32, "
                "id_width: 2, len_width: 8, access: read_only}") == Room{1024, 0});
  CHECK(room_of("{name: bridge_out, clock_domain: main, protocol: axi4_lite, data_width: 32, "
                "access: read_only}") == Room{4, 0});
}

TEST_CASE("A buffer is accepted on an initiator's response only", "[external-components]") {
  const std::string buffer = ", buffer: {admission: reserve_before_request, "
                             "release: after_awaited_transfer}}";
  const std::string message = "A buffer takes the wait off an initiator's response only: the "
                              "component causes each response there and can reserve room for it";
  for (const std::string channel :
       {"{target: bridge_in, direction: request}", "{target: bridge_in, direction: response}"}) {
    const auto d =
        rejected(component("{channel: " + channel +
                           ", waits_for: {initiator: bridge_out, direction: request}" + buffer));
    CHECK(d.code == "NCL_EXTERNAL_COMPONENT");
    CHECK(d.field == "external_components[0].waits[0].buffer");
    CHECK(d.message == message);
    CHECK(d.location);
  }
  const auto request = rejected(component("{channel: {initiator: bridge_out, direction: request}, "
                                          "waits_for: {target: bridge_in, direction: response}" +
                                          buffer));
  CHECK(request.field == "external_components[0].waits[0].buffer");
  CHECK(request.message == message);
  // The same two channels with and without a buffer are one wait stated twice.
  const auto twice = rejected(component(response_wait + ", " + buffered_wait));
  CHECK(twice.field == "external_components[0].waits[1]");
  CHECK(twice.message == "The wait is declared twice");
  // A C++ definition with a rule outside the enumerations.
  Bridge b;
  b.components = component(buffered_wait);
  auto definition = parsed(bridge_text(b)).definition;
  definition.external_components.front().waits.front().buffer->release =
      static_cast<BufferRelease>(3);
  const auto status = validate(definition);
  REQUIRE_FALSE(status);
  CHECK(status.diagnostics().front().code == "NCL_EXTERNAL_COMPONENT");
  CHECK(status.diagnostics().front().field == "external_components[0].waits[0].buffer");
  CHECK(status.diagnostics().front().message ==
        "Expected reserve_before_request and after_awaited_transfer");
}

TEST_CASE("The YAML reader takes a buffer with both rules written out", "[external-components]") {
  struct Case {
    std::string buffer, code, field;
  };
  const std::string at = "external_components[0].waits[0].buffer";
  const std::vector<Case> cases{
      {"{admission: reserve_before_request}", "NCL_SCHEMA_MISSING_FIELD", at + ".release"},
      {"{release: after_awaited_transfer}", "NCL_SCHEMA_MISSING_FIELD", at + ".admission"},
      {"{admission: always, release: after_awaited_transfer}", "NCL_SCHEMA_TYPE",
       at + ".admission"},
      {"{admission: reserve_before_request, release: at_once}", "NCL_SCHEMA_TYPE", at + ".release"},
      {"{admission: reserve_before_request, release: after_awaited_transfer, words: 4}",
       "NCL_SCHEMA_UNKNOWN_FIELD", at + ".words"},
      {"whole_response", "NCL_SCHEMA_TYPE", at},
  };
  for (const auto &x : cases) {
    INFO(x.buffer);
    Bridge b;
    b.components = component(response_wait.substr(0, response_wait.size() - 1) +
                             ", buffer: " + x.buffer + "}");
    const auto result = config::parse(bridge_text(b), "bridged");
    REQUIRE_FALSE(result);
    CHECK(result.diagnostics().front().code == x.code);
    CHECK(result.diagnostics().front().field == x.field);
    CHECK(result.diagnostics().front().location);
  }
}

TEST_CASE("The declarations change the dependency file only", "[external-components]") {
  Bridge b;
  b.components = component(request_wait + ", " + response_wait);
  const auto with = generate(parsed(bridge_text(b)).definition);
  b.components.clear();
  const auto without = generate(parsed(bridge_text(b)).definition);
  REQUIRE(with);
  REQUIRE(without);
  REQUIRE(with.value().size() == without.value().size());
  for (std::size_t i = 0; i < with.value().size(); ++i) {
    const auto &a = with.value()[i], &plain = without.value()[i];
    CHECK(a.path == plain.path);
    const bool dependency = a.path.ends_with(".dependency.json");
    CHECK((a.text == plain.text) == !dependency);
    if (!dependency)
      continue;
    CHECK(plain.text.find("external_components") == std::string::npos);
    const auto file = nlohmann::json::parse(a.text);
    const auto &nodes = file.at("nodes");
    const auto &listed = file.at("external_components");
    REQUIRE(listed.size() == 1);
    CHECK(listed[0].at("name") == "bridge");
    CHECK(listed[0].at("initiators") == nlohmann::json{"bridge_out"});
    CHECK(listed[0].at("targets") == nlohmann::json{"bridge_in"});
    const auto &waits = listed[0].at("waits");
    REQUIRE(waits.size() == 2);
    CHECK(waits[0].at("channel") ==
          nlohmann::json{{"target", "bridge_in"}, {"direction", "request"}});
    CHECK(waits[1].at("waits_for") ==
          nlohmann::json{{"target", "bridge_in"}, {"direction", "response"}});
    // Each wait names an external_wait edge of the file, from the awaited channel to the waiting
    // one.
    for (const auto &wait : waits) {
      const auto from = wait.at("edge")[0].get<std::size_t>();
      const auto to = wait.at("edge")[1].get<std::size_t>();
      CHECK(std::ranges::find(file.at("edges"), nlohmann::json{from, to, "external_wait", 0}) !=
            file.at("edges").end());
      const bool request = wait.at("channel").at("direction") == "request";
      CHECK(nodes[to].at("kind") == (request ? "endpoint.target.req" : "endpoint.source.rsp"));
      CHECK(nodes[from].at("kind") == (request ? "endpoint.source.req" : "endpoint.target.rsp"));
    }
    CHECK(file.at("completion").at("applies") == false);
    CHECK(file.at("result").at("status") == "no_cycle");
  }
}

TEST_CASE("External component checks name the declaration that fails", "[external-components]") {
  struct Case {
    std::string components, code, field, message;
  };
  const std::string bridge = "External component bridge has ";
  const std::vector<Case> cases{
      {component(request_wait, "initiators: [bridge_out, dma], targets: [bridge_in]"),
       "NCL_EXTERNAL_COMPONENT", "external_components[0].initiators[1]", "No initiator dma"},
      {component(request_wait, "initiators: [bridge_out], targets: [bridge_in, rom]"),
       "NCL_EXTERNAL_COMPONENT", "external_components[0].targets[1]", "No target rom"},
      // An initiator's name is not a target's name.
      {component(request_wait, "initiators: [bridge_out], targets: [cpu]"),
       "NCL_EXTERNAL_COMPONENT", "external_components[0].targets[0]", "No target cpu"},
      {component(request_wait, "initiators: [bridge_out, bridge_out], targets: [bridge_in]"),
       "NCL_EXTERNAL_COMPONENT", "external_components[0].initiators[1]",
       bridge + "the initiator bridge_out already"},
      {component(request_wait) + "\n  - {name: other, initiators: [cpu], targets: [bridge_in]}",
       "NCL_EXTERNAL_COMPONENT", "external_components[1].targets[0]",
       bridge + "the target bridge_in already"},
      {component("", "targets: [bridge_in]"), "NCL_EXTERNAL_COMPONENT", "external_components[0]",
       "An external component has two or more endpoints"},
      {component(request_wait) + "\n  - {name: bridge, initiators: [cpu], targets: [mem]}",
       "NCL_NAME_COLLISION", "external_components[1].name", "Duplicate external component name"},
      {"{name: module, initiators: [bridge_out], targets: [bridge_in]}", "NCL_NAME_INVALID",
       "external_components[0].name", "module is a Verilog-2001 keyword"},
      {component("{channel: {target: mem, direction: request}, "
                 "waits_for: {initiator: bridge_out, direction: request}}"),
       "NCL_EXTERNAL_COMPONENT", "external_components[0].waits[0].channel",
       bridge + "no target mem"},
      {component("{channel: {target: bridge_in, direction: request}, "
                 "waits_for: {initiator: cpu, direction: request}}"),
       "NCL_EXTERNAL_COMPONENT", "external_components[0].waits[0].waits_for",
       bridge + "no initiator cpu"},
      // The role is part of the name: bridge_in is a target of the component, not an initiator.
      {component("{channel: {initiator: bridge_in, direction: request}, "
                 "waits_for: {initiator: bridge_out, direction: request}}"),
       "NCL_EXTERNAL_COMPONENT", "external_components[0].waits[0].channel",
       bridge + "no initiator bridge_in"},
      {component("{channel: {target: bridge_in, direction: request}, "
                 "waits_for: {target: bridge_in, direction: response}}"),
       "NCL_EXTERNAL_COMPONENT", "external_components[0].waits[0]",
       "A wait is between two endpoints: the waits inside one endpoint are those of its "
       "protocol"},
      {component("{channel: {target: bridge_in, direction: response}, "
                 "waits_for: {initiator: bridge_out, direction: response}}"),
       "NCL_EXTERNAL_COMPONENT", "external_components[0].waits[0].waits_for",
       "A wait is for an initiator's request or a target's response, which the network takes "
       "from the component; a wait for a delivery is not supported"},
      {component(response_wait + ", " + request_wait + ", " + response_wait),
       "NCL_EXTERNAL_COMPONENT", "external_components[0].waits[2]", "The wait is declared twice"},
  };
  for (const auto &x : cases) {
    INFO(x.components);
    const auto d = rejected(x.components);
    CHECK(d.code == x.code);
    CHECK(d.field == x.field);
    CHECK(d.message == x.message);
    // The declaration is on the line after `external_components:`, or on the next one.
    REQUIRE(d.location);
    CHECK(d.location->label == "bridged");
    const auto first =
        static_cast<unsigned>(std::ranges::count(bridge_text(Bridge{.components = ""}), '\n'));
    CHECK(d.location->line == first + (x.field.starts_with("external_components[1]") ? 2U : 1U));
  }
}

TEST_CASE("A delivery wait is rejected for both receiving channels", "[external-components]") {
  // A target's request and an initiator's response are deliveries of the network.
  for (const auto *awaited : {"{target: bridge_in, direction: request}",
                              "{initiator: bridge_out, direction: response}"}) {
    const bool target = std::string(awaited).starts_with("{target");
    const auto d = rejected(component(std::string("{channel: ") +
                                      (target ? "{initiator: bridge_out, direction: request}"
                                              : "{target: bridge_in, direction: response}") +
                                      ", waits_for: " + awaited + "}"));
    CHECK(d.code == "NCL_EXTERNAL_COMPONENT");
    CHECK(d.field == "external_components[0].waits[0].waits_for");
  }
}

TEST_CASE("The register window of the network belongs to no external component",
          "[external-components]") {
  const std::string text =
      "schema_version: 10\nname: logged\naddress_width: 32\nreset_ports: [{name: reset_n}]\n"
      "test_ports: [{name: test}]\n"
      "clock_domains: [{name: main, clock_port: clk, reset_port: reset_n, test_port: test}]\n"
      "initiators:\n  - {name: cfg, clock_domain: main, protocol: apb4, data_width: 32}\n"
      "  - {name: data, clock_domain: main, protocol: apb4, data_width: 32}\n"
      "targets:\n  - {name: ram, clock_domain: main, protocol: apb4, data_width: 32, "
      "attributes: amba, mappings: [{base: '0x0', size: '0x1000'}]}\n"
      "error_logging:\n  registers: {name: csr, base: '0x100000', size: '0x100000', "
      "clock_domain: main}\n  logs:\n    - {name: errors, watch: [ram]}\n"
      "connectivity:\n  cfg: [csr]\n  data: [ram]\n"
      "external_components:\n  - {name: monitor, initiators: [cfg], targets: [COMPONENT_TARGET]}\n"
      "output: {backend: verilog, language: verilog_2001}\n";
  const auto with = [&](const std::string &target) {
    auto yaml = text;
    yaml.replace(yaml.find("COMPONENT_TARGET"), 16, target);
    const auto definition = parsed(yaml);
    return validate(definition.definition, definition.options, &definition.sources);
  };
  CHECK(with("ram"));
  const auto status = with("csr");
  REQUIRE_FALSE(status);
  const auto &d = status.diagnostics().front();
  CHECK(d.code == "NCL_EXTERNAL_COMPONENT");
  CHECK(d.field == "external_components[0].targets[0]");
  CHECK(d.message == "Target csr is the register window of the network");
  REQUIRE(d.location);
  CHECK(d.location->line == 20);
}

TEST_CASE("A C++ definition with a value outside an enumeration is rejected",
          "[external-components]") {
  auto definition = parsed(bridge_text(Bridge{})).definition;
  auto &wait = definition.external_components.front().waits.front();
  wait.waits_for.direction = static_cast<ChannelDirection>(7);
  auto status = validate(definition);
  REQUIRE_FALSE(status);
  CHECK(status.diagnostics().front().code == "NCL_EXTERNAL_COMPONENT");
  CHECK(status.diagnostics().front().field == "external_components[0].waits[0].waits_for");
  wait.waits_for.direction = ChannelDirection::Request;
  wait.channel.role = static_cast<EndpointRole>(2);
  status = validate(definition);
  REQUIRE_FALSE(status);
  CHECK(status.diagnostics().front().field == "external_components[0].waits[0].channel");
}

TEST_CASE("The YAML reader rejects a malformed external component", "[external-components]") {
  struct Case {
    std::string components, code, field;
  };
  const std::vector<Case> cases{
      {component("{channel: {target: bridge_in, initiator: cpu, direction: request}, "
                 "waits_for: {initiator: bridge_out, direction: request}}"),
       "NCL_EXTERNAL_COMPONENT", "external_components[0].waits[0].channel"},
      {component("{channel: {direction: request}, "
                 "waits_for: {initiator: bridge_out, direction: request}}"),
       "NCL_EXTERNAL_COMPONENT", "external_components[0].waits[0].channel"},
      {component("{channel: {target: bridge_in, direction: both}, "
                 "waits_for: {initiator: bridge_out, direction: request}}"),
       "NCL_SCHEMA_TYPE", "external_components[0].waits[0].channel.direction"},
      {component("{channel: {target: bridge_in}, "
                 "waits_for: {initiator: bridge_out, direction: request}}"),
       "NCL_SCHEMA_MISSING_FIELD", "external_components[0].waits[0].channel.direction"},
      {component("{channel: {target: bridge_in, direction: request}}"), "NCL_SCHEMA_MISSING_FIELD",
       "external_components[0].waits[0].waits_for"},
      {component(request_wait.substr(0, request_wait.size() - 1) + ", until: reset}"),
       "NCL_SCHEMA_UNKNOWN_FIELD", "external_components[0].waits[0].until"},
      {"{name: bridge, endpoints: [bridge_in]}", "NCL_SCHEMA_UNKNOWN_FIELD",
       "external_components[0].endpoints"},
      {"{initiators: [bridge_out], targets: [bridge_in]}", "NCL_SCHEMA_MISSING_FIELD",
       "external_components[0].name"},
      {"{name: bridge, initiators: bridge_out, targets: [bridge_in]}", "NCL_SCHEMA_TYPE",
       "external_components[0].initiators"},
  };
  for (const auto &x : cases) {
    INFO(x.components);
    Bridge b;
    b.components = x.components;
    const auto result = config::parse(bridge_text(b), "bridged");
    REQUIRE_FALSE(result);
    CHECK(result.diagnostics().front().code == x.code);
    CHECK(result.diagnostics().front().field == x.field);
    CHECK(result.diagnostics().front().location);
  }
}
