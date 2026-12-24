#pragma once
#include "nocloom/definition.hpp"
#include "nocloom/result.hpp"
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace nocloom::detail {
struct NetworkPlan;
// The dependency graph of a network plan (docs/outputs.md#dependency-graph). An edge from -> to
// means a stalled or occupied from can stall to: blocker to blocked. The rules and node kinds name
// the waits of the generated hardware; the rule table in dependency_graph.cpp states each one.
enum class DependencyRule : std::uint8_t {
  RequestPath,          // endpoint: each hop on a request path blocks the hop before it
  ResponsePath,         // endpoint: each hop on a response path blocks the hop before it
  ResponseBlocksAccept, // endpoint: target response blocks new request acceptance
  External,             // endpoint: a dependency outside the network
  Contention,           // M1: another input holds the output
  Downstream,           // M2: the next stage does not take the word
  Continuation,         // M3: the holder's next word cannot come
  QueueOrder,           // M4: a target's next word waits behind its front word
  PoolWait,             // M6: a target takes a request while it has room
  SourceData,           // M7: a request grant waits for the source's write data
  SourceUnit,           // M8, M9, M10: a source head waits for a unit or an ID entry
  ReturnStage,          // M11, M12, M13: a source takes a response word
  MergeOrder,           // M14: a merge takes one read at a time
  Occupancy,            // M15: a stage waits for the one after it
  Environment,          // M16: a wait on what is outside the network
  StoredRequest,        // M17: occupied replay descriptors keep a full pool from accepting a head
  StoredWord,           // M18: a stored word's beats keep the target's next word and B waiting
  Escape,               // a test's alternative to another edge of one group
};
struct DependencyRuleInfo {
  std::string_view id, name, level;
};
const DependencyRuleInfo &dependency_rule(DependencyRule rule);

struct DependencyNode {
  std::string kind, key, component, domain, binding;
  unsigned rank = 0;
  bool operator==(const DependencyNode &) const = default;
};
struct DependencyEdge {
  std::uint32_t from = 0, to = 0;
  DependencyRule rule = DependencyRule::Environment;
  // Zero stands alone. Edges of one nonzero group are alternatives: any one of them is enough.
  std::uint32_t group = 0;
  bool operator==(const DependencyEdge &) const = default;
};
// A relation left out of the graph: the rule that excludes it, the object, the edges it would
// have added, and the liveness shape (tests/run_liveness_formal.py) that checks the exclusion.
struct DependencyExclusion {
  std::string rule, subject;
  std::uint64_t edges = 0;
  std::string liveness;
  bool operator==(const DependencyExclusion &) const = default;
};
// The transport tables of the Lean model (formal/lean/GenericNoC/Wormhole.lean): routes (slot,
// destination, output), nexts and pools (output, slot), the holds (slot and destination, or output
// and slot, with a node), the capacities and the names of the numbers. Absent, with the reason,
// where the model cannot state the network.
struct DependencyModel {
  bool present = false;
  std::string omitted;
  std::vector<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>> routes, heads, grants;
  std::vector<std::tuple<std::uint32_t, std::uint32_t>> nexts, may_hold, answers, ahead;
  std::vector<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>> pools;
  std::vector<std::uint32_t> endpoints, contig, cross, bound;
  // Per output, in input order: output, input slot, before, after, other.
  std::vector<std::array<std::uint32_t, 5>> contention;
  std::vector<std::pair<std::uint32_t, std::string>> slots, outputs, destinations;
  // Per slot, the words it holds (caps); per target response slot, the contexts (pool_caps).
  std::vector<std::pair<std::uint32_t, unsigned>> caps, pool_caps;
  bool operator==(const DependencyModel &) const = default;
};
// A clause of the model's run condition `Fair` (formal/lean/GenericNoC/WormholeLive.lean), or the
// model's `room` at an endpoint, that the generated logic or a declared external component does
// not provide, the object that breaks it and why. The model's completion theorems assume every
// one, so one such entry withdraws them for the network.
struct DependencyPremise {
  std::string clause, subject, reason;
  bool operator==(const DependencyPremise &) const = default;
};
// The edge of a declared wait (Definition::external_components): the awaited channel blocks the
// waiting one. component and wait are its positions in the definition. A buffer can move the
// edge to the initiator's request. In that case `removed` is its response node. Buffer capacity
// is given by `min_bytes` for read data and `min_write_responses` for write responses.
struct DeclaredWait {
  std::uint32_t component = 0, wait = 0, from = 0, to = 0;
  std::optional<std::uint32_t> removed = std::nullopt;
  std::optional<std::uint64_t> min_bytes = std::nullopt;
  std::optional<std::uint64_t> min_write_responses = std::nullopt;
  bool operator==(const DeclaredWait &) const = default;
};
// A read that a declared wait of its target can stop part way. One read packet of `source` becomes
// several transfers of `target`, the response returns as one packet, and the packet keeps `node`
// of its response path between two transfers. `declared` indexes DependencyGraph::declared. own:
// only other responses of `source` use the node. limit: a packet limit of the pair can make each
// read packet one transfer.
struct HeldRead {
  std::uint32_t declared = 0, node = 0;
  std::string source, target;
  bool own = false, limit = false;
  bool operator==(const HeldRead &) const = default;
};
// The routes that give an endpoint level edge, by flow pair name. Kept only with declared external
// components, whose cycle report lists them.
struct DependencyCause {
  std::uint32_t from = 0, to = 0;
  std::vector<std::string> routes; // sorted
  bool operator==(const DependencyCause &) const = default;
};
struct DependencyGraph {
  std::vector<DependencyNode> nodes; // sorted by kind, then key
  std::vector<DependencyEdge> edges; // sorted by from, to, rule
  std::vector<DependencyExclusion> excluded;
  DependencyModel model;
  std::vector<DependencyPremise> unmet;      // in clause, then subject order
  std::vector<ExternalComponent> components; // as declared
  std::vector<DeclaredWait> declared;        // by component, then wait
  std::vector<HeldRead> held;                // by declared wait, then node
  std::vector<DependencyCause> causes;       // by from, then to
  // The name a cycle report gives an endpoint level node, by node; with causes only.
  std::vector<std::pair<std::uint32_t, std::string>> shown;
  // Configured switch names by internal switch node ID, for readable hardware cycle notes.
  std::vector<std::pair<std::string, std::string>> node_labels;
  bool operator==(const DependencyGraph &) const = default;
};
// One cycle: its nodes in order, each blocking the next and the last the first, and the rule of
// each of those edges.
struct DependencyFinding {
  std::string level;
  std::vector<std::uint32_t> cycle;
  std::vector<DependencyRule> rules;
  bool operator==(const DependencyFinding &) const = default;
};
struct DependencyReport {
  std::vector<DependencyFinding> findings; // the first of each cycle set, at most a bounded count
  std::uint64_t cycle_sets = 0;
  bool operator==(const DependencyReport &) const = default;
};
// The endpoint level of a dependency graph: endpoint-rule edges and the nodes they touch, using
// the node indices of DependencyGraph::nodes.
struct EndpointView {
  std::vector<std::uint32_t> nodes;
  std::vector<DependencyEdge> edges;
  bool operator==(const EndpointView &) const = default;
};
// One strongly connected cycle set of the endpoint view: the index in DependencyGraph::declared
// of its first declared wait in declaration order (absent if the set holds no declared wait), and
// the shortest cycle through that wait (or through its lowest node).
struct EndpointCycle {
  std::optional<std::size_t> declared_wait = std::nullopt;
  DependencyFinding finding;
  bool operator==(const EndpointCycle &) const = default;
};
struct EndpointViewReport {
  std::vector<EndpointCycle> cycles; // declared sets in declaration order, then any undeclared
  bool operator==(const EndpointViewReport &) const = default;
};
// A node by kind and key, for the facts below.
struct DependencyNodeRef {
  std::string kind, key;
};
struct DependencyRawEdge {
  DependencyNodeRef from, to;
};
// Blocked waits for blocker or for alternative, either will do.
struct DependencyEscape {
  DependencyNodeRef blocked, blocker, alternative;
};
// What the graph takes from outside its routes. Product builds use dependency_facts(plan); the
// lists are empty there, and tests set them for negative controls.
struct DependencyFacts {
  std::vector<bool> segment_ends;       // by source: an interleaving target's cut
  std::vector<bool> reassembles;        // by source: clamp_reassembles
  std::vector<bool> interleaved;        // by target: interleaved_target
  std::vector<DependencyRawEdge> edges; // dependencies outside the network
  std::vector<DependencyEscape> escapes;
  // The declared external components; product builds take them from the definition.
  std::vector<ExternalComponent> components;
};
DependencyFacts dependency_facts(const NetworkPlan &plan);
DependencyGraph build_dependency_graph(const NetworkPlan &plan, const DependencyFacts &facts);
// A graph with nothing stuck also takes its ranks: every edge used rises in rank.
DependencyReport check_dependency_graph(DependencyGraph &graph);
// Extracts the endpoint-level subgraph and asserts closure across its boundary.
EndpointView endpoint_view(const DependencyGraph &graph);
// Checks every strongly connected cycle set of the endpoint view without changing graph ranks.
EndpointViewReport check_endpoint_view(const DependencyGraph &graph);
// What a cycle means and what the user can change, one line each. Zero lists every route.
std::vector<std::string> dependency_explanation(const DependencyGraph &graph,
                                                const DependencyFinding &finding,
                                                std::size_t contributor_limit = 8);
std::string dependency_graph_json(const DependencyGraph &graph, const DependencyReport &report,
                                  std::string_view module, std::string_view generator,
                                  std::string_view rtl_fingerprint,
                                  std::string_view plan_fingerprint);
std::string fnv1a64(std::string_view text);
// Rejects cycles in the endpoint wait view: declared waits produce NCL_COMPONENT_WAIT_CYCLE
// subject to limits, and undeclared view cycles produce NCL_INTERNAL_PLAN.
Status endpoint_view_gate(const DependencyGraph &graph, const EndpointViewReport &report,
                          const ValidationOptions &limits = {});
// Rejects a hardware wait cycle after the separate endpoint view has passed its check.
Status dependency_gate(const DependencyGraph &graph, const DependencyReport &report);
} // namespace nocloom::detail
