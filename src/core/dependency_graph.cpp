#include "dependency_graph.hpp"
#include "diagnostic.hpp"
#include "network_plan.hpp"
#include "network_plan_profiles.hpp"
#include "treadle.hpp"
#include <algorithm>
#include <array>
#include <deque>
#include <iterator>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <stdexcept>
#include <tuple>
#include <unordered_map>

namespace nocloom::detail {
namespace {
constexpr std::size_t finding_limit = 64;
constexpr std::size_t model_endpoint_pairs = 4096;
// Stated in the order of DependencyRule. Each wait reads the code it names.
constexpr std::array<DependencyRuleInfo, 18> rule_table{{
    // Endpoint level: path hops propagate backpressure, target response blocks acceptance,
    // and external waits come from outside the network.
    {"request_path", "request.path", "endpoint"},
    {"response_path", "response.path", "endpoint"},
    {"response_blocks_accept", "response.blocks_accept", "endpoint"},
    {"external_wait", "external", "endpoint"},
    // treadle.cpp lower_output: a grant holds its output from win to tail; graph_merge's mux.
    {"M1", "grant.contention", "micro"},
    {"M2", "grant.downstream", "micro"},
    // A response grant releases at last or cut (graph_merge): without cut it needs the next word.
    {"M3", "grant.continuation", "micro"},
    // axi4_outlet.hpp interleave: one response register takes one word at a time.
    {"M4", "target.queue_order", "micro"},
    // axi4_outlet.cpp pool.read_ok, pool.write_ok: normal completion or silent timeout reclamation
    // can release capacity.
    {"M6", "target.pool", "micro"},
    {"M7", "source.write_data", "micro"},
    // exchange_composition.cpp rejoin_requests, pool_answers.
    {"M8", "source.unit", "micro"},
    // The staging of a source's engine and its width clamp's gather.
    {"M11", "source.return", "micro"},
    {"M14", "merge.order", "micro"},
    {"M15", "stage.occupancy", "micro"},
    {"M16", "environment", "micro"},
    // A descriptor retains its replay slot through the final accepted response.
    // The pool waits only when its descriptors are occupied. The shared return stage
    // and the outlet's RREADY and B wait while saved beats drain.
    {"M17", "merge.replay_capacity", "micro"},
    {"M18", "merge.stored_word", "micro"},
    {"E0", "escape", "micro"},
}};
// Where a kind's nodes are outside the network: no input of their own, an assumption of liveness.
constexpr std::array<std::pair<std::string_view, std::string_view>, 6> assumptions{{
    {"env.consumer", "F1"},
    {"env.source_data", "F2"},
    {"env.target_request", "F3"},
    {"env.target_response", "F4"},
    // A log bank target's serial path: its bank's bus is always done and one packet is on it.
    {"env.bank_done", "F5"},
    {"env.logger_wait", "F6"},
}};
std::string_view assumption_of(std::string_view kind) {
  const auto it = std::ranges::find(assumptions, kind, [](const auto &a) { return a.first; });
  return it == assumptions.end() ? std::string_view{} : it->second;
}
// The clauses of `Fair` that the generated logic itself breaks. Arbitration: a waiting head must be
// granted (arb_fair), which only the bounded policies guarantee (treadle::service); scheduling
// levels serve the highest inherited level first, so a lower one can wait forever behind any
// policy; each source that sets a level is named. Answers: a target that times out with
// on_expiry: report never answers its open or later work, so a context it holds never frees
// (pool_fair) and a transaction waiting on it never gets its words (answer); a TL-UH or
// multi-context TL-UL target keeps taking normal completions after expiry. With separate read and
// write paths an output has a write arbiter and a read arbiter: the read one is the subject with
// the suffix /read.
std::vector<DependencyPremise> unmet_premises(const NetworkPlan &plan) {
  std::vector<DependencyPremise> out;
  const auto read_arbiter = [&](const std::string &key, bool response) {
    return plan.exchange.separate() ? key.starts_with(graph_scope(response, Carried::Reads))
                                    : plan.exchange.mixed && key.ends_with("/read");
  };
  for (const auto &[key, a] : plan.arbiters)
    if (!treadle::service(a.spec.policy, static_cast<unsigned>(a.candidates.size())).structural)
      out.push_back(
          {"arb_fair",
           path_lane(std::string(a.response ? "response/" : "request/") +
                         plan.label("node/" + a.node).substr(5) + ">" + plan.label(a.output),
                     read_arbiter(key, a.response)),
           std::string(treadle::policy_name(a.spec.policy)) + "_has_no_wait_bound"});
  // As the map's arbitration contract: with levels there is no global wait bound, arbiter or not.
  for (const auto &s : plan.sources)
    if (s.qos.levels.write || s.qos.levels.read || s.qos.picks() || !s.qos.axqos_map.empty())
      out.push_back(
          {"arb_fair", "source/" + s.name, "scheduling_levels_let_lower_levels_wait_forever"});
  // A shaper that holds transfers back drains its rate every cycle and admits a packet whenever
  // its count is at most burst_bytes, whatever the packet's size: a positive rate bounds the wait.
  // At rate zero the count never falls: once it passes burst_bytes, no later transfer starts.
  for (const auto &s : plan.sources)
    if (s.qos.holds() && !s.qos.shaper->bytes_per_1024_cycles.value_or(0) &&
        !s.qos.shaper->bytes_per_32768_cycles.value_or(0))
      out.push_back({"arb_fair", "source/" + s.name, "shaper_without_rate_holds_later_transfers"});
  for (const auto &t : plan.targets)
    if (t.timeout && t.timeout->on_expiry != TimeoutAction::Error && !t.tilelink_packet_outlet())
      for (const char *clause : {"answer", "pool_fair"})
        out.push_back({clause, "target/" + t.name, "timeout_on_expiry_report_never_answers"});
  std::ranges::sort(
      out, {}, [](const DependencyPremise &p) { return std::tie(p.clause, p.subject, p.reason); });
  return out;
}
// A declared wait makes an endpoint assumption depend on the network. A target that can refuse a
// request, or an initiator that can refuse a response, is not the free space the model's `room`
// reads at an endpoint. A target that can keep back a response does not answer by itself, so a
// context it holds may never free. An initiator that starts a request later breaks no clause,
// and so does one whose buffer takes every response.
void declared_premises(DependencyGraph &g) {
  for (const auto &edge : g.declared) {
    const auto &c = g.components[edge.component];
    const auto &wait = c.waits[edge.wait];
    const bool source = wait.channel.role == EndpointRole::Initiator;
    const bool request = wait.channel.direction == ChannelDirection::Request;
    if (edge.removed || (source && request))
      continue;
    const auto subject = (source ? "source/" : "target/") + wait.channel.endpoint;
    const auto reason = "external_component_" + c.name + "_declares_a_wait";
    if (source || request)
      g.unmet.push_back({"room", subject, reason});
    else
      for (const char *clause : {"answer", "pool_fair"})
        g.unmet.push_back({clause, subject, reason});
  }
  std::ranges::sort(g.unmet, {}, [](const DependencyPremise &p) {
    return std::tie(p.clause, p.subject, p.reason);
  });
  g.unmet.erase(std::unique(g.unmet.begin(), g.unmet.end()), g.unmet.end());
}
struct NodeHash {
  std::size_t operator()(const std::pair<std::string, std::string> &k) const {
    return std::hash<std::string>{}(k.first) ^ (std::hash<std::string>{}(k.second) * 31);
  }
};

class DependencyBuilder {
public:
  DependencyBuilder(const NetworkPlan &plan, const DependencyFacts &facts)
      : plan(plan), facts(facts) {
    for (const auto &link : plan.links)
      links.emplace(link.name, &link);
    for (const auto *g : plan.exchange.graphs())
      for (const auto &o : g->outputs) {
        const auto key = g->scope() + o.node + ">" + o.output;
        outputs.emplace(key, &o);
        if (g->graph.separate_nodes.contains(o.node))
          outputs.emplace(path_lane(key, true), &o);
      }
    for (unsigned si = 0; si < plan.sources.size(); ++si)
      sources.emplace(plan.sources[si].name, si);
    answering.resize(plan.sources.size());
    holds_anywhere = std::ranges::find(facts.segment_ends, false) != facts.segment_ends.end() &&
                     std::ranges::any_of(plan.targets, [&](const TargetPlan &t) {
                       return facts.interleaved[plan.target_index(t.name)] && t.outstanding > 1;
                     });
    for (const auto &route : plan.exchange.response.routes)
      answering[source_index(route.exit)].insert(route.entry);
  }
  DependencyGraph run() {
    endpoint_level();
    for (const auto *g : plan.exchange.graphs())
      for (const auto &route : g->routes) {
        walk(route, *g, false);
        if (plan.exchange.mixed)
          walk(route, *g, true);
      }
    joins();
    target_order();
    stored_words();
    endpoint_sides();
    exclusions();
    model_tables();
    apply_facts();
    declared_waits();
    auto g = finish();
    g.unmet = unmet_premises(plan);
    declared_premises(g);
    return g;
  }

private:
  using Key = std::pair<std::string, std::string>;
  const NetworkPlan &plan;
  const DependencyFacts &facts;
  std::unordered_map<std::string, const LinkPlan *> links;
  std::unordered_map<std::string, const SwitchOutputPlan *> outputs;
  std::unordered_map<std::string, unsigned> sources;
  std::unordered_map<Key, std::uint32_t, NodeHash> index;
  std::set<std::string> walked;
  std::vector<std::set<std::string>> answering;
  std::vector<DependencyNode> nodes;
  std::vector<DependencyEdge> edges;
  std::vector<DependencyExclusion> excluded;
  std::uint32_t groups = 0;

  // With separate read and write paths a graph carries one direction: its words have their own
  // source entry, target word and source staging, keyed by the direction after the endpoint.
  bool separate() const { return plan.exchange.separate() || plan.exchange.mixed; }
  std::string endpoint_way(const std::string &name, bool source, const std::string &way) const {
    return plan.exchange.split_endpoint(name, source) ? way : "";
  }
  static std::string carried(const SwitchGraphPlan &g) {
    return g.graph.carried == Carried::Writes  ? "/write"
           : g.graph.carried == Carried::Reads ? "/read"
                                               : "";
  }
  // The scope at the start of a scoped output or link key.
  static std::string scope_of(const std::string &key) { return key.substr(0, key.find('/') + 1); }
  unsigned source_index(const std::string &name) const { return sources.at(name); }
  static std::string tail_way(std::string_view key) {
    if (key.ends_with("/write"))
      return "/write";
    if (key.ends_with("/read"))
      return "/read";
    return {};
  }
  std::uint32_t node(const std::string &kind, const std::string &key, std::string component = {},
                     std::string binding = {}) {
    const auto [at, added] = index.try_emplace({kind, key}, std::uint32_t(nodes.size()));
    if (added) {
      const auto placed = plan.object_domains.find(component);
      nodes.push_back({kind, key, std::move(component),
                       placed != plan.object_domains.end() ? placed->second : plan.domain.name,
                       std::move(binding)});
    } else if (nodes[at->second].binding.empty() && !binding.empty()) {
      nodes[at->second].binding = std::move(binding);
    }
    return at->second;
  }
  void edge(std::uint32_t from, std::uint32_t to, DependencyRule rule) {
    edges.push_back({from, to, rule});
  }
  // Keys of a target's words: an AXI4 target has one response channel, a target with several
  // interfaces one per flow.
  static std::string head_key(const SwitchRoute &route, bool per_flow) {
    return route.entry + (per_flow ? "/flow" + std::to_string(route.target_path.value_or(0)) : "") +
           "/" + route.exit;
  }
  static bool per_flow_target(const TargetPlan &t) {
    return t.protocol != Protocol::Axi4 && t.flows > 1;
  }
  // A source answered by at most one target at a time waits on no grant another target holds at
  // its own output (rule X1): one transfer, or one direction with one AXI ID.
  bool answered_by_two(unsigned si) const {
    const auto &s = plan.sources[si];
    return answering[si].size() > 1 && !s.apb && (s.outstanding > 1 || !s.pooled) &&
           (s.outstanding_ids > 1 || (!s.read_only && !s.write_only));
  }

