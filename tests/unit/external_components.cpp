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
    y << "  - {name: " << name << ", clock_domain: main, protocol: axi4, data_width: 32, "
      << "id_width: 2, len_width: 8}\n";
  y << "targets:\n";
  unsigned base = 0;
  for (const auto *name : {"bridge_in", "mem"})
    y << "  - {name: " << name << ", clock_domain: main, protocol: axi4, data_width: 32, "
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
  const auto plan = plan_of(b);
  REQUIRE(plan.dependency_report.findings.size() == 1);
  const auto &finding = plan.dependency_report.findings.front();
  CHECK(finding.level == "endpoint");
  CHECK(std::ranges::find(finding.rules, DependencyRule::External) != finding.rules.end());
  CHECK(std::ranges::all_of(plan.dependency.nodes, [](const auto &n) { return n.rank == 0; }));
  // The routes alone have no cycle.
  b.components.clear();
  CHECK(plan_of(b).dependency_report.findings.empty());
}

TEST_CASE("A declared wait closes a cycle through a shared link", "[external-components]") {
  Bridge b;
  b.shared = true;
  const auto plan = plan_of(b);
  const auto &g = plan.dependency;
  REQUIRE(plan.dependency_report.findings.size() == 1);
  const auto &finding = plan.dependency_report.findings.front();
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
  const auto response = plan_of(b);
  REQUIRE(response.dependency_report.findings.size() == 1);
  const auto &cycle = response.dependency_report.findings.front().cycle;
  CHECK(std::ranges::find(cycle, node_of(response.dependency, "endpoint.link",
                                         "rsp/rsp_node0>rsp_node1")) != cycle.end());
  // Either change removes it: no declaration, or routes without a common link.
  b.components.clear();
  CHECK(plan_of(b).dependency_report.findings.empty());
  CHECK(plan_of(Bridge{}).dependency_report.findings.empty());
}

TEST_CASE("The report of a declared cycle names the routes and the declaration of each wait",
          "[external-components]") {
  Bridge b;
  b.shared = true;
  const auto plan = plan_of(b);
  REQUIRE(plan.dependency_report.findings.size() == 1);
  const auto lines =
      dependency_explanation(plan.dependency, plan.dependency_report.findings.front());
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
  CHECK(lines == expected);
  // The response side names response routes, the initiator first.
  b.components = component(response_wait);
  const auto response = plan_of(b);
  REQUIRE(response.dependency_report.findings.size() == 1);
  const auto answer =
      dependency_explanation(response.dependency, response.dependency_report.findings.front());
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
  const auto direct = plan_of(loop);
  REQUIRE(direct.dependency_report.findings.size() == 1);
  CHECK(dependency_explanation(direct.dependency, direct.dependency_report.findings.front()) ==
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

TEST_CASE("A wait of a declared cycle lists eight routes and counts the others",
          "[external-components]") {
  Bridge b;
  b.shared = true;
  b.more = 9;
  const auto plan = plan_of(b);
  REQUIRE(plan.dependency_report.findings.size() == 1);
  const auto lines =
      dependency_explanation(plan.dependency, plan.dependency_report.findings.front());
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
}

TEST_CASE("The read lane of a mixed link is named for reads", "[external-components]") {
  // The shared request link qa to qb has a read lane and a write lane. The report shows the
  // write lane, which comes first; the same cycle through the read lane names that lane.
  Bridge b;
  b.shared = true;
  auto text = bridge_text(b);
  const std::string link = "links: [{from: qa, to: qb}]";
  text.replace(text.find(link), link.size(), "links: [{from: qa, to: qb, read_write: separate}]");
  auto plan = build_network_plan(parsed(text).definition);
  REQUIRE(plan);
  const auto &g = plan.value().dependency;
  const auto &findings = plan.value().dependency_report.findings;
  const auto declared = std::ranges::find(findings, "endpoint", &DependencyFinding::level);
  REQUIRE(declared != findings.end());
  auto finding = *declared;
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
  b.shared = true;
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