  // With declared components the cycle report names the routes of each endpoint level edge and
  // gives each of its nodes a name.
  bool reporting() const { return !facts.components.empty(); }
  std::map<std::pair<std::uint32_t, std::uint32_t>, std::set<std::string>> causes;
  std::map<std::uint32_t, std::string> shown;
  void endpoint_edge(std::uint32_t from, std::uint32_t to, DependencyRule rule,
                     const std::vector<std::string> &routes) {
    edge(from, to, rule);
    if (reporting())
      causes[{from, to}].insert(routes.begin(), routes.end());
  }
  // The endpoint level node of one direction of an endpoint.
  std::uint32_t endpoint(bool source, const std::string &name, bool response) {
    const auto at = node(std::string("endpoint.") + (source ? "source" : "target") +
                             (response ? ".rsp" : ".req"),
                         name, (source ? "source/" : "target/") + name);
    if (reporting())
      shown.try_emplace(at, (source ? "initiator " : "target ") + name +
                                (response ? " response" : " request"));
    return at;
  }
  // A link or a switch output of a route, named by its graph and its two ends.
  std::uint32_t path_step(const char *what, const std::string &key, std::string component,
                          const SwitchGraphPlan &g, const std::string &from,
                          const std::string &to) {
    const auto at = node(std::string("endpoint.") + what, key, std::move(component));
    if (reporting())
      shown.try_emplace(at, std::string(carried(g) == "/write"  ? "write "
                                        : carried(g) == "/read" ? "read "
                                                                : "") +
                                (g.graph.response ? "response " : "request ") + what + " " + from +
                                " -> " + to + (key.ends_with("/read") ? " for reads" : ""));
    return at;
  }
  void endpoint_level() {
    for (const auto &route : plan.exchange.request.routes) {
      const auto s = route.entry, t = route.exit;
      const auto routes = reporting() ? flow_pair_names(plan.exchange.request.graph, route)
                                      : std::vector<std::string>{};
      const auto treq = endpoint(false, t, false), trsp = endpoint(false, t, true);
      (void)endpoint(true, s, false);
      (void)endpoint(true, s, true);
      endpoint_edge(trsp, treq, DependencyRule::ResponseBlocksAccept, routes);
    }
    for (const auto *g : plan.exchange.graphs())
      for (const auto &route : g->routes) {
        endpoint_path(route, *g, false);
        if (plan.exchange.mixed)
          endpoint_path(route, *g, true);
      }
  }
  // Each step of a route blocks the step before it.
  void endpoint_path(const SwitchRoute &route, const SwitchGraphPlan &g, bool read) {
    const bool response = g.graph.response;
    const auto rule = response ? DependencyRule::ResponsePath : DependencyRule::RequestPath;
    const auto scope = g.scope();
    const auto routes = reporting() ? flow_pair_names(g.graph, route) : std::vector<std::string>{};
    // A switch by its configured name, for a report; the two ends of a route are endpoints.
    const auto switch_name = [&](const std::string &id) {
      return reporting() ? plan.label("node/" + id).substr(5) : std::string();
    };
    auto previous = endpoint(!response, route.entry, response);
    auto from = route.entry;
    auto from_name = from;
    const bool reads = g.graph.carried != Carried::Writes && (!plan.exchange.mixed || read);
    const bool writes = g.graph.carried != Carried::Reads && (!plan.exchange.mixed || !read);
    const auto use = [&](std::uint32_t at) {
      if (!response)
        return;
      path_users[at].push_back({route.entry, route.exit, reads, writes});
      if (reads)
        read_steps[{route.entry, route.exit}].push_back(at);
    };
    for (std::size_t i = 0; i <= route.nodes.size(); ++i) {
      const bool last = i == route.nodes.size();
      const auto &to = i < route.nodes.size() ? route.nodes[i] : route.exit;
      const auto to_name = last ? to : switch_name(to);
      const auto name = scope + from + ">" + to;
      const auto link = path_step("link", path_lane(name, read && link_named(name).split), {}, g,
                                  from_name, to_name);
      endpoint_edge(link, previous, rule, routes);
      use(link);
      previous = link;
      if (!last) {
        const bool exits = i + 1 == route.nodes.size();
        const auto &next = i + 1 < route.nodes.size() ? route.nodes[i + 1] : route.exit;
        const auto key =
            path_lane(scope + to + ">" + next, read && g.graph.separate_nodes.contains(to));
        const auto step =
            path_step("output", key, scope + to, g, to_name, exits ? next : switch_name(next));
        endpoint_edge(step, previous, rule, routes);
        use(step);
        previous = step;
      }
      from = to;
      from_name = to_name;
    }
    endpoint_edge(endpoint(response, route.exit, response), previous, rule, routes);
  }
  // A link or an output of a response path with the routes through it, and the steps of the read
  // responses of each pair. A graph with mixed links has a pass for writes and one for reads.
  struct PathUser {
    std::string target, source;
    bool reads = false, writes = false;
  };
  std::unordered_map<std::uint32_t, std::vector<PathUser>> path_users;
  std::map<Key, std::vector<std::uint32_t>> read_steps;
  // The bytes that one transfer of a target without bursts always covers. A TL-UH message is
  // naturally aligned, and only a TileLink initiator always sends such reads. An unaligned read
  // takes several messages of one word or more.
  static std::uint64_t transfer_bytes(const SourcePlan &s, const TargetPlan &t) {
    const bool aligned =
        s.external_protocol == Protocol::TlUl || s.external_protocol == Protocol::TlUh;
    if (t.external_protocol == Protocol::TlUh)
      return aligned ? t.tl_max_transfer_bytes : t.data_bits / 8;
    const bool apb = t.external_protocol == Protocol::Apb2 ||
                     t.external_protocol == Protocol::Apb3 ||
                     t.external_protocol == Protocol::Apb4 || t.external_protocol == Protocol::Apb5;
    return (apb ? t.apb_bits : t.data_bits) / 8;
  }
  // Packet limits do not cut a FIXED burst. A target that serves its beats one at a time gets one
  // transfer for each beat. An AHB outlet, also behind TL-UL with one context, keeps the beats of
  // a narrow read that starts inside a word, so one word can take several transfers.
  static bool uncut_beats(const SourcePlan &s, const TargetPlan &t) {
    return full_axi(s.external_protocol) && s.axi_len_bits.value_or(0) != 0 &&
           (t.fixed_single || t.protocol == Protocol::AhbLite);
  }
  // Whether one read packet of a pair can become two or more transfers of its target. A full AXI
  // target takes each packet as one burst. Every other target takes one transfer at a time, and
  // its adapter returns the transfers of a packet as one response packet.
  bool several_transfers(const PairPlan &pair) const {
    const auto &s = plan.sources[pair.source];
    const auto &t = plan.targets[pair.target];
    if (s.write_only || full_axi(t.external_protocol))
      return false;
    if (uncut_beats(s, t))
      return true;
    auto packet = buffer_min_bytes(s);
    if (const auto limits = pair_limits(plan, pair); limits.error.empty()) {
      packet = std::min(packet, limits.max_bytes);
      if (limits.boundary_bytes)
        packet = std::min(packet, limits.boundary_bytes);
    }
    return packet > transfer_bytes(s, t);
  }
  // A response packet keeps every link and output of its path from its first word to its last.
  // The read of several transfers gets its later words only after the target takes and answers
  // the next transfer, so a declared wait of the target also stops what waits behind the packet:
  // a response of another initiator on a shared step, or another response of the same initiator.
  // The same initiator has one only with two requests in flight, a write beside the read where
  // both return on this step, or a read of another ID.
  void held_reads() {
    for (std::uint32_t k = 0; k < declared.size(); ++k) {
      const auto &wait = facts.components[declared[k].component].waits[declared[k].wait];
      if (wait.channel.role != EndpointRole::Target)
        continue;
      const auto &target = wait.channel.endpoint;
      const auto ti = plan.target_index(target);
      for (const auto &pair : plan.pairs) {
        if (pair.target != ti || !several_transfers(pair))
          continue;
        const auto &s = plan.sources[pair.source];
        const auto steps = read_steps.find({target, s.name});
        if (steps == read_steps.end())
          continue;
        const bool ids = full_axi(s.external_protocol) && s.id_bits.value_or(0) != 0;
        const bool limit = full_axi(s.external_protocol) &&
                           s.engine_bits / 8 <= transfer_bytes(s, plan.targets[ti]) &&
                           !uncut_beats(s, plan.targets[ti]);
        for (const auto at : steps->second) {
          bool other = false, own = false;
          for (const auto &user : path_users.at(at)) {
            if (user.target == target)
              continue;
            const auto &u = plan.sources[source_index(user.source)];
            const bool reads = user.reads && !u.write_only, writes = user.writes && !u.read_only;
            if (user.source != s.name)
              other = other || reads || writes;
            else
              own = own || (s.outstanding > 1 && (writes || (reads && ids)));
          }
          if (!other && !own)
            continue;
          edge(declared[k].from, at, DependencyRule::External);
          held_reads_.push_back({k, at, s.name, target, !other, limit});
        }
      }
    }
  }
  std::vector<HeldRead> held_reads_;

  // The stages of a link in flow order, chained toward the word before them; the node a stall
  // enters at, which is `word` itself without stages. When mirror is set (a split source's
  // continuation node), the link's first stage stalls it alongside word.
  std::uint32_t link_stages(const LinkPlan &link, std::uint32_t word,
                            std::optional<std::uint32_t> mirror = std::nullopt) {
    auto at = word;
    bool first = true;
    for (const auto &stage : link.stages) {
      const auto kind = stage.kind == StageKind::Pipe      ? "occupancy.pipe"
                        : stage.kind == StageKind::Adapter ? "occupancy.adapter"
                                                           : "occupancy.crossing";
      const auto next = node(kind, stage.name, scope_of(link.name) + stage.domain, stage.name);
      nodes[next].domain = stage.domain;
      edge(next, at, DependencyRule::Occupancy);
      if (first && mirror && *mirror != word)
        edge(next, *mirror, DependencyRule::Occupancy);
      first = false;
      at = next;
    }
    return at;
  }
  const LinkPlan &link_named(const std::string &name) const {
    const auto it = links.find(name);
    if (it == links.end())
      throw std::logic_error("Unplanned link " + name);
    return *it->second;
  }
  // The grant a word takes at an output: grant.held, or output.wire where the output has one
  // candidate. What follows the output stalls the word and the grant apart: a word waiting across
  // a read holds its grant without being stalled itself (M2, M3).
  std::uint32_t grant_at(const std::string &key, const std::string &input) {
    const auto &o = *outputs.at(key);
    const auto component = key.substr(0, key.find('>'));
    const auto out_binding = path_lane("graph/" + scope_of(key) + o.node + ">" +
                                           (o.endpoint ? "endpoint/" : "node/") + o.output,
                                       plan.exchange.mixed && key.ends_with("/read"));
    if (o.inputs.size() < 2)
      return node("output.wire", key + "/" + input, component, out_binding + ".hop/" + input);
    return node("grant.held", key + "/" + input, component, out_binding);
  }
  // Both paths of a link divided at its sender and joined at its receiver with no stage between
  // carry the words of one stream (a join at a sender takes its paths from two arbiters). The join
  // holds a path only while that stream is inside a packet or segment of the path, so the other
  // path never offers it a word then.
  bool one_stream(const LinkPlan &link) const {
    return !link.from_split && link.stages.empty() &&
           link_named(path_lane(link.name, true)).stages.empty();
  }
  // A join can block the other path while it holds a packet. Its grant waits for the downstream
  // slot and for any continuation of that packet. On a split source entry, continuation is the
  // in-packet fragment node rather than the unit-taking head.
  std::uint32_t join_wait(const LinkPlan &link, bool receiver, bool read, std::uint32_t input,
                          std::uint32_t continuation, const SwitchRoute &route,
                          std::vector<std::uint32_t> *joins_out = nullptr) {
    if (!link.joins(receiver))
      return input;
    const auto id = link.join_id(receiver);
    const auto &owner = receiver ? link.to : link.from;
    const auto held = node("join.held", id + (read ? "/read" : "/write"), owner, id);
    const auto other = node("join.held", id + (read ? "/write" : "/read"), owner, id);
    if (!one_stream(link)) {
      edge(other, input, DependencyRule::Contention);
      if (continuation != input)
        edge(other, continuation, DependencyRule::Contention);
    }
    if (link.response ? read && holds_across(route.exit) : !read)
      edge(continuation, held, DependencyRule::Continuation);
    if (!link.response && !read)
      edge(node("env.source_data", route.entry, "source/" + route.entry), held,
           DependencyRule::SourceData);
    if (joins_out)
      joins_out->push_back(held);
    return held;
  }
  std::uint32_t link_wait(const std::string &name, std::uint32_t input, bool read,
                          const SwitchRoute &route,
                          std::optional<std::uint32_t> mirror = std::nullopt,
                          std::vector<std::uint32_t> *entry_joins = nullptr) {
    const auto &link = link_named(name);
    const auto cont = mirror.value_or(input);
    auto at = join_wait(link, false, read, input, cont, route, entry_joins);
    const auto &staged = link.split && read ? link_named(path_lane(name, true)) : link;
    const bool had_sender_join = link.joins(false);
    at = link_stages(staged, at, had_sender_join ? std::nullopt : mirror);
    const bool no_stages = staged.stages.empty();
    return join_wait(link, true, read, at, (had_sender_join || !no_stages) ? at : cont, route,
                     no_stages ? entry_joins : nullptr);
  }
  // Connects the first wait of a link after an output (its first stage, a join, or the next word
  // when the link has no stage) to the word in front of that output (and its continuation mirror
  // when that word is a split source's entry).
  void follow(std::size_t mark, std::uint32_t input, const std::vector<std::uint32_t> &joins_at,
              std::uint32_t word, std::optional<std::uint32_t> word_mirror = std::nullopt) {
    std::set<std::uint32_t> at{input};
    at.insert(joins_at.begin(), joins_at.end());
    std::set<std::uint32_t> firsts;
    for (std::size_t k = mark; k < edges.size(); ++k)
      if (at.contains(edges[k].to) && !at.contains(edges[k].from) &&
          nodes[edges[k].from].kind != "env.source_data")
        firsts.insert(edges[k].from);
    for (const auto f : firsts) {
      if (f != word)
        edge(f, word, DependencyRule::Downstream);
      if (word_mirror && *word_mirror != word && f != *word_mirror)
        edge(f, *word_mirror, DependencyRule::Downstream);
    }
  }
  // One route's stream through its stages and outputs, once per distinct path. A word stands in a
  // slot: the endpoint's stream, then the word of each link between outputs (link.word). A stall
  // of the next slot reaches both the word behind it and the grant it passed.
  void walk(const SwitchRoute &route, const SwitchGraphPlan &g, bool read) {
    const bool response = g.graph.response;
    auto path = g.scope() + route.entry + ">" + route.exit;
    for (const auto &n : route.nodes)
      path += "/" + n;
    if (plan.exchange.mixed)
      path += read ? "/read" : "/write";
    if (response && plan.target(route.entry).flows > 1)
      path += "#" + std::to_string(route.target_path.value_or(0));
    if (!walked.insert(path).second)
      return;
    const auto scope = g.scope();
    const std::string way = plan.exchange.mixed ? (read ? "/read" : "/write") : carried(g);
    const auto entry_way = endpoint_way(route.entry, !response, way);
    const bool split_req = !response && !entry_way.empty();
    auto slot = response ? response_start(route, entry_way) : request_start(route, entry_way);
    auto frag = split_req ? request_fragment(route, entry_way) : slot;
    auto stall = response ? response_pipe(route, slot) : request_pipe(route, slot);
    auto word = stall;
    std::optional<std::uint32_t> word_mirror =
        (split_req && word == slot) ? std::optional{frag} : std::nullopt;
    auto input = "endpoint/" + route.entry;
    auto from = route.entry;
    auto slot_name = entry_slot(route, response) + entry_way;
    std::string previous;
    for (std::size_t i = 0; i <= route.nodes.size(); ++i) {
      const auto &to = i < route.nodes.size() ? route.nodes[i] : route.exit;
      const auto name = scope + from + ">" + to;
      if (i == 0) {
        const auto entry_mark = edges.size();
        std::vector<std::uint32_t> entry_joins;
        const auto before_entry = stall;
        stall = link_wait(name, stall, read, route, word_mirror, &entry_joins);
        if (!entry_joins.empty())
          follow(entry_mark, before_entry, entry_joins, before_entry, word_mirror);
        word = stall;
        if (word != slot)
          word_mirror.reset();
        slot_links.try_emplace(slot_name, path_lane(name, read && link_named(name).split));
      }
      if (i == route.nodes.size()) {
        const auto exit_way = endpoint_way(route.exit, response, way);
        const auto end = response ? response_end(route, exit_way) : request_end(route, exit_way);
        const auto &last = passes.back();
        const auto mark = edges.size();
        std::vector<std::uint32_t> exit_joins;
        edge(end, link_wait(name, last.held, read, route, std::nullopt, &exit_joins),
             DependencyRule::Downstream);
        follow(mark, last.held, exit_joins, word, word_mirror);
        edge(end, last.slot, DependencyRule::Downstream);
        if (last.frag != last.slot)
          edge(end, last.frag, DependencyRule::Downstream);
        edge(end, last.held, DependencyRule::Downstream);
        break;
      }
      const auto &next = i + 1 < route.nodes.size() ? route.nodes[i + 1] : route.exit;
      const auto key =
          path_lane(scope + to + ">" + next, read && g.graph.separate_nodes.contains(to));
      const auto held = grant_at(key, input);
      const auto single = response && i + 1 == route.nodes.size()
                              ? std::optional{source_index(route.exit)}
                              : std::nullopt;
      if (outputs.at(key)->inputs.size() > 1)
        contend(key, input, slot, stall, single, word_mirror);
      if (i > 0) {
        edge(slot, passes.back().slot, DependencyRule::Downstream);
        if (passes.back().frag != passes.back().slot)
          edge(slot, passes.back().frag, DependencyRule::Downstream);
        edge(slot, passes.back().held, DependencyRule::Downstream);
        next_slots[next_key(passes.back())] = slot_name;
      }
      if (i == 0 && split_req)
        entry_fragments.emplace(path, frag);
      passes.push_back({route.entry, route.exit, key, slot_name, previous, slot, frag, held,
                        response, path,
                        !response && per_flow_target(plan.target(route.exit))
                            ? "/flow" + std::to_string(route.target_path.value_or(0))
                            : std::string(),
                        way});
      previous = slot_name;
      if (i + 1 < route.nodes.size()) {
        const auto physical = scope + to + ">" + route.nodes[i + 1];
        const auto &link = link_named(physical);
        const auto &staged = link.split && read ? link_named(path_lane(physical, true)) : link;
        const auto linkname = path_lane(physical, read && link.split);
        slot = node("link.word", linkname, scope + to, "link/" + linkname);
        frag = slot;
        slot_name = linkname;
        slot_links.try_emplace(slot_name, linkname);
        const auto mark = edges.size();
        std::vector<std::uint32_t> hop_joins;
        auto at = join_wait(link, false, read, held, held, route, &hop_joins);
        at = link_stages(staged, at);
        edge(slot, at, DependencyRule::Occupancy);
        follow(mark, held, hop_joins, word, word_mirror);
        stall = join_wait(link, true, read, slot, slot, route);
        word = stall;
        word_mirror = (stall != slot) ? std::optional{slot} : std::nullopt;
      }
      input = "node/" + to;
      from = to;
    }
  }
  // Another input holds the output this word needs (M1), unless this source has one target
  // answering it at a time (exclusion X1) while some grant may be held across a read.
  void contend(const std::string &key, const std::string &input, std::uint32_t slot,
               std::uint32_t stall, std::optional<unsigned> single,
               std::optional<std::uint32_t> mirror = std::nullopt) {
    if (single && holds_anywhere && !answered_by_two(*single)) {
      ++suppressed[*single];
      return;
    }
    const auto other = node("grant.other", key + "/" + input, key.substr(0, key.find('>')));
    edge(other, slot, DependencyRule::Contention);
    if (stall != slot)
      edge(other, stall, DependencyRule::Contention);
    if (mirror && *mirror != slot && *mirror != stall)
      edge(other, *mirror, DependencyRule::Contention);
  }
  std::map<unsigned, std::uint64_t> suppressed;
  struct Pass {
    std::string entry, exit, key, slot_name, previous;
    std::uint32_t slot = 0, frag = 0, held = 0;
    bool response = false;
    std::string path;
    std::string flow; // Of a per-flow target: which of its interfaces.
    std::string way;  // With separate read and write paths: /write or /read.
  };
  std::string next_key(const Pass &pass) const {
    return plan.exchange.mixed ? pass.key + pass.way : pass.key;
  }
  std::map<std::string, std::string> next_slots;
  // The link whose stages hold a slot's words before its head: the first link of an endpoint's
  // routes, or the link of a link word.
  std::map<std::string, std::string> slot_links;
  // The model capacity of a slot: the slots of the pipes in front of its head, at least one. A
  // target's response pipe counts too. Adapters and crossings do not count.
  unsigned slot_capacity(const std::string &name) const {
    const auto &stages = link_named(slot_links.at(name)).stages;
    auto words = std::accumulate(stages.begin(), stages.end(), 0U, [](unsigned n, const auto &s) {
      return n + (s.kind == StageKind::Pipe ? s.pipe.slot_count() : 0U);
    });
    if (name.starts_with("target/")) {
      const auto &pipes = plan.target(name.substr(7, name.find('/', 7) - 7)).pipes;
      words = std::accumulate(pipes.begin(), pipes.end(), words, [](unsigned n, const auto &p) {
        return n + (p.name.ends_with("/pipe/response") ? p.mode.slot_count() : 0U);
      });
    }
    return std::max(words, 1U);
  }
  // The contexts of a target's response slot. Full AXI targets (AXI4, AXI3, AXI5 and ACE5-Lite)
  // keep a request's context until its final response leaves the adapter, as the model does. Other
  // targets free it when the bus completes, so the responses waiting in the slot can hold one
  // context each on top.
  static unsigned pool_capacity(const TargetPlan &t, unsigned slot_words) {
    return t.protocol == Protocol::Axi4 ? t.outstanding : t.outstanding + slot_words;
  }
  // The name of the slot a route's words start in.
  std::string entry_slot(const SwitchRoute &route, bool response) const {
    if (!response)
      return "source/" + route.entry;
    const auto &t = plan.target(route.entry);
    return "target/" + t.name +
           (per_flow_target(t) ? "/flow" + std::to_string(route.target_path.value_or(0)) : "");
  }
  std::vector<Pass> passes;
  // The in-packet fragment node of a split source, by the path it enters.
  std::map<std::string, std::uint32_t> entry_fragments;
  std::map<const Pass *, std::uint32_t> pass_dest;
  bool holds_anywhere = false;

  // A source's merged requests, or with separate paths the unit-taking request head of one
  // direction.
  std::uint32_t request_start(const SwitchRoute &route, const std::string &way) {
    const auto component = "source/" + route.entry;
    return node(way.empty() ? "source.merge" : "source.entry", route.entry + way, component,
                component + "/request" + way);
  }
  // In-packet continuation fragments of one direction of a split source: they pass without
  // taking a new unit or waiting on the unit turn.
  std::uint32_t request_fragment(const SwitchRoute &route, const std::string &way) {
    const auto component = "source/" + route.entry;
    return node("source.fragment", route.entry + way, component, component + "/request" + way);
  }
  // Stages between a source's merger and its request entry link (marker packets pipe, then issue
  // pipe).
  std::uint32_t request_pipe(const SwitchRoute &route, std::uint32_t merge) {
    const auto &s = plan.sources[source_index(route.entry)];
    const auto component = "source/" + s.name;
    auto at = merge;
    for (const char *suffix : {"/pipe/packets", "/pipe/issue"}) {
      const auto pipe =
          std::ranges::find_if(s.pipes, [&](const auto &p) { return p.name.ends_with(suffix); });
      if (pipe == s.pipes.end())
        continue;
      const auto next = node("occupancy.endpoint_pipe", pipe->name, component, pipe->name);
      edge(next, at, DependencyRule::Occupancy);
      at = next;
    }
    return at;
  }
  // The front stage blocks the exit link. Admission is where the next request head
  // waits for pool space, or for an empty pool on a decode miss.
  struct TargetRequest {
    std::uint32_t front, admission;
  };
  TargetRequest target_request_pipe(const TargetPlan &t, std::uint32_t pool) {
    const auto component = "target/" + t.name;
    const auto stage = [&](std::string_view suffix, std::uint32_t next) {
      const auto pipe =
          std::ranges::find_if(t.pipes, [&](const auto &p) { return p.name.ends_with(suffix); });
      if (pipe == t.pipes.end())
        return next;
      const auto at = node("occupancy.endpoint_pipe", pipe->name, component, pipe->name);
      edge(next, at, DependencyRule::Occupancy);
      return at;
    };
    const auto dispatch = stage("/pipe/dispatch", pool);
    const auto arrival = stage("/pipe/arrival", dispatch);
    if (dispatch == pool || t.protocol != Protocol::Axi4 || t.upsize || t.tilelink_packet_outlet())
      return {arrival, pool};

    // gate_dispatch counts the head as it enters dispatch. It can wait in arrival,
    // or directly at the exit link when there is no arrival register.
    if (arrival != dispatch)
      return {arrival, arrival};
    const auto gate = node("target.pool", t.name + "/dispatch", component,
                           "burst_service/" + t.name + "/pool_dispatch");
    edge(dispatch, gate, DependencyRule::Occupancy);
    return {gate, gate};
  }
  // The target's front request stage (arrival/dispatch pipe or pool), or the word of one direction
  // at the packet arbiter joining both paths (joins()).
  std::uint32_t request_end(const SwitchRoute &route, const std::string &way) {
    const auto &t = plan.target(route.exit);
    if (joins_paths(plan, t))
      return node("target.join", route.exit + way, "target/" + route.exit,
                  "burst_service/" + route.exit + "/join" + way);
    const auto pool = node("target.pool", route.exit, "target/" + route.exit,
                           "burst_service/" + route.exit + "/pool");
    return target_request_pipe(t, pool).front;
  }
  // The target's own word for this source, of one direction with separate paths.
  std::uint32_t response_start(const SwitchRoute &route, const std::string &way) {
    const auto &t = plan.target(route.entry);
    const auto head = node("target.head", head_key(route, per_flow_target(t)) + way,
                           "target/" + t.name, "burst_service/" + t.name + "/head" + way);
    answer_of(t, head, route.exit);
    return head;
  }
  // Separate paths into a target of one transfer at a time: a word at the join and the packet
  // holding the join wait while the target pool is full. The packet of one direction holding the
  // join keeps the other direction's word out (M1), unless both arrive on one undivided link. A
  // write packet holds it to its last fragment and so waits for its own next in-packet fragment
  // (M3): the last slot (source.fragment at hop 0, or link.word), its grant there and the source's
  // data. A read request is one fragment and holds the join for that fragment only.
  void joins() {
    for (const auto &pass : passes) {
      if (pass.response || pass.way.empty() || !joins_paths(plan, plan.target(pass.exit)) ||
          next_slots.contains(next_key(pass)))
        continue;
      const auto component = "target/" + pass.exit;
      const auto service = "burst_service/" + pass.exit;
      const auto pool = node("target.pool", pass.exit, component, service + "/pool");
      const auto word =
          node("target.join", pass.exit + pass.way, component, service + "/join" + pass.way);
      const auto holder = node("join.held", pass.exit + pass.way, component, service + "/join");
      const auto other = pass.way == "/write" ? "/read" : "/write";
      edge(pool, word, DependencyRule::Downstream);
      edge(pool, holder, DependencyRule::Downstream);
      if (!plan.exchange.mixed || link_named(pass.key).split)
        edge(holder, node("target.join", pass.exit + other, component, service + "/join" + other),
             DependencyRule::Contention);
      if (pass.way != "/write")
        continue;
      edge(pass.frag, holder, DependencyRule::Continuation);
      if (const auto first = entry_fragments.find(pass.path);
          first != entry_fragments.end() && first->second != pass.frag)
        edge(first->second, holder, DependencyRule::Continuation);
      edge(pass.held, holder, DependencyRule::Continuation);
      edge(node("env.source_data", pass.entry, "source/" + pass.entry), holder,
           DependencyRule::SourceData);
    }
  }
  // A word in the target's response pipe blocks the words behind it.
  std::uint32_t response_pipe(const SwitchRoute &route, std::uint32_t head) {
    const auto &t = plan.target(route.entry);
    const auto pipe = std::ranges::find_if(
        t.pipes, [](const auto &p) { return p.name.ends_with("/pipe/response"); });
    if (pipe == t.pipes.end())
      return head;
    const auto at = node("occupancy.endpoint_pipe", pipe->name, "target/" + t.name, pipe->name);
    edge(at, head, DependencyRule::Occupancy);
    return at;
  }
  // The stage a response ends at: the width clamp's gather, then the source's staging; of one
  // direction with separate paths.
  std::uint32_t response_end(const SwitchRoute &route, const std::string &way) {
    const auto si = source_index(route.exit);
    const auto &s = plan.sources[si];
    const auto component = "source/" + s.name;
    const auto staging =
        node("source.staging", s.name + way, component, component + "/staging" + way);
    if (!s.clamp)
      return staging;
    const auto kind = facts.reassembles[si] ? "gather.tag" : "gather.single";
    const auto gather = node(kind, s.name + way, component, component + "/gather" + way);
    edge(staging, gather, DependencyRule::ReturnStage);
    return gather;
  }

  // Words of an interleaving target wait behind its front word. That front word stalls a grant
  // only where the word's own destination differs from the held one (a word for the held output
  // passes): prefix and suffix chains keep "any other destination" linear.
  void target_order() {
    std::map<std::string, std::vector<const Pass *>> by_target;
    for (const auto &pass : passes)
      if (uses_read_stage(pass))
        by_target[pass.entry].push_back(&pass);
    for (unsigned i = 0; i < plan.targets.size(); ++i)
      if (const auto &t = plan.targets[i]; facts.interleaved[i] && t.outstanding > 1)
        if (const auto it = by_target.find(t.name); it != by_target.end())
          queue_order(t, it->second);
  }
  bool uses_read_stage(const Pass &pass) const {
    return pass.response &&
           (pass.way != "/write" || !plan.exchange.split_endpoint(pass.entry, false));
  }
  // The words a target answers: each exit, with its direction on separate paths.
  std::string target_destination(const Pass &pass) const {
    return pass.exit + endpoint_way(pass.entry, false, pass.way);
  }
  std::vector<std::string> distinct_exits(const std::vector<const Pass *> &held) const {
    std::set<std::string> exits;
    for (const auto *h : held)
      exits.insert(target_destination(*h));
    return {exits.begin(), exits.end()};
  }
  void queue_order(const TargetPlan &t, const std::vector<const Pass *> &held) {
    if (std::ranges::none_of(held, [&](const Pass *h) { return holds_across(h->exit); }))
      return;
    const auto destinations = distinct_exits(held);
    const auto component = "target/" + t.name;
    std::vector<std::uint32_t> before, after;
    for (const auto &d : destinations) {
      const auto head = node("target.head", t.name + "/" + d, component,
                             "burst_service/" + t.name + "/head" + tail_way(d));
      before.push_back(node("target.behind", t.name + "/before/" + d, component));
      after.push_back(node("target.behind", t.name + "/after/" + d, component));
      edge(head, before.back(), DependencyRule::QueueOrder);
      edge(head, after.back(), DependencyRule::QueueOrder);
    }
    for (std::size_t i = 1; i < destinations.size(); ++i) {
      edge(before[i - 1], before[i], DependencyRule::QueueOrder);
      edge(after[i], after[i - 1], DependencyRule::QueueOrder);
    }
    for (const auto *h : held)
      if (holds_across(h->exit)) {
        const auto at = static_cast<std::size_t>(
            std::ranges::lower_bound(destinations,
                                     h->exit + endpoint_way(h->entry, false, h->way)) -
            destinations.begin());
        if (at > 0)
          edge(before[at - 1], h->held, DependencyRule::Continuation);
        if (at + 1 < destinations.size())
          edge(after[at + 1], h->held, DependencyRule::Continuation);
      }
  }
  bool holds_across(const std::string &source) const {
    return !facts.segment_ends.at(source_index(source));
  }

  // A held output's other inputs: grant.other(o, i) stands for any input of o but i holding it.
  void contention(const std::string &key, const SwitchOutputPlan &o) {
    const auto component = key.substr(0, key.find('>'));
    std::vector<std::uint32_t> before, after;
    for (const auto &input : o.inputs) {
      before.push_back(node("grant.before", key + "/" + input, component));
      after.push_back(node("grant.after", key + "/" + input, component));
    }
    for (std::size_t i = 0; i < o.inputs.size(); ++i) {
      const auto held = index.find({"grant.held", key + "/" + o.inputs[i]});
      if (held != index.end()) {
        edge(held->second, before[i], DependencyRule::Contention);
        edge(held->second, after[i], DependencyRule::Contention);
      }
      if (i > 0)
        edge(before[i - 1], before[i], DependencyRule::Contention);
      if (i + 1 < o.inputs.size())
        edge(after[i + 1], after[i], DependencyRule::Contention);
      const auto other = index.find({"grant.other", key + "/" + o.inputs[i]});
      if (other == index.end())
        continue;
      if (i > 0)
        edge(before[i - 1], other->second, DependencyRule::Contention);
      if (i + 1 < o.inputs.size())
        edge(after[i + 1], other->second, DependencyRule::Contention);
    }
  }

  void source_side(unsigned si) {
    const auto &s = plan.sources[si];
    const auto component = "source/" + s.name;
    if (plan.exchange.split_endpoint(s.name, true)) {
      split_side(s);
      return;
    }
    const auto merge = node("source.merge", s.name, component, component + "/request");
    const auto pool = node("source.pool", s.name, component, component + "/pool");
    const auto returns = node("source.return", s.name, component, component + "/return");
    edge(pool, merge, DependencyRule::SourceUnit);
    edge(returns, pool, DependencyRule::SourceUnit);
    if (s.id_table != 0 && s.id_table < s.id_keys) {
      const auto table = node("source.id_table", s.name, component, component + "/id_table");
      edge(table, merge, DependencyRule::SourceUnit);
      edge(returns, table, DependencyRule::SourceUnit);
    }
    edge(node("env.source_data", s.name, component), merge, DependencyRule::Environment);
    const auto staging = node("source.staging", s.name, component, component + "/staging");
    edge(node("env.consumer", s.name, component), staging, DependencyRule::Environment);
    if (s.qos.picks())
      marker_waits(s, merge);
    const bool tilelink_face =
        s.external_protocol == Protocol::TlUl || s.external_protocol == Protocol::TlUh;
    std::optional<std::uint32_t> pkt_write, pkt_read;
    for (const auto &pipe : s.pipes) {
      const auto place = pipe.name.substr(pipe.name.rfind("/pipe/") + 6);
      if (place == "packets/write") {
        pkt_write = node("occupancy.endpoint_pipe", pipe.name, component, pipe.name);
        edge(merge, *pkt_write, DependencyRule::Occupancy);
      } else if (place == "packets/read") {
        pkt_read = node("occupancy.endpoint_pipe", pipe.name, component, pipe.name);
        edge(merge, *pkt_read, DependencyRule::Occupancy);
      }
    }
    for (const auto &pipe : s.pipes) {
      const auto place = pipe.name.substr(pipe.name.rfind("/pipe/") + 6);
      if (place == "packets" || place == "issue" || place == "packets/write" ||
          place == "packets/read")
        continue;
      const auto at = node("occupancy.endpoint_pipe", pipe.name, component, pipe.name);
      if (tilelink_face &&
          (place == "aw" || place == "w" || place == "ar" || place == "r" || place == "b"))
        continue;
      if (place == "r" || place == "b") {
        edge(at, staging, DependencyRule::Occupancy);
        edge(node("env.consumer", s.name, component), at, DependencyRule::Environment);
      } else if (place == "aw" || place == "w") {
        edge(pkt_write.value_or(merge), at, DependencyRule::Occupancy);
      } else if (place == "ar") {
        edge(pkt_read.value_or(merge), at, DependencyRule::Occupancy);
      } else {
        edge(merge, at, DependencyRule::Occupancy);
      }
    }
  }
  // source_side with separate read and write paths: each direction splits into a unit-taking head
  // (source.entry) and in-packet continuation fragments (source.fragment). Only the head waits for
  // the shared unit pool, the ID table, and (for the unit turn) the other direction's downstream.
  void split_side(const SourcePlan &s) {
    const auto component = "source/" + s.name;
    const auto pool = node("source.pool", s.name, component, component + "/pool");
    const auto returns = node("source.return", s.name, component, component + "/return");
    edge(returns, pool, DependencyRule::SourceUnit);
    const bool table = s.id_table != 0 && s.id_table < s.id_keys;
    if (table)
      edge(returns, node("source.id_table", s.name, component, component + "/id_table"),
           DependencyRule::SourceUnit);
    for (const std::string way : {"/write", "/read"}) {
      const auto entry =
          node("source.entry", s.name + way, component, component + "/request" + way);
      const auto frag =
          node("source.fragment", s.name + way, component, component + "/request" + way);
      edge(pool, entry, DependencyRule::SourceUnit);
      if (table)
        edge(node("source.id_table", s.name, component, component + "/id_table"), entry,
             DependencyRule::SourceUnit);
      if (way == "/write") {
        edge(node("env.source_data", s.name, component), entry, DependencyRule::Environment);
        edge(node("env.source_data", s.name, component), frag, DependencyRule::Environment);
      }
      const auto staging =
          node("source.staging", s.name + way, component, component + "/staging" + way);
      edge(node("env.consumer", s.name + way, component), staging, DependencyRule::Environment);
      std::optional<std::uint32_t> pkt_pipe;
      for (const auto &pipe : s.pipes) {
        const auto place = pipe.name.substr(pipe.name.rfind("/pipe/") + 6);
        if ((way == "/write" && place == "packets/write") ||
            (way == "/read" && place == "packets/read")) {
          pkt_pipe = node("occupancy.endpoint_pipe", pipe.name, component, pipe.name);
          edge(entry, *pkt_pipe, DependencyRule::Occupancy);
          edge(frag, *pkt_pipe, DependencyRule::Occupancy);
        }
      }
      for (const auto &pipe : s.pipes) {
        const auto place = pipe.name.substr(pipe.name.rfind("/pipe/") + 6);
        const bool reads = place == "ar" || place == "r" || place == "packets/read";
        if (reads != (way == "/read") || place == "packets/write" || place == "packets/read")
          continue;
        const auto at = node("occupancy.endpoint_pipe", pipe.name, component, pipe.name);
        if (place == "r" || place == "b") {
          edge(at, staging, DependencyRule::Occupancy);
          edge(node("env.consumer", s.name + way, component), at, DependencyRule::Environment);
        } else if (place == "aw" || place == "w" || place == "ar") {
          if (pkt_pipe) {
            edge(*pkt_pipe, at, DependencyRule::Occupancy);
          } else {
            edge(entry, at, DependencyRule::Occupancy);
            edge(frag, at, DependencyRule::Occupancy);
          }
        } else {
          edge(pkt_pipe.value_or(entry), at, DependencyRule::Occupancy);
        }
      }
    }
    // The unit turn (split_requests): while the other direction holds the turn, a unit-taking
    // head waits for the owner's downstream. In-packet fragments (source.fragment) pass without
    // taking a unit and never wait on the turn.
    if (s.pooled) {
      const auto w =
          node("source.entry", s.name + "/write", component, component + "/request/write");
      const auto r = node("source.entry", s.name + "/read", component, component + "/request/read");
      const auto wf =
          node("source.fragment", s.name + "/write", component, component + "/request/write");
      const auto rf =
          node("source.fragment", s.name + "/read", component, component + "/request/read");
      std::vector<std::pair<std::uint32_t, std::uint32_t>> add;
      for (const auto &e : edges)
        if ((e.to == w || e.to == r) && e.rule != DependencyRule::SourceUnit &&
            e.rule != DependencyRule::Environment && e.rule != DependencyRule::SourceData &&
            e.from != w && e.from != r && e.from != wf && e.from != rf)
          add.emplace_back(e.from, e.to == w ? r : w);
      for (const auto &[from, to] : add)
        edge(from, to, DependencyRule::SourceUnit);
    }
  }
  void marker_waits(const SourcePlan &s, std::uint32_t merge) {
    const auto component = "source/" + s.name;
    const auto control =
        node("marker.control", s.name, component, component + "/marker.control_valid");
    const auto packet = node("marker.packet", s.name, component, component + "/marker.data_held");
    edge(control, merge, DependencyRule::SourceUnit);
    edge(packet, control, DependencyRule::Continuation);
    edge(node("env.source_data", s.name, component), packet, DependencyRule::SourceData);
    for (const auto &pass : passes)
      if (!pass.response && pass.entry == s.name) {
        edge(pass.held, control, DependencyRule::Downstream);
        edge(pass.held, packet, DependencyRule::Downstream);
      }
  }
  // The crossing named by a serial path, if the network has it: its occupancy between what fills it
  // and the node it stalls.
  std::optional<std::uint32_t> serial_crossing(const std::string &segment,
                                               const std::string &component) {
    const auto cut = std::ranges::find(plan.cuts, "cut/" + segment, &ClockCut::name);
    if (cut == plan.cuts.end())
      return std::nullopt;
    const auto at = node("occupancy.crossing", cut->name, component, cut->name);
    nodes[at].domain = cut->from_domain;
    return at;
  }
  // Whether a log bank target's banks are in another domain.
  bool serial_crossed(const TargetPlan &t) const {
    return std::ranges::find(plan.cuts, "cut/log_bank/" + t.name + "/request", &ClockCut::name) !=
           plan.cuts.end();
  }
  // What waits behind a crossing of the serial path, when the banks' domain is another, and what
  // the crossing waits for.
  void crossing_wait(const TargetPlan &t, const char *way, std::uint32_t ahead,
                     std::uint32_t waiting) {
    const auto crossing =
        serial_crossing("log_bank/" + t.name + "/" + way, "target/" + t.name).value();
    edge(ahead, crossing, DependencyRule::Occupancy);
    edge(crossing, waiting, DependencyRule::Occupancy);
  }
  // Compact outlets still need a free descriptor row after dispatch. A network
  // atomic engine allocates its internal requests at the outlet as well.
  bool checks_outlet_capacity(const TargetPlan &t) const {
    return compact_axi_target(t) || (plan.atomic && t.atomic == AtomicAccess::Network);
  }
  void target_side(const TargetPlan &t) {
    const auto component = "target/" + t.name;
    const auto service = "burst_service/" + t.name;
    const auto pool = node("target.pool", t.name, component, service + "/pool");
    // Past a crossing the word waits in the crossing's output register for its bank, whatever its
    // branch; one packet is on the path, so no other word contends for it.
    const bool crossed = t.log_bank && serial_crossed(t);
    std::uint32_t crossing = pool;
    if (crossed)
      crossing = serial_crossing("log_bank/" + t.name + "/request", component).value();
    const auto done = node(t.log_bank ? "env.bank_done" : "env.target_request", t.name, component);
    if (crossed) {
      edge(done, crossing, DependencyRule::Occupancy);
      edge(crossing, pool, DependencyRule::Occupancy);
    } else {
      edge(done, pool, DependencyRule::Environment);
    }
    // The log bank switch's word register waits for its branch; one packet is on the path, so no
    // other input contends for it and the path leads on to nothing but the bank's answer.
    if (!crossed && t.log_bank && t.log_bank->banks.back().branch > 0)
      for (const auto &bank : t.log_bank->banks) {
        // One output per branch: its first bank names it.
        if (&bank != &t.log_bank->banks.front() && bank.branch == (&bank - 1)->branch)
          continue;
        const auto output = node("log_bank.output", bank.plan.name, component,
                                 service + "/switch/branch" + std::to_string(bank.branch));
        edge(node("env.bank_done", t.name, component), output, DependencyRule::Occupancy);
        edge(output, pool, DependencyRule::Occupancy);
      }
    const auto request = target_request_pipe(t, pool);
    for (const auto &pipe : t.pipes) {
      const auto place = pipe.name.substr(pipe.name.rfind("/pipe/") + 6);
      if (place == "response" || place == "arrival" || place == "dispatch" || place == "b")
        continue;
      const auto at = node("occupancy.endpoint_pipe", pipe.name, component, pipe.name);
      if (place == "aw" || place == "w" || place == "ar") {
        // With one context, an admitted head already has its address stage.
        // Only W can still stall its following beats at the dispatch output.
        const bool reserved = t.outstanding == 1 && place != "w" && !checks_outlet_capacity(t);
        edge(at, reserved ? request.admission : pool, DependencyRule::Occupancy);
        edge(done, at, DependencyRule::Environment);
      } else {
        edge(pool, at, DependencyRule::Occupancy);
      }
    }
  }
  // A word still at a target blocks its pool entry, and the source's unit behind it.
  void answer_of(const TargetPlan &t, std::uint32_t head, const std::string &source) {
    const auto component = "target/" + t.name;
    const auto service = "burst_service/" + t.name;
    const auto pool = node("target.pool", t.name, component, service + "/pool");
    // A bank's bus is always done: its serial path answers one packet with no wait of its own.
    if (t.log_bank && serial_crossed(t))
      crossing_wait(t, "response", node("env.bank_done", t.name, component), head);
    else
      edge(node(t.log_bank ? "env.bank_done" : "env.target_response", t.name, component), head,
           DependencyRule::Environment);
    const auto admission = target_request_pipe(t, pool).admission;
    edge(head, admission, DependencyRule::PoolWait);
    if (admission != pool && checks_outlet_capacity(t))
      edge(head, pool, DependencyRule::PoolWait);
    edge(head, node("source.return", source, "source/" + source, "source/" + source + "/return"),
         DependencyRule::SourceUnit);
    if (t.upsize) {
      const auto merge = node("merge.single", t.name, component, service + "/merge");
      edge(head, merge, DependencyRule::MergeOrder);
      edge(merge, pool, DependencyRule::Occupancy);
    }
    if (const auto pipe = std::ranges::find_if(
            t.pipes, [](const auto &p) { return p.name.ends_with("/pipe/b"); });
        pipe != t.pipes.end())
      edge(head, node("occupancy.endpoint_pipe", pipe->name, component, pipe->name),
           DependencyRule::Occupancy);
  }
  // Each read descriptor owns its saved word. Saved beats wait for their return path and keep
  // their descriptor occupied. While they drain, the return stage blocks other read words and,
  // on shared paths, B. No saved word waits for a new request or a second replay slot.
  void stored_words() {
    for (unsigned i = 0; i < plan.targets.size(); ++i) {
      const auto &t = plan.targets[i];
      if (t.upsize && t.outstanding > 1 && joined_target(plan, t))
        stored_words_of(t);
    }
  }
  void stored_words_of(const TargetPlan &t) {
    const auto component = "target/" + t.name;
    const auto service = "burst_service/" + t.name;
    std::vector<const Pass *> first;
    for (const auto &pass : passes)
      if (uses_read_stage(pass) && pass.previous.empty() && pass.entry == t.name)
        first.push_back(&pass);
    const auto destinations = distinct_exits(first);
    const auto pool = node("target.pool", t.name, component, service + "/pool");
    std::vector<std::uint32_t> before, after;
    for (const auto &d : destinations) {
      const auto stored =
          node("merge.stored", t.name + "/" + d, component, service + "/merge/stored");
      edge(stored, pool, DependencyRule::StoredRequest);
      before.push_back(node("target.behind", t.name + "/stored_before/" + d, component));
      after.push_back(node("target.behind", t.name + "/stored_after/" + d, component));
      edge(stored, before.back(), DependencyRule::StoredWord);
      edge(stored, after.back(), DependencyRule::StoredWord);
    }
    for (std::size_t i = 1; i < destinations.size(); ++i) {
      edge(before[i - 1], before[i], DependencyRule::StoredWord);
      edge(after[i], after[i - 1], DependencyRule::StoredWord);
    }
    for (std::size_t k = 0; k < destinations.size(); ++k) {
      const auto head = node("target.head", t.name + "/" + destinations[k], component,
                             service + "/head" + tail_way(destinations[k]));
      if (k > 0)
        edge(before[k - 1], head, DependencyRule::StoredWord);
      if (k + 1 < destinations.size())
        edge(after[k + 1], head, DependencyRule::StoredWord);
    }
    for (const auto *pass : first)
      stored_waits(*pass, index.at({"merge.stored", t.name + "/" + target_destination(*pass)}));
  }
  void stored_waits(const Pass &pass, std::uint32_t stored) {
    const auto other = index.find({"grant.other", pass.key + "/endpoint/" + pass.entry});
    if (other != index.end())
      edge(other->second, stored, DependencyRule::Contention);
    const auto next = next_slots.find(next_key(pass));
    if (next != next_slots.end()) {
      edge(
          node("link.word", next->second,
               scope_of(pass.key) + pass.key.substr(scope_of(pass.key).size(),
                                                    pass.key.find('>') - scope_of(pass.key).size()),
               "link/" + next->second),
          stored, DependencyRule::Downstream);
      return;
    }
    const auto source = "source/" + pass.exit;
    const auto si = source_index(pass.exit);
    const auto kind = !plan.sources[si].clamp ? "source.staging"
                      : facts.reassembles[si] ? "gather.tag"
                                              : "gather.single";
    const auto way = endpoint_way(pass.exit, true, pass.way);
    edge(node(kind, pass.exit + way, source,
              source + (plan.sources[si].clamp ? "/gather" : "/staging") + way),
         stored, DependencyRule::Downstream);
  }
  void endpoint_sides() {
    for (unsigned si = 0; si < plan.sources.size(); ++si)
      source_side(si);
    for (const auto &t : plan.targets)
      target_side(t);
    // An error logger holds no packet: its slot waits on nothing of the network and nothing of the
    // network waits on it (error_logger.hpp). Its nodes stay apart from the data path.
    for (const auto &observer : plan.error_logs) {
      const auto component = "observe/" + observer.logger.name;
      const auto slot = node("logger.slot", observer.logger.name, component, component + "/logger");
      edge(node("env.logger_wait", observer.logger.name, component), slot,
           DependencyRule::Environment);
      for (const auto &domain : observer.parity_domains) {
        const auto head = node("observe.head", domain, component, component + "/parity/" + domain);
        nodes[head].domain = domain;
        const auto segment = "log_bank/parity/" + observer.logger.name + "/" + domain;
        if (const auto crossing = serial_crossing(segment, component)) {
          edge(slot, *crossing, DependencyRule::Occupancy);
          edge(*crossing, head, DependencyRule::Occupancy);
        } else {
          edge(slot, head, DependencyRule::Occupancy);
        }
      }
      for (const auto &observed : observer.observed) {
        const auto &name = plan.targets[observed.target].name;
        const auto head = node("observe.head", name, component, component + "/target/" + name);
        if (const auto crossing = serial_crossing(
                "log_bank/observe/" + observer.logger.name + "/" + name, component)) {
          const auto assembly = node("logger.assembly", observer.logger.name, component,
                                     component + "/logger.serial");
          edge(slot, assembly, DependencyRule::Occupancy);
          edge(assembly, *crossing, DependencyRule::Occupancy);
          edge(*crossing, head, DependencyRule::Occupancy);
        } else {
          edge(slot, head, DependencyRule::Occupancy);
        }
      }
      // A record not deleted waits for the next logger's room; a chain ends at its last slot.
      auto waiting = slot;
      for (std::size_t n = 0; n < observer.logger.chain.size(); ++n) {
        const auto next = node("logger.slot", observer.logger.name + "/" + std::to_string(n + 1),
                               component, component + "/logger" + std::to_string(n + 1));
        edge(next, waiting, DependencyRule::Occupancy);
        edge(node("env.logger_wait", observer.logger.name + "/" + std::to_string(n + 1), component),
             next, DependencyRule::Environment);
        waiting = next;
      }
    }
    for (const auto &[key, o] : outputs)
      if (o->inputs.size() > 1)
        pending_contention.emplace(key, o);
    for (const auto &[key, o] : pending_contention)
      contention(key, *o);
    // A held grant waits for the source's write data; with separate paths only a write's.
    for (const auto &pass : passes)
      if (!pass.response && pass.way != "/read")
        edge(node("env.source_data", pass.entry, "source/" + pass.entry), pass.held,
             DependencyRule::SourceData);
  }
  std::map<std::string, const SwitchOutputPlan *> pending_contention;

  // Each exclusion names the liveness shape that checks it.
  // Separate and mixed read/write paths use L2s_read_write (X2, X3) and L7s_single_answer (X1);
  // exclusions without a separate-path liveness shape keep an empty name.
  void exclusions() {
    const auto shape = [&](const char *shared, const char *split = "") {
      return separate() ? split : shared;
    };
    for (const auto &[si, count] : suppressed)
      excluded.push_back({"X1", "source/" + plan.sources[si].name, count,
                          shape("L7_single_answer", "L7s_single_answer")});
    for (unsigned i = 0; i < plan.targets.size(); ++i) {
      const auto &t = plan.targets[i];
      const auto subject = "target/" + t.name;
      if (t.protocol != Protocol::Axi4) {
        if (!facts.interleaved[i])
          excluded.push_back({"X6", subject, 0,
                              t.external_protocol == Protocol::Axi4Lite && plan.exchange.separate()
                                  ? "L10_joined_write"
                                  : ""});
      } else if (t.outstanding == 1)
        excluded.push_back({"X5", subject, 0, shape("L3_one_burst")});
      else if (!facts.interleaved[i])
        excluded.push_back({"X4", subject, 0, shape("L11_ordered_reads")});
      if (!t.read_only && !t.write_only)
        excluded.push_back({"X2", subject, 0, shape("L2_read_write", "L2s_read_write")});
    }
    std::ranges::transform(plan.sources, std::back_inserter(excluded), [&](const auto &s) {
      return DependencyExclusion{"X3", "source/" + s.name, 0,
                                 shape("L2_read_write", "L2s_read_write")};
    });
    if (plan.clock_gating)
      excluded.push_back({"X7", "network", 0, shape("L4_gated_merge")});
  }

  // The transport tables of formal/lean's model: slots, outputs and destinations by number, with
  // the same relations as the edges above. Its coverage reads direct edges or short paths, so a
  // network small enough for that takes direct edges too; a larger one has no tables.
  struct ModelBuild {
    DependencyModel m;
    std::map<std::string, std::uint32_t> slots, ports, dests;
    std::map<std::string, bool> cross;
    std::set<std::tuple<std::uint32_t, std::uint32_t>> holds, ahead;
    std::set<std::uint32_t> head_slots;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> head_nodes, grant_nodes, route;
    std::map<std::uint32_t, std::set<std::uint32_t>> dests_of;
    std::set<std::pair<std::string, std::string>> by_path;
    std::string omitted;
  };
  static std::uint32_t number(std::map<std::string, std::uint32_t> &table, const std::string &key) {
    return table.try_emplace(key, std::uint32_t(table.size())).first->second;
  }
  void model_tables() {
    ModelBuild b;
    // A destination is its exit, or one path where flows of a target leave a slot by several
    // outputs toward it.
    std::map<std::pair<std::string, std::string>, std::set<std::string>> exits;
    for (const auto &pass : passes)
      exits[{pass.slot_name, pass.exit}].insert(pass.key);
    for (const auto &pass : passes)
      if (exits[{pass.slot_name, pass.exit}].size() > 1)
        b.by_path.insert({pass.response ? "rsp" : "req", pass.exit});
    for (const auto &pass : passes)
      model_pass(b, pass);
    held_at_links(b);
    bound_sources(b);
    // The model's slots carry both directions of a source and a target (formal/lean).
    if (plan.exchange.mixed)
      b.omitted = "mixed read and write paths";
    else if (separate())
      b.omitted = "separate read and write paths";
    // Direct context edges per destination grow with sources squared times targets: too many.
    if (plan.sources.size() * plan.targets.size() > model_endpoint_pairs)
      b.omitted = "more endpoint pairs than the direct context edges carry";
    if (!b.omitted.empty()) {
      model.omitted = b.omitted;
      return;
    }
    finish_model(b);
  }
  // One route's step: its numbers, and whether its slot keeps a grant, ends segments or crosses.
  void model_pass(ModelBuild &b, const Pass &pass) {
    const auto at = number(b.slots, pass.slot_name), out = number(b.ports, pass.key);
    const auto dest =
        number(b.dests, b.by_path.contains({pass.response ? "rsp" : "req", pass.exit})
                            ? pass.path
                            : (pass.response ? "source/" : "target/") + pass.exit + pass.flow);
    pass_dest[&pass] = dest;
    const auto [placed, added] = b.route.try_emplace({at, dest}, out);
    if (placed->second != out)
      b.omitted = "a slot takes several outputs for one destination";
    if (added)
      b.m.routes.push_back({at, dest, out});
    b.head_nodes[{at, dest}] = pass.slot;
    b.grant_nodes[{out, at}] = pass.held;
    b.dests_of[at].insert(dest);
    bool crossing = false;
    if (pass.previous.empty()) {
      if (pass.response)
        crossing = target_slot(b, pass, at, dest);
      b.m.endpoints.push_back(at);
    } else {
      crossing = b.cross[pass.previous];
    }
    b.cross[pass.slot_name] = b.cross[pass.slot_name] || crossing;
    if (!b.ahead.contains({at, dest}) &&
        (!b.cross[pass.slot_name] || !pass.response || holds_across(pass.exit)))
      b.holds.insert({at, dest});
  }
  // An interleaving target ends a segment unless the next word is behind it, except toward a
  // source that keeps a grant across a read. One burst has no other packet to alternate with, yet
  // its pauses end segments all the same where the transport has them. Returns whether it crosses.
  bool target_slot(ModelBuild &b, const Pass &pass, std::uint32_t at, std::uint32_t dest) {
    const auto at_target = plan.target_index(pass.entry);
    const bool interleaves = facts.interleaved[at_target];
    const bool several = plan.targets[at_target].outstanding > 1;
    // Inside a block of several words the next word is the same read's and the grant waits for it,
    // as across a read of a target that does not interleave.
    const bool by_word = interleaves && interleave_words(plan.targets[at_target]) == 1;
    if (by_word && !holds_across(pass.exit) && (several || plan.response_segments)) {
      b.ahead.insert({at, dest});
      b.head_slots.insert(at);
    }
    return interleaves && several && holds_across(pass.exit);
  }
  // A grant may wait across a read at a slot whose words change destination: M3 at link words.
  void held_at_links(const ModelBuild &b) {
    std::map<std::string, std::set<std::string>> outputs_at;
    for (const auto &p : passes)
      if (p.response && !p.previous.empty() && b.cross.at(p.slot_name))
        outputs_at[p.slot_name].insert(p.key);
    // The word of a link is one node: it stalls every grant its slot may hold across a read.
    for (const auto &p : passes)
      if (p.response && !p.previous.empty() && b.cross.at(p.slot_name) && holds_across(p.exit) &&
          outputs_at[p.slot_name].size() > 1)
        edge(p.slot, p.held, DependencyRule::Continuation);
  }
  // A source with one target answering it at a time: a bound destination, one step away.
  void bound_sources(ModelBuild &b) {
    for (const auto &[si, count] : suppressed) {
      const auto &name = plan.sources[si].name;
      const auto it = b.dests.find("source/" + name);
      if (it == b.dests.end()) {
        b.omitted = "a bound source with several paths";
        continue;
      }
      b.m.bound.push_back(it->second);
      for (const auto &pass : passes)
        if (pass.response && pass.exit == name && next_slots.contains(pass.key))
          b.omitted = "a bound source more than one step away";
    }
    std::ranges::sort(b.m.bound);
  }
  void finish_model(ModelBuild &b) {
    auto &m = b.m;
    for (const auto &[key, target] : next_slots)
      m.nexts.push_back({number(b.ports, key), number(b.slots, target)});
    for (const auto &[name, crossing] : b.cross)
      if (crossing)
        m.cross.push_back(number(b.slots, name));
      else if (!b.head_slots.contains(number(b.slots, name)))
        m.contig.push_back(number(b.slots, name));
    m.ahead.assign(b.ahead.begin(), b.ahead.end());
    std::ranges::sort(m.cross);
    std::ranges::sort(m.contig);
    std::ranges::sort(m.endpoints);
    m.endpoints.erase(std::unique(m.endpoints.begin(), m.endpoints.end()), m.endpoints.end());
    m.may_hold.assign(b.holds.begin(), b.holds.end());
    direct_edges(m, b.slots, b.ports, b.head_nodes, b.grant_nodes, b.dests_of);
    for (const auto &[key, n] : b.head_nodes)
      m.heads.push_back({key.first, key.second, n});
    for (const auto &[key, n] : b.grant_nodes)
      m.grants.push_back({key.first, key.second, n});
    for (const auto &[name, id] : b.slots)
      m.caps.push_back({id, slot_capacity(name)});
    std::ranges::sort(m.caps);
    for (const auto &[slot, target] : pool_of)
      m.pool_caps.push_back(
          {slot,
           pool_capacity(*target, std::ranges::lower_bound(m.caps, std::pair{slot, 0U})->second)});
    m.present = true;
    model = std::move(m);
    named_numbers(b);
    // The destinations that answer each source's slot.
    for (const auto &pass : passes)
      if (pass.response) {
        const auto s = b.slots.find("source/" + pass.exit);
        const auto d = b.dests.find(b.by_path.contains({"rsp", pass.exit}) ? pass.path
                                                                           : "source/" + pass.exit);
        if (s != b.slots.end() && d != b.dests.end())
          model.answers.push_back({s->second, d->second});
      }
    std::ranges::sort(model.answers);
    model.answers.erase(std::unique(model.answers.begin(), model.answers.end()),
                        model.answers.end());
  }
  // A name's place in the list is its number.
  void named_numbers(const ModelBuild &b) {
    const auto fill = [](auto &list, const std::map<std::string, std::uint32_t> &table) {
      for (const auto &[name, id] : table)
        list.push_back({id, name});
      std::ranges::sort(list, {}, [](const auto &row) { return row.first; });
    };
    fill(model.slots, b.slots);
    fill(model.outputs, b.ports);
    fill(model.destinations, b.dests);
  }
  void direct_edges(DependencyModel &m, std::map<std::string, std::uint32_t> &slots,
                    std::map<std::string, std::uint32_t> &ports,
                    const std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> &heads,
                    const std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> &grants,
                    const std::map<std::uint32_t, std::set<std::uint32_t>> &dests_of) {
    std::map<std::uint32_t, std::vector<std::uint32_t>> feeders;
    for (const auto &[key, n] : grants)
      feeders[key.first].push_back(key.second);
    // Contention goes through the helper nodes: each row states one input's helpers, and the
    // checker derives the pairs from the rows.
    std::map<std::uint32_t, std::uint32_t> slot_of_grant;
    std::set<std::uint32_t> shared;
    for (const auto &[key, n] : grants)
      if (!slot_of_grant.try_emplace(n, key.second).second)
        shared.insert(key.first); // Slots of one input: direct edges state these.
    std::set<std::uint32_t> rowed;
    for (const auto &[key, o] : pending_contention) {
      const auto out = ports.find(key);
      if (out == ports.end() || shared.contains(out->second))
        continue;
      std::uint32_t absent = 1000000;
      for (const auto &input : o->inputs) {
        const auto name = key + "/" + input;
        const auto before = index.find({"grant.before", name});
        const auto after = index.find({"grant.after", name});
        const auto other = index.find({"grant.other", name});
        const auto held = index.find({"grant.held", name});
        if (before == index.end() || after == index.end())
          continue;
        if (other == index.end()) {
          shared.insert(out->second); // No helper for this input: bound, or direct edges.
          break;
        }
        const auto holder =
            held == index.end() ? slot_of_grant.end() : slot_of_grant.find(held->second);
        const std::uint32_t at = holder == slot_of_grant.end() ? absent++ : holder->second;
        const std::uint32_t helper = other->second;
        m.contention.push_back({out->second, at, before->second, after->second, helper});
        rowed.insert(out->second);
      }
    }
    std::erase_if(m.contention, [&](const auto &r) { return shared.contains(r[0]); });
    for (const auto o : shared)
      rowed.erase(o);
    for (const auto &[at, dest, out] : m.routes)
      if (!rowed.contains(out) && !std::ranges::binary_search(m.bound, dest))
        for (const auto other : feeders[out])
          if (other != at)
            edge(grants.at({out, other}), heads.at({at, dest}), DependencyRule::Contention);
    // A request's last output takes a context of its target's response slot.
    std::set<std::uint32_t> feeding;
    for (const auto &[out, slot] : m.nexts)
      feeding.insert(out);
    for (const auto &pass : passes) {
      if (pass.response)
        continue;
      const auto out = ports.at(pass.key);
      if (feeding.contains(out))
        continue;
      const auto it = slots.find("target/" + pass.exit + pass.flow);
      if (it == slots.end())
        continue;
      m.pools.push_back({out, pass_dest.at(&pass), it->second});
      pool_of[it->second] = &plan.target(pass.exit);
      for (const auto d : dests_of.at(it->second)) {
        edge(heads.at({it->second, d}), pass.slot, DependencyRule::PoolWait);
        edge(heads.at({it->second, d}), pass.held, DependencyRule::PoolWait);
      }
    }
    std::ranges::sort(m.pools);
    m.pools.erase(std::unique(m.pools.begin(), m.pools.end()), m.pools.end());
    // The front word for another destination stalls a grant held across a read, directly.
    for (const auto &[at, dest, out] : m.routes)
      if (std::ranges::binary_search(m.cross, at) && mayhold(m, at, dest))
        for (const auto &[at2, dest2, out2] : m.routes)
          if (at2 == at && out2 != out)
            edge(heads.at({at, dest2}), grants.at({out, at}), DependencyRule::Continuation);
  }
  static bool mayhold(const DependencyModel &m, std::uint32_t at, std::uint32_t dest) {
    return std::ranges::binary_search(m.may_hold, std::tuple{at, dest});
  }
  DependencyModel model;
  std::map<std::uint32_t, const TargetPlan *> pool_of; // response slot to its target

  std::uint32_t existing_node(const DependencyNodeRef &ref) const {
    const auto it = index.find({ref.kind, ref.key});
    if (it == index.end())
      throw std::logic_error("No dependency node " + ref.kind + " " + ref.key);
    return it->second;
  }
  void apply_facts() {
    for (const auto &raw : facts.edges) {
      const auto ensure = [&](const DependencyNodeRef &r) { return node(r.kind, r.key); };
      const auto from = ensure(raw.from);
      edge(from, ensure(raw.to), DependencyRule::External);
    }
    for (const auto &escape : facts.escapes) {
      const auto blocked = existing_node(escape.blocked), blocker = existing_node(escape.blocker);
      const auto group = ++groups;
      auto found = false;
      for (auto &e : edges)
        if (e.from == blocker && e.to == blocked) {
          e.group = group;
          found = true;
        }
      if (!found)
        throw std::logic_error("An escape needs an edge from " + escape.blocker.key);
      edges.push_back({existing_node(escape.alternative), blocked, DependencyRule::Escape, group});
    }
  }
  // The endpoint level node of a declared channel.
  std::uint32_t channel_node(const EndpointChannel &channel) {
    return endpoint(channel.role == EndpointRole::Initiator, channel.endpoint,
                    channel.direction == ChannelDirection::Response);
  }
  // Minimum read response data room in bytes for one largest request on source s, from the same
  // SourcePlan fields that size the source engine. A write-only initiator receives no read data
  // (its write responses are counted by buffer_min_write_responses).
  static std::uint64_t buffer_min_bytes(const SourcePlan &s) {
    if (s.write_only)
      return 0;
    if (s.apb)
      return s.apb_bits / 8;
    if (s.external_protocol == Protocol::TlUl || s.external_protocol == Protocol::TlUh)
      return s.tl_max_transfer_bytes;
    const std::uint64_t beat = s.engine_bits / 8;
    if (s.external_protocol == Protocol::Wishbone || s.external_protocol == Protocol::Axi4Lite)
      return beat;
    if (s.ahb)
      return std::min<std::uint64_t>(beat << s.axi_len_bits.value_or(0), 1024);
    return std::min<std::uint64_t>(beat << s.axi_len_bits.value_or(0), 4096);
  }
  // Minimum write response entry count for one write on source s (one B entry on AXI, or one
  // write completion entry on single-channel protocols). A read-only initiator receives none.
  static std::uint64_t buffer_min_write_responses(const SourcePlan &s) {
    return s.read_only ? 0 : 1;
  }
  // Each declared wait: the awaited channel blocks the waiting one (external_wait). A buffer of
  // whole responses, with room reserved before each request, takes every response of its initiator:
  // the response has no wait, and the next request waits for the room instead.
  void declared_waits() {
    for (std::uint32_t c = 0; c < facts.components.size(); ++c)
      for (std::uint32_t w = 0; w < facts.components[c].waits.size(); ++w) {
        const auto &wait = facts.components[c].waits[w];
        const auto from = channel_node(wait.waits_for), waiting = channel_node(wait.channel);
        if (wait.buffer) {
          const auto &source = plan.sources[source_index(wait.channel.endpoint)];
          // ReserveBeforeRequest covers both R and B for a data-returning atomic AW.
          declared.push_back({c, w, from, endpoint(true, wait.channel.endpoint, false), waiting,
                              buffer_min_bytes(source), buffer_min_write_responses(source)});
        } else {
          declared.push_back({c, w, from, waiting, std::nullopt, std::nullopt, std::nullopt});
        }
        edge(from, declared.back().to, DependencyRule::External);
      }
    held_reads();
  }
  std::vector<DeclaredWait> declared;
  DependencyGraph finish() {
    std::vector<std::uint32_t> order(nodes.size());
    std::iota(order.begin(), order.end(), 0U);
    std::ranges::sort(order, [&](std::uint32_t x, std::uint32_t y) {
      return std::tie(nodes[x].kind, nodes[x].key) < std::tie(nodes[y].kind, nodes[y].key);
    });
    std::vector<std::uint32_t> position(nodes.size());
    DependencyGraph g;
    for (std::uint32_t i = 0; i < order.size(); ++i) {
      position[order[i]] = i;
      g.nodes.push_back(std::move(nodes[order[i]]));
    }
    for (auto &e : edges) {
      e.from = position[e.from];
      e.to = position[e.to];
    }
    const auto key = [](const DependencyEdge &e) {
      return std::tuple{e.from, e.to, static_cast<int>(e.rule), e.group};
    };
    std::ranges::sort(edges, {}, key);
    edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
    g.edges = std::move(edges);
    g.excluded = std::move(excluded);
    for (auto *table : {&model.heads, &model.grants})
      for (auto &row : *table)
        std::get<2>(row) = position[std::get<2>(row)];
    for (auto &row : model.contention)
      for (std::size_t i = 2; i < row.size(); ++i)
        row[i] = position[row[i]];
    g.model = std::move(model);
    for (auto &wait : declared) {
      wait.from = position[wait.from];
      wait.to = position[wait.to];
      if (wait.removed)
        wait.removed = position[*wait.removed];
    }
    g.declared = std::move(declared);
    for (auto &read : held_reads_)
      read.node = position[read.node];
    std::ranges::sort(held_reads_, {}, [](const HeldRead &h) {
      return std::tie(h.declared, h.node, h.source, h.target);
    });
    held_reads_.erase(std::unique(held_reads_.begin(), held_reads_.end()), held_reads_.end());
    g.held = std::move(held_reads_);
    g.components = facts.components;
    for (auto &[ends, routes] : causes)
      g.causes.push_back(
          {position[ends.first], position[ends.second], {routes.begin(), routes.end()}});
    std::ranges::sort(g.causes, {}, [](const auto &c) { return std::pair{c.from, c.to}; });
    for (const auto &[at, name] : shown)
      g.shown.emplace_back(position[at], name);
    std::ranges::sort(g.shown);
    for (const auto &n : plan.nodes)
      g.node_labels.emplace_back(n.id, n.name);
    std::ranges::sort(g.node_labels);
    return g;
  }
};

// The strongly connected components of nodes not yet live, each of two or more nodes or with a
// self edge, ascending.
class Tarjan {
public:
  Tarjan(const std::vector<std::vector<std::uint32_t>> &next, const std::vector<char> &stuck)
      : next(next), stuck(stuck), number(next.size(), 0), low(next.size(), 0),
        on_stack(next.size(), 0), step(next.size(), 0) {}
  std::vector<std::vector<std::uint32_t>> run() {
    for (std::uint32_t r = 0; r < next.size(); ++r)
      if (stuck[r] && !number[r])
        visit(r);
    std::ranges::sort(out);
    return std::move(out);
  }

private:
  const std::vector<std::vector<std::uint32_t>> &next;
  const std::vector<char> &stuck;
  std::vector<std::uint32_t> number, low;
  std::vector<char> on_stack;
  std::vector<std::size_t> step;
  std::vector<std::uint32_t> stack;
  std::vector<std::vector<std::uint32_t>> out;
  std::uint32_t counter = 0;

  void enter(std::uint32_t u, std::vector<std::uint32_t> &calls) {
    number[u] = low[u] = ++counter;
    stack.push_back(u);
    on_stack[u] = 1;
    calls.push_back(u);
  }
  void visit(std::uint32_t root) {
    std::vector<std::uint32_t> calls;
    enter(root, calls);
    while (!calls.empty()) {
      const auto u = calls.back();
      if (step[u] < next[u].size()) {
        const auto w = next[u][step[u]++];
        if (!stuck[w])
          continue;
        if (!number[w])
          enter(w, calls);
        else if (on_stack[w])
          low[u] = std::min(low[u], number[w]);
        continue;
      }
      calls.pop_back();
      if (!calls.empty())
        low[calls.back()] = std::min(low[calls.back()], low[u]);
      if (low[u] == number[u])
        close(u);
    }
  }
  void close(std::uint32_t u) {
    std::vector<std::uint32_t> component;
    std::uint32_t w = 0;
    do {
      w = stack.back();
      stack.pop_back();
      on_stack[w] = 0;
      component.push_back(w);
    } while (w != u);
    if (component.size() > 1 || std::ranges::find(next[u], u) != next[u].end()) {
      std::ranges::sort(component);
      out.push_back(std::move(component));
    }
  }
};

// The shortest path inside a component from start to a node with an edge to goal, by breadth
// first search in edge order. With start equal to goal it is the shortest cycle through that node.
std::vector<std::uint32_t> shortest_cycle(const std::vector<std::vector<std::uint32_t>> &next,
                                          const std::vector<std::uint32_t> &component,
                                          std::uint32_t goal, std::uint32_t start) {
  std::vector<std::uint32_t> inside(next.size(), 0);
  for (const auto u : component)
    inside[u] = 1;
  std::unordered_map<std::uint32_t, std::uint32_t> before;
  std::deque<std::uint32_t> todo{start};
  while (!todo.empty()) {
    const auto u = todo.front();
    todo.pop_front();
    for (const auto w : next[u]) {
      if (!inside[w])
        continue;
      if (w == goal) {
        std::vector<std::uint32_t> cycle{u};
        while (cycle.back() != start)
          cycle.push_back(before.at(cycle.back()));
        std::ranges::reverse(cycle);
        return cycle;
      }
      if (w != start && before.try_emplace(w, u).second)
        todo.push_back(w);
    }
  }
  return component;
}
// The cycle that a finding shows. A component with a declared wait shows the shortest cycle
// through its first such wait, from the awaited node; any other one the shortest cycle through
// its lowest node.
std::vector<std::uint32_t> finding_cycle(const DependencyGraph &graph,
                                         const std::vector<std::vector<std::uint32_t>> &next,
                                         const std::vector<std::uint32_t> &component) {
  const auto wait = std::ranges::find_if(graph.declared, [&](const DeclaredWait &w) {
    return std::ranges::binary_search(component, w.from) &&
           std::ranges::binary_search(component, w.to);
  });
  if (wait != graph.declared.end()) {
    if (wait->from == wait->to)
      return {wait->from};
    auto cycle = shortest_cycle(next, component, wait->from, wait->to);
    cycle.insert(cycle.begin(), wait->from);
    return cycle;
  }
  return shortest_cycle(next, component, component.front(), component.front());
}

struct GraphAnalysis {
  std::vector<std::vector<std::uint32_t>> next;
  std::vector<std::uint32_t> rank;
  std::vector<std::vector<std::uint32_t>> components;
};

// Ready-list reduction with alternative groups, then Tarjan over the remaining stuck nodes.
GraphAnalysis analyze_cycles(std::size_t n, const std::vector<DependencyEdge> &edges) {
  GraphAnalysis out;
  out.next.resize(n);
  out.rank.assign(n, 0);
  // needs[v]: the edges alone plus the groups of v still to be met.
  std::vector<std::uint32_t> needs(n, 0);
  std::vector<char> group_met;
  for (const auto &e : edges) {
    out.next[e.from].push_back(e.to);
    if (e.group >= group_met.size())
      group_met.resize(e.group + 1, 0);
    if (!e.group)
      ++needs[e.to];
  }
  std::vector<std::vector<std::pair<std::uint32_t, std::uint32_t>>> leaving(n); // to, group
  std::vector<std::vector<std::uint32_t>> group_members(group_met.size());
  for (const auto &e : edges) {
    leaving[e.from].emplace_back(e.to, e.group);
    if (e.group && std::ranges::find(group_members[e.group], e.to) == group_members[e.group].end())
      group_members[e.group].push_back(e.to);
  }
  for (std::uint32_t g = 1; g < group_members.size(); ++g)
    for (const auto v : group_members[g])
      ++needs[v];
  std::vector<std::uint32_t> ready;
  std::vector<char> stuck(n, 1);
  for (std::uint32_t v = 0; v < n; ++v)
    if (!needs[v]) {
      ready.push_back(v);
      stuck[v] = 0;
    }
  for (std::size_t i = 0; i < ready.size(); ++i) {
    const auto u = ready[i];
    for (const auto &[to, group] : leaving[u]) {
      if (group && group_met[group])
        continue;
      if (group)
        group_met[group] = 1;
      out.rank[to] = std::max(out.rank[to], out.rank[u] + 1);
      if (--needs[to] == 0) {
        ready.push_back(to);
        stuck[to] = 0;
      }
    }
  }
  out.components = Tarjan(out.next, stuck).run();
  return out;
}

bool is_endpoint_node(const DependencyNode &n) { return n.kind.starts_with("endpoint."); }

std::vector<DependencyRule> cycle_rules(const std::vector<DependencyEdge> &edges,
                                        const std::vector<std::uint32_t> &cycle) {
  std::vector<DependencyRule> rules;
  rules.reserve(cycle.size());
  for (std::size_t i = 0; i < cycle.size(); ++i) {
    const auto from = cycle[i], to = cycle[(i + 1) % cycle.size()];
    const auto e = std::ranges::lower_bound(edges, std::pair{from, to}, {},
                                            [](const auto &x) { return std::pair{x.from, x.to}; });
    rules.push_back(e->rule);
  }
  return rules;
}

std::string escaped(std::string_view text) {
  std::string out;
  for (const char c : text)
    if (c == '"' || c == '\\')
      out.append({'\\', c});
    else
      out.push_back(c);
  return out;
}
std::string quoted(std::string_view text) { return "\"" + escaped(text) + "\""; }
} // namespace

const DependencyRuleInfo &dependency_rule(DependencyRule rule) {
  return rule_table.at(static_cast<std::size_t>(rule));
}

DependencyFacts dependency_facts(const NetworkPlan &plan) {
  DependencyFacts facts;
  facts.interleaved = interleaved_targets(plan);
  facts.reassembles = reassembling_sources(plan, facts.interleaved);
  for (unsigned si = 0; si < plan.sources.size(); ++si) {
    const auto &s = plan.sources[si];
    // The clamp can retain a read grant while gathering a word. A write response is one beat.
    facts.segment_ends.push_back(!s.clamp || s.write_only || s.outstanding <= 1 ||
                                 s.outstanding_ids <= 1 || facts.reassembles[si]);
  }
  return facts;
}

DependencyGraph build_dependency_graph(const NetworkPlan &plan, const DependencyFacts &facts) {
  return DependencyBuilder(plan, facts).run();
}

DependencyReport check_dependency_graph(DependencyGraph &graph) {
  const auto analysis = analyze_cycles(graph.nodes.size(), graph.edges);
  DependencyReport report;
  report.cycle_sets = analysis.components.size();
  for (const auto &component : analysis.components) {
    if (report.findings.size() == finding_limit)
      break;
    DependencyFinding finding;
    finding.cycle = finding_cycle(graph, analysis.next, component);
    finding.rules = cycle_rules(graph.edges, finding.cycle);
    finding.level = std::string(dependency_rule(finding.rules.front()).level);
    report.findings.push_back(std::move(finding));
  }
  for (std::uint32_t v = 0; v < graph.nodes.size(); ++v)
    graph.nodes[v].rank = report.findings.empty() ? analysis.rank[v] : 0;
  return report;
}

EndpointView endpoint_view(const DependencyGraph &graph) {
  EndpointView view;
  for (const auto &e : graph.edges) {
    if (e.from >= graph.nodes.size() || e.to >= graph.nodes.size())
      throw std::logic_error("Dependency edge index out of range");
    const bool endpoint_rule = dependency_rule(e.rule).level == "endpoint";
    const bool from_endpoint = is_endpoint_node(graph.nodes[e.from]);
    const bool to_endpoint = is_endpoint_node(graph.nodes[e.to]);
    if (endpoint_rule && (!from_endpoint || !to_endpoint))
      throw std::logic_error("Endpoint rule edge crosses the endpoint view boundary");
    if (!endpoint_rule && (from_endpoint || to_endpoint))
      throw std::logic_error("Non-endpoint edge crosses the endpoint view boundary");
    if (endpoint_rule) {
      view.edges.push_back(e);
      view.nodes.push_back(e.from);
      view.nodes.push_back(e.to);
    }
  }
  std::ranges::sort(view.nodes);
  view.nodes.erase(std::unique(view.nodes.begin(), view.nodes.end()), view.nodes.end());
  return view;
}

EndpointViewReport check_endpoint_view(const DependencyGraph &graph) {
  const auto view = endpoint_view(graph);
  if (view.edges.empty())
    return {};
  const auto compact = [&](std::uint32_t id) {
    return static_cast<std::uint32_t>(std::ranges::lower_bound(view.nodes, id) -
                                      view.nodes.begin());
  };
  std::vector<DependencyEdge> edges;
  edges.reserve(view.edges.size());
  std::ranges::transform(view.edges, std::back_inserter(edges), [&](const DependencyEdge &e) {
    return DependencyEdge{compact(e.from), compact(e.to), e.rule, e.group};
  });
  const auto analysis = analyze_cycles(view.nodes.size(), edges);
  EndpointViewReport report;
  if (analysis.components.empty())
    return report;
  for (const auto &component : analysis.components) {
    std::vector<std::uint32_t> original;
    original.reserve(component.size());
    std::ranges::transform(component, std::back_inserter(original),
                           [&](std::uint32_t u) { return view.nodes[u]; });
    const auto wait = std::ranges::find_if(graph.declared, [&](const DeclaredWait &w) {
      return std::ranges::binary_search(original, w.from) &&
             std::ranges::binary_search(original, w.to);
    });
    // A read that a declared wait stops part way has the wait at a step of its response path.
    const auto read = std::ranges::find_if(graph.held, [&](const HeldRead &h) {
      return std::ranges::binary_search(original, graph.declared[h.declared].from) &&
             std::ranges::binary_search(original, h.node);
    });
    std::vector<std::uint32_t> compact_cycle;
    EndpointCycle entry;
    if (wait != graph.declared.end() || read != graph.held.end()) {
      const bool direct = wait != graph.declared.end();
      entry.declared_wait =
          direct ? static_cast<std::size_t>(wait - graph.declared.begin()) : read->declared;
      const auto from = compact(graph.declared[*entry.declared_wait].from),
                 to = compact(direct ? wait->to : read->node);
      if (from == to) {
        compact_cycle = {from};
      } else {
        compact_cycle = shortest_cycle(analysis.next, component, from, to);
        compact_cycle.insert(compact_cycle.begin(), from);
      }
    } else {
      compact_cycle =
          shortest_cycle(analysis.next, component, component.front(), component.front());
    }
    entry.finding.cycle.reserve(compact_cycle.size());
    std::ranges::transform(compact_cycle, std::back_inserter(entry.finding.cycle),
                           [&](std::uint32_t u) { return view.nodes[u]; });
    entry.finding.rules = cycle_rules(view.edges, entry.finding.cycle);
    entry.finding.level = std::string(dependency_rule(entry.finding.rules.front()).level);
    report.cycles.push_back(std::move(entry));
  }
  std::ranges::sort(report.cycles, [](const EndpointCycle &a, const EndpointCycle &b) {
    if (a.declared_wait.has_value() != b.declared_wait.has_value())
      return a.declared_wait.has_value();
    if (a.declared_wait && *a.declared_wait != *b.declared_wait)
      return *a.declared_wait < *b.declared_wait;
    return a.finding.cycle < b.finding.cycle;
  });
  return report;
}

namespace {
// "in 3 request routes: a to b, c to d and 1 more"
std::string route_cause(const std::vector<std::string> &routes, DependencyRule rule,
                        std::size_t contributor_limit) {
  const bool response = rule == DependencyRule::ResponsePath;
  auto text = std::to_string(routes.size()) + (response ? " response" : " request") +
              (routes.size() == 1 ? " route" : " routes");
  const auto listed =
      contributor_limit == 0 ? routes.size() : std::min(routes.size(), contributor_limit);
  for (std::size_t k = 0; k < listed; ++k)
    text += (k ? ", " : ": ") + routes[k];
  if (listed < routes.size())
    text += " and " + std::to_string(routes.size() - listed) + " more";
  return text;
}
// The fix of a cycle through a declared wait. A cycle closed by one route's own path requires
// disconnecting that endpoint pair, a wait on a link or a switch output goes when its routes take
// other paths, a wait between two endpoints only when its routes do not exist, and a cycle of
// declared waits alone only in the component.
std::string declared_fix(bool steps, bool routed, bool self_loop) {
  const std::string component =
      "change the component so that a declared wait of this cycle does not exist.";
  if (steps && !self_loop)
    return "Fix: take every listed route of one wait off its link or output, or " + component;
  if (routed)
    return "Fix: disconnect the endpoint pair of every listed route of one wait, or " + component;
  return "Fix: " + component;
}
// The report of a cycle through a declared wait (docs/external-components.md#rejected-cycles): one
// line for each wait in cycle order, with the routes or the declarations that give it. Empty for
// a cycle without a declared wait.
std::vector<std::string> declared_cycle(const DependencyGraph &g, const DependencyFinding &f,
                                        std::size_t contributor_limit) {
  const auto declarations = [&](std::uint32_t from, std::uint32_t to) {
    std::string text;
    for (const auto &w : g.declared)
      if (w.from == from && w.to == to)
        text += (text.empty() ? "external component " : ", external component ") +
                g.components[w.component].name + " at external_components[" +
                std::to_string(w.component) + "].waits[" + std::to_string(w.wait) + "]";
    return text;
  };
  const auto name = [&](std::uint32_t node) {
    const auto at =
        std::ranges::lower_bound(g.shown, node, {}, [](const auto &s) { return s.first; });
    return at != g.shown.end() && at->first == node ? at->second
                                                    : g.nodes[node].kind + " " + g.nodes[node].key;
  };
  std::vector<std::string> lines;
  std::vector<std::string> common_routes;
  bool declared = false, routed = false, steps = false, all_routed = true;
  const HeldRead *read = nullptr;
  for (std::size_t i = 0; i < f.cycle.size(); ++i) {
    const auto from = f.cycle[i], to = f.cycle[(i + 1) % f.cycle.size()];
    auto cause = declarations(from, to);
    if (cause.empty()) {
      // The wait of a read that the target answers in several transfers, at a step of its path.
      const auto held = std::ranges::find_if(g.held, [&](const HeldRead &h) {
        return g.declared[h.declared].from == from && h.node == to;
      });
      if (held != g.held.end()) {
        const auto &w = g.declared[held->declared];
        cause = "a read of target " + held->target + " by initiator " + held->source +
                " that takes several transfers and keeps this path between them, external "
                "component " +
                g.components[w.component].name + " at external_components[" +
                std::to_string(w.component) + "].waits[" + std::to_string(w.wait) + "]";
        read = read ? read : &*held;
      }
    }
    declared = declared || !cause.empty();
    if (cause.empty()) {
      if (const auto at =
              std::ranges::lower_bound(g.causes, std::pair{from, to}, {},
                                       [](const auto &c) { return std::pair{c.from, c.to}; });
          at != g.causes.end() && at->from == from && at->to == to) {
        cause = route_cause(at->routes, f.rules[i], contributor_limit);
        if (!routed) {
          common_routes = at->routes;
        } else {
          std::vector<std::string> kept;
          std::ranges::set_intersection(common_routes, at->routes, std::back_inserter(kept));
          common_routes = std::move(kept);
        }
        routed = true;
      } else {
        all_routed = false;
      }
    }
    const auto &kind = g.nodes[to].kind;
    steps = steps || kind == "endpoint.link" || kind == "endpoint.output";
    lines.push_back(name(to) + " waits for " + name(from) + " in " +
                    (cause.empty() ? "a dependency outside the network" : cause));
  }
  if (!declared)
    return {};
  const bool self_loop = routed && all_routed && !common_routes.empty();
  if (read && (read->limit || read->own))
    lines.push_back(
        "Fix: " +
        (read->limit ? "limit the read packets of " + read->source + " at " + read->target +
                           " to one transfer with transport.packet_limits, "
                     : std::string()) +
        (read->own ? "set max_outstanding of " + read->source + " to 1, " : std::string()) +
        "or change the component so that a declared wait of this cycle does not exist.");
  else
    lines.push_back(declared_fix(steps, routed, self_loop));
  return lines;
}

bool is_helper_kind(std::string_view kind) {
  return kind.starts_with("target.behind") || kind == "grant.before" || kind == "grant.after" ||
         kind == "grant.other";
}

std::string switch_label(const DependencyGraph &g, std::string_view id) {
  const auto at = std::ranges::lower_bound(
      g.node_labels, id, {}, [](const auto &p) -> std::string_view { return p.first; });
  return at != g.node_labels.end() && at->first == id ? at->second : std::string(id);
}

std::string scope_label(std::string_view scope) {
  if (scope == "req/")
    return "request";
  if (scope == "rsp/")
    return "response";
  if (scope == "wreq/")
    return "write request";
  if (scope == "rreq/")
    return "read request";
  if (scope == "wrsp/")
    return "write response";
  if (scope == "rrsp/")
    return "read response";
  return std::string(scope);
}

std::pair<std::string_view, std::string> split_way(std::string_view key) {
  if (key.ends_with("/read"))
    return {key.substr(0, key.size() - 5), " (read)"};
  if (key.ends_with("/write"))
    return {key.substr(0, key.size() - 6), " (write)"};
  return {key, ""};
}

std::string format_scoped_hop(const DependencyGraph &g, std::string_view key,
                              std::string_view what) {
  const auto slash = key.find('/');
  if (slash == std::string_view::npos)
    return std::string(what) + " " + std::string(key);
  const auto scope = key.substr(0, slash + 1);
  auto rest = key.substr(slash + 1);
  std::string suffix;
  if (rest.ends_with("/read")) {
    rest = rest.substr(0, rest.size() - 5);
    suffix = " for reads";
  }
  const auto gt = rest.find('>');
  if (gt == std::string_view::npos)
    return scope_label(scope) + " " + std::string(what) + " " + switch_label(g, rest) + suffix;
  const auto from = switch_label(g, rest.substr(0, gt));
  const auto to = switch_label(g, rest.substr(gt + 1));
  return scope_label(scope) + " " + std::string(what) + " " + from + " -> " + to + suffix;
}

std::string format_holder(const DependencyGraph &g, std::string_view holder, bool response) {
  if (holder.starts_with("endpoint/"))
    return std::string(response ? "target " : "initiator ") + std::string(holder.substr(9));
  if (holder.starts_with("node/"))
    return "switch " + switch_label(g, holder.substr(5));
  return std::string(holder);
}

std::pair<std::string_view, std::string_view> split_grant_key(std::string_view key) {
  if (const auto ep = key.find("/endpoint/"); ep != std::string_view::npos)
    return {key.substr(0, ep), key.substr(ep + 1)};
  if (const auto nd = key.find("/node/"); nd != std::string_view::npos)
    return {key.substr(0, nd), key.substr(nd + 1)};
  return {key, {}};
}

std::string format_target_pair(std::string_view key, std::string_view lead) {
  const auto [base, way] = split_way(key);
  const auto first = base.find('/');
  if (first == std::string_view::npos)
    return std::string(lead) + " of target " + std::string(base) + way;
  const auto target = base.substr(0, first);
  const auto rest = base.substr(first + 1);
  if (rest.starts_with("flow")) {
    if (const auto second = rest.find('/'); second != std::string_view::npos)
      return std::string(lead) + " of target " + std::string(target) + " flow " +
             std::string(rest.substr(4, second - 4)) + " for initiator " +
             std::string(rest.substr(second + 1)) + way;
  }
  return std::string(lead) + " of target " + std::string(target) + " for initiator " +
         std::string(rest) + way;
}

std::string format_stage_key(const DependencyGraph &g, std::string_view key) {
  const auto slash = key.find('/');
  if (slash == std::string_view::npos)
    return std::string(key);
  const auto rest = key.substr(slash + 1);
  const auto scope_end = rest.find('/');
  if (scope_end == std::string_view::npos)
    return std::string(key);
  const auto scope = rest.substr(0, scope_end + 1);
  if (!graph_scoped(scope))
    return std::string(key);
  const auto after_scope = rest.substr(scope_end + 1);
  const auto tail_slash = after_scope.find('/');
  const auto link_part =
      tail_slash == std::string_view::npos ? after_scope : after_scope.substr(0, tail_slash);
  const auto gt = link_part.find('>');
  if (gt == std::string_view::npos)
    return std::string(key);
  const auto from = switch_label(g, link_part.substr(0, gt));
  const auto to = switch_label(g, link_part.substr(gt + 1));
  std::string out = scope_label(scope) + " link " + from + " -> " + to;
  if (tail_slash != std::string_view::npos)
    out += " (" + std::string(after_scope.substr(tail_slash + 1)) + ")";
  return out;
}

std::string hardware_node_name(const DependencyGraph &g, std::uint32_t id) {
  const auto &n = g.nodes[id];
  const std::string_view k = n.kind, key = n.key;
  if (k == "grant.held" || k == "output.wire") {
    const auto [out_key, holder] = split_grant_key(key);
    const bool response = response_scope(out_key);
    if (k == "grant.held")
      return "grant of " + format_scoped_hop(g, out_key, "output") + " held by " +
             format_holder(g, holder, response);
    return "wire of " + format_scoped_hop(g, out_key, "output") + " from " +
           format_holder(g, holder, response);
  }
  if (k == "link.word")
    return "word on " + format_scoped_hop(g, key, "link");
  if (k == "join.held") {
    const auto [base, way] = split_way(key);
    const auto dir = way == " (read)" ? "reads" : way == " (write)" ? "writes" : "";
    if (n.component.starts_with("target/"))
      return "join grant of target " + std::string(base) +
             (dir[0] ? std::string(" for ") + dir : "");
    return "join grant " + std::string(base) + (dir[0] ? std::string(" for ") + dir : "");
  }
  if (k == "target.join") {
    const auto [base, way] = split_way(key);
    return "join word of target " + std::string(base) + way;
  }
  if (k == "target.head")
    return format_target_pair(key, "response head");
  if (k == "target.pool" && key.ends_with("/dispatch"))
    return "dispatch admission of target " + std::string(key.substr(0, key.rfind('/')));
  if (k == "target.pool")
    return "context pool of target " + std::string(key);
  if (k == "source.merge")
    return "request merger of initiator " + std::string(key);
  if (k == "source.entry") {
    const auto [base, way] = split_way(key);
    return "request head of initiator " + std::string(base) + way;
  }
  if (k == "source.fragment") {
    const auto [base, way] = split_way(key);
    return "request fragment of initiator " + std::string(base) + way;
  }
  if (k == "source.pool")
    return "unit pool of initiator " + std::string(key);
  if (k == "source.id_table")
    return "ID table of initiator " + std::string(key);
  if (k == "source.return")
    return "response return of initiator " + std::string(key);
  if (k == "source.staging") {
    const auto [base, way] = split_way(key);
    return "response staging of initiator " + std::string(base) + way;
  }
  if (k == "gather.single") {
    const auto [base, way] = split_way(key);
    return "single-read gather of initiator " + std::string(base) + way;
  }
  if (k == "gather.tag") {
    const auto [base, way] = split_way(key);
    return "per-read gather of initiator " + std::string(base) + way;
  }
  if (k == "marker.control")
    return "marker control of initiator " + std::string(key);
  if (k == "marker.packet")
    return "marker packet hold of initiator " + std::string(key);
  if (k == "merge.single")
    return "single-read upsize merge of target " + std::string(key);
  if (k == "merge.stored")
    return format_target_pair(key, "stored upsize word");
  if (k == "occupancy.pipe")
    return "pipe stage on " + format_stage_key(g, key);
  if (k == "occupancy.adapter")
    return "width adapter on " + format_stage_key(g, key);
  if (k == "occupancy.crossing")
    return "clock crossing on " + format_stage_key(g, key);
  if (k == "occupancy.endpoint_pipe")
    return "endpoint pipe " + std::string(key);
  if (k == "log_bank.output")
    return "log bank output " + std::string(key);
  if (k == "logger.slot")
    return "error logger slot " + std::string(key);
  if (k == "logger.assembly")
    return "error logger assembly " + std::string(key);
  if (k == "observe.head")
    return "observation head " + std::string(key);
  if (k == "env.consumer") {
    const auto [base, way] = split_way(key);
    return "initiator " + std::string(base) + " response consumer" + way;
  }
  if (k == "env.source_data")
    return "initiator " + std::string(key) + " write data";
  if (k == "env.target_request")
    return "target " + std::string(key) + " request acceptance";
  if (k == "env.target_response")
    return "target " + std::string(key) + " response source";
  if (k == "env.bank_done")
    return "log bank " + std::string(key) + " bus completion";
  if (k == "env.logger_wait")
    return "error logger " + std::string(key) + " drain";
  if (const auto at =
          std::ranges::lower_bound(g.shown, id, {}, [](const auto &s) { return s.first; });
      at != g.shown.end() && at->first == id)
    return at->second;
  if (k == "endpoint.source.req")
    return "initiator " + std::string(key) + " request";
  if (k == "endpoint.source.rsp")
    return "initiator " + std::string(key) + " response";
  if (k == "endpoint.target.req")
    return "target " + std::string(key) + " request";
  if (k == "endpoint.target.rsp")
    return "target " + std::string(key) + " response";
  if (k == "endpoint.link")
    return format_scoped_hop(g, key, "link");
  if (k == "endpoint.output")
    return format_scoped_hop(g, key, "output");
  return n.kind + " " + n.key;
}

std::string arbiter_subject_of(const DependencyGraph &g, const DependencyNode &n) {
  if (n.kind != "grant.held")
    return {};
  const auto out_key = split_grant_key(n.key).first;
  const auto slash = out_key.find('/');
  if (slash == std::string_view::npos)
    return {};
  const auto scope = out_key.substr(0, slash + 1);
  auto rest = out_key.substr(slash + 1);
  const bool mixed_read = rest.ends_with("/read");
  if (mixed_read)
    rest = rest.substr(0, rest.size() - 5);
  const auto gt = rest.find('>');
  if (gt == std::string_view::npos)
    return {};
  const auto from = switch_label(g, rest.substr(0, gt));
  const auto to_raw = rest.substr(gt + 1);
  const auto to_it = std::ranges::lower_bound(
      g.node_labels, to_raw, {}, [](const auto &p) -> std::string_view { return p.first; });
  const std::string to = to_it != g.node_labels.end() && to_it->first == to_raw
                             ? "node/" + to_it->second
                             : "endpoint/" + std::string(to_raw);
  const bool response = response_scope(scope);
  const bool read_lane = mixed_read || scope == graph_scope(response, Carried::Reads);
  return std::string(response ? "response/" : "request/") + from + ">" + to +
         (read_lane ? "/read" : "");
}
} // namespace

std::vector<std::string> dependency_explanation(const DependencyGraph &graph,
                                                const DependencyFinding &finding,
                                                std::size_t contributor_limit) {
  if (auto lines = declared_cycle(graph, finding, contributor_limit); !lines.empty())
    return lines;
  std::vector<std::string> lines;
  auto has = [&](DependencyRule rule) {
    return std::ranges::find(finding.rules, rule) != finding.rules.end();
  };
  const auto n = finding.cycle.size();
  std::vector<std::size_t> real;
  for (std::size_t i = 0; i < n; ++i)
    if (!is_helper_kind(graph.nodes[finding.cycle[i]].kind))
      real.push_back(i);
  std::set<std::string> subjects{"network"};
  const auto record_subject = [&](std::uint32_t id) {
    const auto &node = graph.nodes[id];
    if (!node.component.empty())
      subjects.insert(node.component);
    if (const auto arb = arbiter_subject_of(graph, node); !arb.empty())
      subjects.insert(arb);
  };
  if (real.empty()) {
    for (std::size_t i = 0; i < n; ++i) {
      const auto blocker = finding.cycle[i], blocked = finding.cycle[(i + 1) % n];
      const auto &info = dependency_rule(finding.rules[i]);
      lines.push_back(hardware_node_name(graph, blocked) + " waits for " +
                      hardware_node_name(graph, blocker) + " (" + std::string(info.id) + " " +
                      std::string(info.name) + ")");
      record_subject(blocker);
      record_subject(blocked);
    }
  } else {
    for (std::size_t k = 0; k < real.size(); ++k) {
      const auto start = real[k], stop = real[(k + 1) % real.size()];
      const auto blocker = finding.cycle[start], blocked = finding.cycle[stop];
      bool via_queue = false;
      DependencyRule end_rule = finding.rules[start];
      for (std::size_t step = start;;) {
        const auto next = (step + 1) % n;
        end_rule = finding.rules[step];
        if (next != stop && end_rule == DependencyRule::QueueOrder)
          via_queue = true;
        if (next == stop)
          break;
        step = next;
      }
      const auto &info = dependency_rule(end_rule);
      auto rule_text = std::string(info.id) + " " + std::string(info.name);
      if (via_queue && end_rule != DependencyRule::QueueOrder) {
        const auto &qinfo = dependency_rule(DependencyRule::QueueOrder);
        rule_text += " via " + std::string(qinfo.id) + " " + std::string(qinfo.name);
      }
      lines.push_back(hardware_node_name(graph, blocked) + " waits for " +
                      hardware_node_name(graph, blocker) + " (" + rule_text + ")");
      record_subject(blocker);
      record_subject(blocked);
    }
  }
  for (const auto &x : graph.excluded)
    if (subjects.contains(x.subject))
      lines.push_back("Exclusion " + x.rule + " on " + x.subject +
                      (x.liveness.empty() ? "" : " (liveness " + x.liveness + ")"));
  for (const auto &u : graph.unmet)
    if (subjects.contains(u.subject))
      lines.push_back("Unmet completion premise " + u.clause + " on " + u.subject + ": " +
                      u.reason);
  if (has(DependencyRule::Continuation))
    lines.push_back("Fix: a response output stays with a target between two words of a read toward "
                    "a source that gathers one read at a time, and that target's next word waits "
                    "behind a word for another output. Lower that source's max_outstanding to 1, "
                    "or reach those targets with max_outstanding 1.");
  else if (has(DependencyRule::External))
    lines.push_back("Fix: remove the dependency outside the network from this loop.");
  else
    lines.push_back("Fix: change the routes or the topology so these waits form no loop.");
  return lines;
}

std::string fnv1a64(std::string_view text) {
  std::uint64_t h = 0xcbf29ce484222325ULL;
  for (const unsigned char c : text) {
    h ^= c;
    h *= 0x100000001b3ULL;
  }
  std::string out = "fnv1a64:";
  for (int shift = 60; shift >= 0; shift -= 4)
    out.push_back("0123456789abcdef"[(h >> shift) & 15]);
  return out;
}

namespace {
void emit_rules(std::string &o) {
  o += " \"rules\": [\n";
  for (std::size_t i = 0; i < rule_table.size(); ++i)
    o += "  {\"id\": " + quoted(rule_table[i].id) + ", \"name\": " + quoted(rule_table[i].name) +
         ", \"level\": " + quoted(rule_table[i].level) + "}" +
         (i + 1 < rule_table.size() ? ",\n" : "\n");
  o += " ],\n";
}
void emit_nodes(std::string &o, const DependencyGraph &g) {
  o += " \"nodes\": [\n";
  for (std::size_t i = 0; i < g.nodes.size(); ++i) {
    const auto &n = g.nodes[i];
    o += "  {\"kind\": " + quoted(n.kind) + ", \"key\": " + quoted(n.key);
    if (!n.component.empty())
      o += ", \"component\": " + quoted(n.component);
    o += ", \"domain\": " + quoted(n.domain);
    if (!n.binding.empty())
      o += ", \"binding\": " + quoted(n.binding);
    o += ", \"rank\": " + std::to_string(n.rank) + "}" + (i + 1 < g.nodes.size() ? ",\n" : "\n");
  }
  o += " ],\n";
}
void emit_edges(std::string &o, const DependencyGraph &g) {
  o += " \"edges\": [\n";
  for (std::size_t i = 0; i < g.edges.size(); ++i) {
    const auto &e = g.edges[i];
    o += "  [" + std::to_string(e.from) + "," + std::to_string(e.to) + "," +
         quoted(dependency_rule(e.rule).id) + "," + std::to_string(e.group) + "]" +
         (i + 1 < g.edges.size() ? ",\n" : "\n");
  }
  o += " ],\n";
}
void emit_excluded(std::string &o, const DependencyGraph &g) {
  o += " \"excluded\": [\n";
  for (std::size_t i = 0; i < g.excluded.size(); ++i) {
    const auto &x = g.excluded[i];
    o += "  {\"rule\": " + quoted(x.rule) + ", \"subject\": " + quoted(x.subject) +
         ", \"edges\": " + std::to_string(x.edges) + ", \"liveness\": " + quoted(x.liveness) + "}" +
         (i + 1 < g.excluded.size() ? ",\n" : "\n");
  }
  o += " ],\n";
}
void emit_environment(std::string &o, const DependencyGraph &g) {
  o += " \"environment\": [\n";
  bool first = true;
  for (std::size_t i = 0; i < g.nodes.size(); ++i)
    if (const auto a = assumption_of(g.nodes[i].kind); !a.empty()) {
      o += std::string(first ? "" : ",\n") + "  {\"node\": " + std::to_string(i) +
           ", \"assumption\": " + quoted(a) + "}";
      first = false;
    }
  o += "\n ],\n";
}
// The declared external components, each wait with the edge it adds; absent without any.
void emit_components(std::string &o, const DependencyGraph &g) {
  if (g.components.empty())
    return;
  const auto name_list = [](const std::vector<std::string> &list) {
    std::string t = "[";
    for (std::size_t i = 0; i < list.size(); ++i)
      t += (i ? ", " : "") + quoted(list[i]);
    return t + "]";
  };
  const auto channel = [](const EndpointChannel &c) {
    return std::string("{") +
           (c.role == EndpointRole::Initiator ? "\"initiator\": " : "\"target\": ") +
           quoted(c.endpoint) + ", \"direction\": " +
           (c.direction == ChannelDirection::Request ? "\"request\"}" : "\"response\"}");
  };
  o += " \"external_components\": [\n";
  auto edge = g.declared.begin();
  for (std::size_t i = 0; i < g.components.size(); ++i) {
    const auto &c = g.components[i];
    o += "  {\"name\": " + quoted(c.name) + ", \"initiators\": " + name_list(c.initiators) +
         ", \"targets\": " + name_list(c.targets) + ", \"waits\": [";
    for (std::size_t k = 0; k < c.waits.size(); ++k, ++edge) {
      o += std::string(k ? ",\n" : "\n") + "   {\"channel\": " + channel(c.waits[k].channel) +
           ", \"waits_for\": " + channel(c.waits[k].waits_for);
      if (c.waits[k].buffer)
        o += ", \"buffer\": {\"admission\": \"reserve_before_request\", \"release\": "
             "\"after_awaited_transfer\"}, \"min_bytes\": " +
             std::to_string(edge->min_bytes.value_or(0)) +
             ", \"min_write_responses\": " + std::to_string(edge->min_write_responses.value_or(0));
      if (edge->removed)
        o += ", \"removed\": [" + std::to_string(edge->from) + "," +
             std::to_string(*edge->removed) + "]";
      o += ", \"edge\": [" + std::to_string(edge->from) + "," + std::to_string(edge->to) + "]}";
    }
    o += std::string(c.waits.empty() ? "]}" : "\n  ]}") +
         (i + 1 < g.components.size() ? ",\n" : "\n");
  }
  o += " ],\n";
}
template <class Rows, class Row>
void emit_rows(std::string &o, std::string_view name, const Rows &rows, Row row) {
  o += "  " + quoted(name) + ": [";
  bool first = true;
  for (const auto &r : rows) {
    o += (first ? "" : ",") + row(r);
    first = false;
  }
  o += "],\n";
}
void emit_model(std::string &o, const DependencyModel &m) {
  o += " \"model\": ";
  if (!m.present) {
    o += "null,\n \"model_omitted\": " + quoted(m.omitted) + ",\n";
    return;
  }
  const auto triple = [](const auto &t) {
    return "[" + std::to_string(std::get<0>(t)) + "," + std::to_string(std::get<1>(t)) + "," +
           std::to_string(std::get<2>(t)) + "]";
  };
  const auto pair = [](const auto &t) {
    return "[" + std::to_string(std::get<0>(t)) + "," + std::to_string(std::get<1>(t)) + "]";
  };
  const auto number = [](auto v) { return std::to_string(v); };
  const auto named = [](const auto &t) { return quoted(t.second); };
  o += "{\n";
  emit_rows(o, "caps", m.caps, pair);
  emit_rows(o, "pool_caps", m.pool_caps, pair);
  emit_rows(o, "routes", m.routes, triple);
  emit_rows(o, "nexts", m.nexts, pair);
  emit_rows(o, "pools", m.pools, triple);
  emit_rows(o, "endpoints", m.endpoints, number);
  emit_rows(o, "may_hold", m.may_hold, pair);
  emit_rows(o, "contig", m.contig, number);
  emit_rows(o, "cross", m.cross, number);
  emit_rows(o, "bound", m.bound, number);
  emit_rows(o, "ahead", m.ahead, pair);
  emit_rows(o, "answers", m.answers, pair);
  emit_rows(o, "contention", m.contention, [](const auto &r) {
    std::string t = "[";
    for (std::size_t i = 0; i < r.size(); ++i)
      t += (i ? "," : "") + std::to_string(r[i]);
    return t + "]";
  });
  o += "  \"holds\": [";
  bool first = true;
  for (const auto &[a, b, n] : m.heads) {
    o += std::string(first ? "" : ",") + "{\"head\": [" + std::to_string(a) + "," +
         std::to_string(b) + "], \"node\": " + std::to_string(n) + "}";
    first = false;
  }
  for (const auto &[a, b, n] : m.grants) {
    o += std::string(first ? "" : ",") + "{\"grant\": [" + std::to_string(a) + "," +
         std::to_string(b) + "], \"node\": " + std::to_string(n) + "}";
    first = false;
  }
  o += "],\n  \"hints\": [],\n";
  emit_rows(o, "slots", m.slots, named);
  emit_rows(o, "outputs", m.outputs, named);
  emit_rows(o, "destinations", m.destinations, named);
  o.erase(o.size() - 2);
  o += "\n },\n";
}
// Whether the model's completion theorems describe this network: only with a model and with every
// clause of `Fair` provided by the generated logic. Otherwise the clauses it breaks.
void emit_completion(std::string &o, const DependencyGraph &g) {
  o += " \"completion\": {\n  \"theorems\": [\"completes\", \"delivered\"],\n  \"applies\": ";
  o += g.model.present && g.unmet.empty() ? "true" : "false";
  o += ",\n  \"unmet\": [";
  for (std::size_t i = 0; i < g.unmet.size(); ++i) {
    const auto &u = g.unmet[i];
    o += std::string(i ? ",\n" : "\n") + "   {\"clause\": " + quoted(u.clause) +
         ", \"subject\": " + quoted(u.subject) + ", \"reason\": " + quoted(u.reason) + "}";
  }
  o += g.unmet.empty() ? "]\n },\n" : "\n  ]\n },\n";
}
void emit_result(std::string &o, const DependencyGraph &g, const DependencyReport &r) {
  o += " \"result\": {\n  \"status\": ";
  o += quoted(r.findings.empty() ? "no_cycle" : "cycle");
  o += ",\n  \"cycle_sets\": " + std::to_string(r.cycle_sets) + ",\n  \"findings\": [";
  for (std::size_t i = 0; i < r.findings.size(); ++i) {
    const auto &f = r.findings[i];
    o += std::string(i ? ",\n" : "\n") + "   {\"level\": " + quoted(f.level) + ", \"cycle\": [";
    for (std::size_t k = 0; k < f.cycle.size(); ++k)
      o += (k ? "," : "") + std::to_string(f.cycle[k]);
    o += "], \"rules\": [";
    for (std::size_t k = 0; k < f.rules.size(); ++k)
      o += (k ? "," : "") + quoted(dependency_rule(f.rules[k]).id);
    o += "], \"explanation\": [";
    const auto lines = dependency_explanation(g, f);
    for (std::size_t k = 0; k < lines.size(); ++k)
      o += (k ? "," : "") + quoted(lines[k]);
    o += "]}";
  }
  o += r.findings.empty() ? "]\n }\n" : "\n  ]\n }\n";
}
} // namespace

std::string dependency_graph_json(const DependencyGraph &graph, const DependencyReport &report,
                                  std::string_view module, std::string_view generator,
                                  std::string_view rtl_fingerprint,
                                  std::string_view plan_fingerprint) {
  std::string o = "{\n \"format\": \"nocloom.dependency\",\n \"format_version\": 2,\n";
  o += " \"generator\": " + quoted(generator) + ",\n \"module\": " + quoted(module) + ",\n";
  o += " \"orientation\": \"blocker_to_blocked\",\n";
  o += " \"fingerprints\": {\"rtl\": " + quoted(rtl_fingerprint) +
       ", \"plan\": " + quoted(plan_fingerprint) + "},\n";
  emit_rules(o);
  emit_nodes(o, graph);
  emit_edges(o, graph);
  emit_excluded(o, graph);
  emit_environment(o, graph);
  emit_components(o, graph);
  emit_model(o, graph.model);
  emit_completion(o, graph);
  emit_result(o, graph, report);
  o += "}\n";
  return o;
}

Status endpoint_view_gate(const DependencyGraph &graph, const EndpointViewReport &report,
                          const ValidationOptions &limits) {
  if (report.cycles.empty())
    return Status::success({});
  const std::size_t limit = std::max(limits.cycle_limit, 1U);
  std::vector<Diagnostic> out;
  std::size_t declared_reported = 0, declared_omitted = 0;
  for (const auto &entry : report.cycles) {
    if (!entry.declared_wait)
      continue;
    if (declared_reported >= limit) {
      ++declared_omitted;
      continue;
    }
    const auto &w = graph.declared[*entry.declared_wait];
    const auto field = "external_components[" + std::to_string(w.component) + "].waits[" +
                       std::to_string(w.wait) + "]";
    auto diagnostic =
        error("NCL_COMPONENT_WAIT_CYCLE", field, "Declared waits and network routes form a cycle");
    diagnostic.notes = dependency_explanation(graph, entry.finding, limits.contributor_limit);
    out.push_back(std::move(diagnostic));
    ++declared_reported;
  }
  if (declared_omitted > 0)
    out.back().notes.push_back("and " + std::to_string(declared_omitted) +
                               (declared_omitted == 1 ? " more cycle of declared waits"
                                                      : " more cycles of declared waits"));
  for (const auto &entry : report.cycles) {
    if (entry.declared_wait)
      continue;
    auto diagnostic = error("NCL_INTERNAL_PLAN", "network.dependency",
                            "Route waits form a cycle that the route check did not reject");
    diagnostic.notes = dependency_explanation(graph, entry.finding, limits.contributor_limit);
    out.push_back(std::move(diagnostic));
  }
  return Status::failure(std::move(out));
}

Status dependency_gate(const DependencyGraph &graph, const DependencyReport &report) {
  if (report.findings.empty())
    return Status::success({});
  std::vector<Diagnostic> out;
  for (const auto &finding : report.findings) {
    auto diagnostic = error("NCL_DEPENDENCY_CYCLE", "network.dependency",
                            "The waits of the generated network form a cycle");
    diagnostic.notes = dependency_explanation(graph, finding);
    out.push_back(std::move(diagnostic));
  }
  if (report.cycle_sets > report.findings.size())
    out.back().notes.push_back("Additional cycle sets: " +
                               std::to_string(report.cycle_sets - report.findings.size()));
  return Status::failure(std::move(out));
}
} // namespace nocloom::detail
