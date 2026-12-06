#include "capability.hpp"
#include "diagnostic.hpp"
#include "network_plan_profiles.hpp"
#include <algorithm>
#include <bit>
#include <iterator>
#include <numeric>
#include <set>
#include <tuple>

namespace nocloom::detail {
namespace {
using P = Protocol;
constexpr std::uint32_t narrow = 0xFF, wide = 0xFC; // 8 to 1024 bits, 32 to 1024 bits
// protocol, ingress, egress, their widths, timeout, attributes, fixed, apb, ahb, lock, max
constexpr ProtocolCaps caps[] = {
    {P::Wishbone, true, true, 12, 12, true, false, true, false, false, false, 1},
    {P::TlUl, true, true, 12, 12, true, false, true, false, false, false,
     max_target_packet_contexts},
    {P::TlUh, true, true, 12, 12, true, false, true, false, false, false,
     max_target_packet_contexts},
    {P::Apb5, true, true, narrow, narrow, true, true, true, true, false, false, 1},
    {P::Apb4, true, true, narrow, narrow, true, true, true, true, false, false, 1},
    {P::Axi4Lite, true, true, wide, wide, true, true, true, false, false, false, 256},
    {P::Apb3, true, true, narrow, narrow, true, false, true, true, false, false, 1},
    {P::Apb2, false, true, wide, narrow, false, false, true, true, false, false, 1},
    {P::Axi4, true, true, wide, wide, true, true, false, false, false, true,
     max_axi_target_packet_contexts},
    {P::Axi5, true, true, wide, wide, true, true, false, false, false, true, 16},
    {P::Ace5Lite, true, true, wide, wide, true, true, false, false, false, true, 16},
    {P::AhbLite, true, true, wide, wide, true, true, true, false, true, false, 1},
    {P::Ahb5, true, true, wide, wide, true, true, true, false, true, false, 1},
    {P::Axi3, true, true, wide, wide, true, true, false, false, false, true,
     max_axi_target_packet_contexts}};

std::optional<Finding> when(bool violated, std::string field, std::string message) {
  return violated ? std::optional<Finding>{{std::move(field), std::move(message)}} : std::nullopt;
}
// The definition path of the stage lists of a switch edge.
std::string stages_field(const Definition &def, const LinkPlan &link) {
  const auto &links = link.response ? def.topology->response.links : def.topology->request.links;
  const auto at = std::ranges::find_if(links,
                                       [&](const ExchangeLink &l) {
                                         return l.from == link.from_name && l.to == link.to_name;
                                       }) -
                  links.begin();
  return std::string("topology.") + (link.response ? "response" : "request") + ".links[" +
         std::to_string(at) + "].stages";
}
// The first stage list of a link the stages did not place (link_stages): one at a word the side
// does not pass, or a second list at a position.
std::optional<Finding> unplaced_stages(const Definition &def, const LinkPlan &link) {
  for (unsigned i = 0; i < link.lists.size(); ++i) {
    if (std::ranges::any_of(link.stages,
                            [&](const StagePlan &s) { return s.listed && s.listed->first == i; }))
      continue;
    const auto &list = link.lists[i];
    const bool sender = list.side == LinkSide::Sender;
    const auto &words = sender ? link.sender_words : link.receiver_words;
    const auto word = list.word_bytes.value_or(sender ? link.from_bytes : link.to_bytes);
    const auto side = std::string(sender ? "sender" : "receiver");
    const auto at = stages_field(def, link) + "[" + std::to_string(i) + "]";
    if (std::ranges::find(words, word) != words.end())
      return Finding{at, "Another stage list of this link takes the " + side + " position of " +
                             std::to_string(word) + "-byte words"};
    std::string legal;
    for (const auto w : words)
      legal += (legal.empty() ? "" : ", ") + std::to_string(w);
    return Finding{at + ".word_bytes", "The " + side + " side of this link has no position of " +
                                           std::to_string(word) +
                                           "-byte words. Its positions pass " + legal + " bytes"};
  }
  return std::nullopt;
}
// The first placed stage list of a link whose clock_domain differs from its position's domain.
std::optional<Finding> misclocked_stages(const Definition &def, const LinkPlan &link) {
  for (unsigned i = 0; i < link.lists.size(); ++i) {
    const auto &list = link.lists[i];
    const auto domain = list.side == LinkSide::Sender ? link.from_domain : link.to_domain;
    if (list.clock_domain && *list.clock_domain != domain)
      return Finding{stages_field(def, link) + "[" + std::to_string(i) + "].clock_domain",
                     "The position is in clock domain " + domain + ", not " + *list.clock_domain};
  }
  return std::nullopt;
}
// The first span or crossing delay of link_timing that names no span of its link: a position the
// side does not pass, the last receiver position (no span follows it), a second entry of a
// position, a turn on the link wire, or crossing delays on a link without a crossing.
std::optional<Finding> misplaced_delays(const Definition &def, const NetworkPlan &plan) {
  if (!def.link_timing)
    return std::nullopt;
  const auto &timing = *def.link_timing;
  for (std::size_t k = 0; k < timing.links.size(); ++k) {
    const auto &l = timing.links[k];
    const bool response = l.graph == LinkGraph::Response;
    const auto link = std::ranges::find_if(plan.links, [&](const LinkPlan &p) {
      return p.response == response && !p.from_name.empty() && p.from_name == l.from &&
             p.to_name == l.to;
    });
    if (link == plan.links.end())
      continue;
    const auto at = "link_timing.links[" + std::to_string(k) + "]";
    for (std::size_t j = 0; j < l.spans.size(); ++j) {
      const auto &s = l.spans[j];
      const bool sender = s.side == LinkSide::Sender;
      const auto &words = sender ? link->sender_words : link->receiver_words;
      const auto word = s.word_bytes.value_or(sender ? link->from_bytes : link->to_bytes);
      const auto span = at + ".spans[" + std::to_string(j) + "]";
      const auto side = std::string(sender ? "sender" : "receiver");
      const auto found = std::ranges::find(words, word);
      if (found == words.end()) {
        std::string legal;
        for (const auto w : words)
          legal += (legal.empty() ? "" : ", ") + std::to_string(w);
        return Finding{span + ".word_bytes",
                       "The " + side + " side of this link has no position of " +
                           std::to_string(word) + "-byte words. Its positions pass " + legal +
                           " bytes"};
      }
      if (!sender && found + 1 == words.end())
        return Finding{span, "No span follows the last receiver position: the link ends there"};
      for (std::size_t i = 0; i < j; ++i) {
        const auto &o = l.spans[i];
        if (o.side == s.side &&
            o.word_bytes.value_or(sender ? link->from_bytes : link->to_bytes) == word)
          return Finding{span, "Another entry has the delays of the span after the " + side +
                                   " position of " + std::to_string(word) + "-byte words"};
      }
      if (s.turn_ps && sender && found + 1 == words.end())
        return Finding{span + ".turn_ps",
                       "The span after the last sender position is the link wire, which has no "
                       "width adapter and no turn"};
    }
    const bool crossing = std::ranges::any_of(
        link->stages, [](const StagePlan &s) { return s.kind == StageKind::Crossing; });
    if (l.crossing && !crossing)
      return Finding{at + ".crossing", "The link has no clock crossing"};
  }
  return std::nullopt;
}
// Whether a crossing FIFO leaves domain from (any when empty) for domain to (any when empty).
bool crosses(const NetworkPlan &plan, const std::string &from, const std::string &to) {
  return std::ranges::any_of(plan.cuts, [&](const ClockCut &cut) {
    return !std::holds_alternative<RelatedLogCut>(cut.options) &&
           (from.empty() || cut.from_domain == from) && (to.empty() || cut.to_domain == to);
  });
}
std::string labels(const NetworkPlan &plan, const std::vector<std::string> &keys) {
  std::string out;
  for (const auto &key : keys)
    out += (out.empty() ? "" : ", ") + plan.label(key);
  return out;
}
// The arbitration key of a switch output: "<graph scope><node>><node|endpoint>/<output>".
std::string output_key(const SwitchGraphPlan &g, const SwitchOutputPlan &o) {
  return g.scope() + o.node + ">" + (o.endpoint ? "endpoint/" : "node/") + o.output;
}
// The switch output at v.at (request outputs, then response ones) with its arbitration entry.
struct Overridden {
  std::string output;
  const OutputArbiterRequest *request = nullptr;
  const SwitchOutputPlan *o = nullptr;
  bool fixed() const { return request && request->policy == treadle::Policy::FixedPriority; }
};
Overridden overridden(const RuleView &v) {
  auto at = v.at;
  const SwitchGraphPlan *graph = nullptr;
  for (const auto *g : v.plan.exchange.graphs()) {
    if (at < g->outputs.size()) {
      graph = g;
      break;
    }
    at -= g->outputs.size();
  }
  const auto &o = graph->outputs.at(at);
  const auto it = v.plan.output_arbitration.find(output_key(*graph, o));
  return {(o.endpoint ? "endpoint/" : "node/") + o.output,
          it == v.plan.output_arbitration.end() ? nullptr : &it->second, &o};
}
// The packet limits of the connected pair at v.at with an AXI4 source.
std::optional<std::tuple<std::string, std::string, PacketLimits>> packet_pair(const RuleView &v) {
  const auto &p = v.plan;
  const auto &pair = p.pairs[v.at];
  if (p.sources[pair.source].protocol != P::Axi4)
    return std::nullopt;
  return std::tuple{p.sources[pair.source].name, p.targets[pair.target].name, pair_limits(p, pair)};
}
// The configuration path of a key of the definition target named name.
std::string target_field(const Definition &def, const std::string &name, const char *key) {
  const auto i = std::ranges::find(def.targets, name, &Target::name) - def.targets.begin();
  return "targets[" + std::to_string(i) + "]." + key;
}
// The configuration path of a key of the definition initiator named name.
std::string initiator_field(const Definition &def, const std::string &name, const char *key) {
  const auto i = std::ranges::find(def.initiators, name, &Initiator::name) - def.initiators.begin();
  return "initiators[" + std::to_string(i) + "]." + key;
}
// The planned domains; a same-domain network has its one domain.
std::vector<DomainPlan> domains(const NetworkPlan &plan) {
  return plan.clocked() ? plan.domains : std::vector{plan.domain};
}
// The stages of every synchronizer chain: each crossing's and each domain reset synchronizer.
std::set<unsigned> chain_stages(const NetworkPlan &plan) {
  std::set<unsigned> stages;
  for (const auto &d : domains(plan)) {
    if (d.release_stages)
      stages.insert(d.release_stages);
  }
  for (const auto &cut : plan.cuts)
    if (const auto *async = std::get_if<AsyncClockCut>(&cut.options))
      stages.insert(async->synchronizer_stages);
  return stages;
}
bool ladder(unsigned bytes) {
  return bytes == 4 || bytes == 8 || bytes == 16 || bytes == 32 || bytes == 64 || bytes == 128;
}
bool axi4_or_axi3(Protocol p) { return p == P::Axi4 || p == P::Axi3; }
bool axi5_family(Protocol p) { return p == P::Axi5 || p == P::Ace5Lite; }
bool has_wide_switch_word(const NetworkPlan &p) {
  return std::ranges::any_of(p.nodes, [](const NodePlan &n) { return n.word_bytes > 32; }) ||
         std::ranges::any_of(p.links, [](const LinkPlan &l) { return l.word && *l.word > 32; });
}
std::string attachment_field(const Definition &def, bool response, bool entry,
                             const std::string &endpoint, const std::string &node_name,
                             bool is_source) {
  if (def.topology) {
    const auto &g = response ? def.topology->response : def.topology->request;
    const auto &list = entry ? g.entries : g.exits;
    for (std::size_t i = 0; i < list.size(); ++i)
      if (list[i].endpoint == endpoint && list[i].node == node_name)
        return std::string("topology.") + (response ? "response." : "request.") +
               (entry ? "entries[" : "exits[") + std::to_string(i) + "]";
  }
  return is_source ? initiator_field(def, endpoint, "protocol")
                   : target_field(def, endpoint, "protocol");
}
std::optional<Finding> wide_attachment(const RuleView &v) {
  const auto &p = v.plan;
  const auto &link = p.links[v.at];
  const auto split_ep = [](const std::string &obj) -> std::optional<std::pair<bool, std::string>> {
    if (obj.starts_with("source/"))
      return std::pair{true, obj.substr(7)};
    if (obj.starts_with("target/"))
      return std::pair{false, obj.substr(7)};
    return std::nullopt;
  };
  const auto from_ep = split_ep(link.from);
  const auto to_ep = split_ep(link.to);
  if (from_ep.has_value() == to_ep.has_value())
    return std::nullopt;
  const bool entry = from_ep.has_value();
  const auto &[is_source, ep_name] = entry ? *from_ep : *to_ep;
  const unsigned node_word = entry ? link.to_bytes : link.from_bytes;
  if (node_word <= 32)
    return std::nullopt;
  const Protocol proto =
      is_source ? std::ranges::find(p.sources, ep_name, &SourcePlan::name)->external_protocol
                : p.target(ep_name).external_protocol;
  if (axi4_or_axi3(proto))
    return std::nullopt;
  const auto &node_obj = entry ? link.to : link.from;
  const auto slash = node_obj.find('/');
  const auto node_id = slash == std::string::npos ? node_obj : node_obj.substr(slash + 1);
  const auto field =
      attachment_field(v.def, link.response, entry, ep_name, p.node(node_id).name, is_source);
  if (axi5_family(proto))
    return Finding{field, "AXI5 and ACE5-Lite endpoints cannot attach to a " +
                              std::to_string(node_word) + "-byte node"};
  return Finding{field, "Only AXI4 and AXI3 endpoints can attach directly to a " +
                            std::to_string(node_word) + "-byte node. Attach " + ep_name +
                            " to a node of 32 bytes or less and join it with a link"};
}
std::optional<Finding> wide_axi5_route(const RuleView &v) {
  const auto &p = v.plan;
  if (!has_wide_switch_word(p))
    return std::nullopt;
  const auto is_axi5_source = [&](const std::string &name) {
    return axi5_family(std::ranges::find(p.sources, name, &SourcePlan::name)->external_protocol);
  };
  const auto is_axi5_target = [&](const std::string &name) {
    return axi5_family(p.target(name).external_protocol);
  };
  const auto link_wide = [&](const std::string &name) {
    const auto it = std::ranges::find(p.links, name, &LinkPlan::name);
    return it != p.links.end() && it->crossing_bytes() > 32;
  };
  for (const auto *g : p.exchange.graphs()) {
    const bool response = g->graph.response;
    const auto scope = g->scope();
    for (const auto &r : g->routes) {
      const bool entry_a5 = response ? is_axi5_target(r.entry) : is_axi5_source(r.entry);
      const bool exit_a5 = response ? is_axi5_source(r.exit) : is_axi5_target(r.exit);
      if (!entry_a5 && !exit_a5)
        continue;
      bool touches_wide = std::ranges::any_of(
          r.nodes, [&](const std::string &nid) { return p.node(nid).word_bytes > 32; });
      for (std::size_t k = 0; !touches_wide && k + 1 < r.nodes.size(); ++k)
        touches_wide = link_wide(scope + r.nodes[k] + ">" + r.nodes[k + 1]);
      if (!touches_wide)
        continue;
      const bool direct =
          (entry_a5 && !r.nodes.empty() && p.node(r.nodes.front()).word_bytes > 32) ||
          (exit_a5 && !r.nodes.empty() && p.node(r.nodes.back()).word_bytes > 32);
      if (direct)
        continue;
      const std::string field = entry_a5 ? (response ? target_field(v.def, r.entry, "protocol")
                                                     : initiator_field(v.def, r.entry, "protocol"))
                                         : (response ? initiator_field(v.def, r.exit, "protocol")
                                                     : target_field(v.def, r.exit, "protocol"));
      return Finding{field, "AXI5 and ACE5-Lite routes cannot pass through a 64-byte or 128-byte "
                            "node or link"};
    }
  }
  return std::nullopt;
}
std::string wide_word_field(const Definition &def) {
  if (def.transport && def.transport->transport_word_bytes &&
      *def.transport->transport_word_bytes > 32)
    return "transport.transport_word_bytes";
  if (def.topology) {
    const auto find_in = [](const ExchangeGraph &g, const char *dir) -> std::string {
      for (std::size_t i = 0; i < g.nodes.size(); ++i)
        if (g.nodes[i].transport_word_bytes && *g.nodes[i].transport_word_bytes > 32)
          return std::string("topology.") + dir + ".nodes[" + std::to_string(i) +
                 "].transport_word_bytes";
      for (std::size_t i = 0; i < g.links.size(); ++i)
        if (g.links[i].transport_word_bytes && *g.links[i].transport_word_bytes > 32)
          return std::string("topology.") + dir + ".links[" + std::to_string(i) +
                 "].transport_word_bytes";
      return {};
    };
    if (auto f = find_in(def.topology->request, "request"); !f.empty())
      return f;
    if (auto f = find_in(def.topology->response, "response"); !f.empty())
      return f;
  }
  return "topology";
}
std::optional<Finding> wide_levels(const RuleView &v) {
  const auto &p = v.plan;
  if (!p.levels() || !has_wide_switch_word(p))
    return std::nullopt;
  const auto msg =
      "Scheduling levels are not supported in a network with a 64-byte or 128-byte transport word";
  for (std::size_t i = 0; i < v.def.initiators.size(); ++i) {
    const auto &q = v.def.initiators[i].qos;
    if (q.levels.write || q.levels.read)
      return Finding{"initiators[" + std::to_string(i) + "].qos.levels", msg};
    if (!q.axqos_map.empty())
      return Finding{"initiators[" + std::to_string(i) + "].qos.axqos_map", msg};
    if (q.picks())
      return Finding{"initiators[" + std::to_string(i) + "].qos.marker", msg};
  }
  return Finding{wide_word_field(v.def), msg};
}

// Sub-page admission combines the reached route classes over a whole page. Destination tracking
// cannot distinguish an unconnected class there unless the window belongs to the miss target.
std::optional<Finding> subpage_route_classes(const RuleView &v) {
  const auto &plan = v.plan;
  const auto &pair = plan.pairs[v.at];
  const auto &source = plan.sources[pair.source];
  const auto &target = plan.targets[pair.target];
  if (source.protocol != P::Axi4 || source.outstanding < 2 || source.flows.size() < 2)
    return std::nullopt;
  if (const auto miss = miss_route(plan, source.name); miss && miss->target == pair.target)
    return std::nullopt;
  const auto flow_name = [&](unsigned f) {
    return "flow " + std::to_string(f) + " (" + source.flows[f] + ")";
  };
  const auto window_name = [](const TargetPlan &t, const MappingPlan &m, const AddressWindow &r) {
    return t.name + " flow " + std::to_string(m.flow) + " window [" + decimal(r.base) + ", " +
           decimal(r.base + r.size) + ")";
  };
  for (const auto &m : target.mappings) {
    const auto mask = reaching_flows(plan, source.name, target.name, m.flow);
    if (!mask || mask == all_flows(source))
      continue;
    for (const auto &r : m.routes) {
      if (r.size % 4096 == 0)
        continue;
      for (const auto &other : plan.targets)
        for (const auto &n : other.mappings) {
          const auto extra = reaching_flows(plan, source.name, other.name, n.flow) & ~mask;
          if (!extra)
            continue;
          const auto same_page = std::ranges::find_if(n.routes, [&](const AddressWindow &s) {
            return s.size % 4096 && s.base / 4096 == r.base / 4096;
          });
          if (same_page != n.routes.end())
            return Finding{
                "connectivity." + source.name,
                "Initiator " + source.name + " " + flow_name(std::countr_zero(extra)) +
                    " reaches " + window_name(other, n, *same_page) + " but does not reach " +
                    window_name(target, m, r) + ", reached by " +
                    flow_name(std::countr_zero(mask)) +
                    ". Route classes sharing a 4 KiB page must all reach each reached non-default "
                    "target window in that page when max_outstanding exceeds 1"};
        }
      for (const auto &s : plan.stripes) {
        const auto pages = s.cut_pages();
        if (std::ranges::find(pages, r.base / 4096) == pages.end())
          continue;
        if (const auto extra = stripe_reaches(plan, source.name, s) & ~mask)
          return Finding{
              "connectivity." + source.name,
              "Initiator " + source.name + " " + flow_name(std::countr_zero(extra)) +
                  " reaches stripe region " + s.name + " but does not reach " +
                  window_name(target, m, r) + ", reached by " + flow_name(std::countr_zero(mask)) +
                  ". Route classes sharing a 4 KiB page must all reach each reached non-default "
                  "target window in that page when max_outstanding exceeds 1"};
      }
    }
  }
  for (const auto &s : plan.stripes) {
    const auto pages = s.cut_pages();
    if (pages.empty())
      continue;
    if (std::ranges::none_of(s.members, [&](const auto &m) { return m.target == pair.target; }))
      continue;
    const auto mask = stripe_reaches(plan, source.name, s);
    if (!mask || mask == all_flows(source))
      continue;
    for (const auto &other : plan.stripes) {
      const auto extra = stripe_reaches(plan, source.name, other) & ~mask;
      if (!extra)
        continue;
      const auto other_pages = other.cut_pages();
      if (std::ranges::any_of(pages, [&](auto p) {
            return std::ranges::find(other_pages, p) != other_pages.end();
          }))
        return Finding{"connectivity." + source.name, "Initiator " + source.name + " " +
                                                          flow_name(std::countr_zero(extra)) +
                                                          " reaches stripe region " + other.name +
                                                          " but does not reach stripe region " +
                                                          s.name + " in the same 4 KiB page"};
    }
    for (const auto &other : plan.targets)
      for (const auto &n : other.mappings) {
        const auto extra = reaching_flows(plan, source.name, other.name, n.flow) & ~mask;
        if (!extra)
          continue;
        const auto same_page = std::ranges::find_if(n.routes, [&](const AddressWindow &w) {
          return w.size % 4096 && std::ranges::find(pages, w.base / 4096) != pages.end();
        });
        if (same_page != n.routes.end())
          return Finding{
              "connectivity." + source.name,
              "Initiator " + source.name + " " + flow_name(std::countr_zero(extra)) + " reaches " +
                  window_name(other, n, *same_page) + " but does not reach stripe region " +
                  s.name + ", reached by " + flow_name(std::countr_zero(mask)) +
                  ". Route classes sharing a 4 KiB page must all reach each reached non-default "
                  "target window in that page when max_outstanding exceeds 1"};
      }
  }
  return std::nullopt;
}

constexpr CapabilityRule rules[] = {
    {"source.subpage_route_classes", "NCL_SOURCE_PATH", Scope::Pair, Stage::Plan,
     subpage_route_classes},
    {"ahb5.master_width", "NCL_AHB5_PROPERTIES", Scope::Pair, Stage::Plan,
     [](const RuleView &v) {
       const auto &pair = v.plan.pairs[v.at];
       const auto &s = v.plan.sources[pair.source];
       const auto &t = v.plan.targets[pair.target];
       return when(t.ahb5 && t.hmaster_bits && t.hmaster_bits < s.hmaster_bits,
                   target_field(v.def, t.name, "ahb5.hmaster_width"),
                   "An AHB5 target HMASTER port must hold every reaching source HMASTER");
     }},
    // With its own monitor an AHB5 target reads the owner from HMASTER: the owner flags above the
    // source HMASTER.
    {"ahb5.exclusive_owner", "NCL_TARGET_EXCLUSIVE", Scope::Pair, Stage::Plan,
     [](const RuleView &v) {
       const auto &pair = v.plan.pairs[v.at];
       const auto &s = v.plan.sources[pair.source];
       const auto &t = v.plan.targets[pair.target];
       return when(t.ahb5 && t.exclusive.mode == ExclusiveAccess::Target &&
                       t.hmaster_bits < s.hmaster_bits + t.exclusive.id_flags.size(),
                   target_field(v.def, t.name, "ahb5.hmaster_width"),
                   "An AHB5 target with exclusive: target needs HMASTER bits for its owner flags "
                   "above every reaching source HMASTER");
     }},
    {"qos.shaper_protocol", "NCL_QOS_PROFILE", Scope::Network, Stage::Definition,
     [](const RuleView &v) {
       const auto &list = v.def.initiators;
       const auto i = std::ranges::find_if(list, [](const Initiator &x) {
         const bool apb =
             (x.protocol == P::Apb5 || x.protocol == P::Apb4 || x.protocol == P::Apb3) &&
             x.data_width == 32U;
         return x.qos.shaper && !apb && !full_axi(x.protocol);
       });
       return when(i != list.end(),
                   "initiators[" + std::to_string(i - list.begin()) + "].qos.shaper",
                   "A shaper needs a 32-bit APB5, APB4 or APB3, or full AXI initiator");
     }},
    {"qos.marker_protocol", "NCL_QOS_PROFILE", Scope::Network, Stage::Definition,
     [](const RuleView &v) {
       const auto &list = v.def.initiators;
       const auto i = std::ranges::find_if(list, [](const Initiator &x) {
         const bool apb =
             (x.protocol == P::Apb5 || x.protocol == P::Apb4 || x.protocol == P::Apb3) &&
             x.data_width == 32U;
         return x.qos.marker && !apb && !full_axi(x.protocol);
       });
       return when(i != list.end(),
                   "initiators[" + std::to_string(i - list.begin()) + "].qos.marker",
                   "A marker needs a 32-bit APB or full AXI initiator");
     }},
    // A shaper or marker charges an AXI burst once, from its one network packet: no burst
    // of the source may be cut (its largest INCR, up to 4 KiB, fits every packet window; no
    // boundary below 4 KiB, WRAP cut, narrow split, exact packets or width conversion).
    {"qos.whole_bursts", "NCL_QOS_PROFILE", Scope::Network, Stage::Plan,
     [](const RuleView &v) {
       const auto &p = v.plan;
       const auto cut = [&](const SourcePlan &s) {
         if (!s.qos.shaper || s.apb)
           return false;
         if (s.clamp || s.split_narrow)
           return true;
         const auto profile = packet_profile(p, static_cast<unsigned>(&s - p.sources.data()));
         const std::uint64_t largest = std::min<std::uint64_t>(
             4096, (std::uint64_t{1} << s.axi_len_bits.value_or(8)) * (s.engine_bits / 8));
         return profile.decompose_wrap_bursts ||
                std::ranges::any_of(profile.windows, [&](const auto &w) {
                  return w.max_bytes < largest || w.boundary_bytes < 4096 || w.exact;
                });
       };
       const auto i = std::ranges::find_if(p.sources, cut);
       return when(i != p.sources.end(), "exchange",
                   "A shaper charges whole bursts, so no burst of AXI source " +
                       (i != p.sources.end() ? i->name : std::string{}) +
                       " may be cut into packets: raise the packet limits or narrow len_width");
     }},
    // An APB source with a marker holds one transfer and has no pipes of its own to compensate.
    {"qos.marker_pipes", "NCL_QOS_PROFILE", Scope::Network, Stage::Plan,
     [](const RuleView &v) {
       const auto &list = v.plan.sources;
       const auto reaches = [](const SourcePlan &s) {
         return s.qos.picks() && s.apb &&
                std::ranges::any_of(s.pipes, [](const EndpointPipe &pipe) {
                  return pipe.name.ends_with("/pipe/packets") || pipe.name.ends_with("/pipe/issue");
                });
       };
       const auto i = std::ranges::find_if(list, reaches);
       return when(i != list.end(), "initiators[" + std::to_string(i - list.begin()) + "].pipes",
                   "An APB source with a marker takes no packets or issue pipe");
     }},
    // Link adapters pass inherited level on. A target merge keeps the packet's level through
    // widening. The first source (definition order) chooses the AXI or the APB profile. The field
    // is the first key of an endpoint that leaves that profile.
    {"qos.endpoints", "NCL_QOS_PROFILE", Scope::Network, Stage::Plan,
     [](const RuleView &v) {
       const auto &p = v.plan;
       const unsigned bits = p.burst_data_bits;
       const auto axi_source = [](const SourcePlan &s) -> const char * {
         return (full_axi(s.external_protocol) || ahb_protocol(s.external_protocol)) &&
                        s.protocol == P::Axi4
                    ? nullptr
                    : "protocol";
       };
       const auto axi_target = [&](const TargetPlan &t) -> const char * {
         if (!full_axi(t.external_protocol) || t.protocol != P::Axi4)
           return "protocol";
         if (t.data_bits < bits)
           return "data_width";
         if (t.timeout)
           return "timeout";
         return t.exclusive.mode == ExclusiveAccess::None ? nullptr : "exclusive";
       };
       const auto apb_source = [](const SourcePlan &s) -> const char * {
         return !s.apb ? "protocol" : s.apb_bits != 32 ? "data_width" : nullptr;
       };
       const auto apb_target = [](const TargetPlan &t) -> const char * {
         if (!protocol_caps(t.external_protocol).apb)
           return "protocol";
         return t.apb_bits != 32 ? "data_width" : t.timeout ? "timeout" : nullptr;
       };
       const auto source_of = [&](const Initiator &i) -> const SourcePlan & {
         return *std::ranges::find(p.sources, i.name, &SourcePlan::name);
       };
       const auto outside = [&](const auto &source, const auto &target) -> std::string {
         for (const auto &i : v.def.initiators)
           if (const char *key = source(source_of(i)))
             return initiator_field(v.def, i.name, key);
         for (const auto &t : v.def.targets)
           if (const char *key = target(p.target(t.name)))
             return target_field(v.def, t.name, key);
         return {};
       };
       const bool apb = source_of(v.def.initiators.front()).apb.has_value();
       auto field = apb ? outside(apb_source, apb_target) : outside(axi_source, axi_target);
       if (field.empty() && apb && p.laddered)
         field = v.def.transport && v.def.transport->transport_word_bytes
                     ? "transport.transport_word_bytes"
                     : "topology";
       return when(p.levels() && !field.empty(), field,
                   "Scheduling levels require AXI5, ACE5-Lite, AXI4, AXI3, AHB-Lite or AHB5 "
                   "sources to AXI5, ACE5-Lite, AXI4 or AXI3 targets at least as wide as the "
                   "network, or 32-bit APB endpoints. Targets cannot configure exclusive access "
                   "or a timeout");
     }},
    {"arbitration.single_candidate", "NCL_ARBITRATION_OUTPUT", Scope::Output, Stage::Plan,
     [](const RuleView &v) {
       const auto x = overridden(v);
       return when(x.request && x.o->inputs.size() < 2,
                   x.request ? x.request->field + ".output" : "",
                   "Output " + v.plan.label(x.output) + " has a single candidate (" +
                       labels(v.plan, x.o->inputs) + ") and no arbiter");
     }},
    {"arbitration.priority_order", "NCL_ARBITRATION_PRIORITY", Scope::Output, Stage::Plan,
     [](const RuleView &v) {
       const auto x = overridden(v);
       const auto &in = x.o->inputs;
       const bool sized = x.fixed() && in.size() >= 2;
       const auto &order = sized ? x.request->priority : in;
       return when(order.size() != in.size() ||
                       std::set(order.begin(), order.end()) != std::set(in.begin(), in.end()),
                   sized ? x.request->field + ".priority" : "",
                   "The priority list must name every candidate of output " +
                       v.plan.label(x.output) + " exactly once: " + labels(v.plan, in));
     }},
    {"arbitration.output_exists", "NCL_ARBITRATION_OUTPUT", Scope::Override, Stage::Plan,
     [](const RuleView &v) {
       const auto &[key, request] =
           *std::next(v.plan.output_arbitration.begin(), static_cast<std::ptrdiff_t>(v.at));
       const auto &g = v.plan.exchange.graph(key.substr(0, key.find('/') + 1));
       return when(std::ranges::none_of(
                       g.outputs, [&, &k = key](const auto &o) { return k == output_key(g, o); }),
                   request.field + ".output", "The node has no such output");
     }},
    {"word.switch_ladder", "NCL_AXI4_EXCHANGE_PROFILE", Scope::Node, Stage::Plan,
     [](const RuleView &v) {
       const auto &node = v.plan.nodes[v.at];
       return when(!ladder(node.word_bytes), "exchange",
                   "The transport word of a node must be 4, 8, 16, 32, 64 or 128 bytes: " +
                       node.id);
     }},
    {"word.link_ladder", "NCL_AXI4_EXCHANGE_PROFILE", Scope::Link, Stage::Plan,
     [](const RuleView &v) {
       const auto &word = v.plan.links[v.at].word;
       return when(word && !ladder(*word), "exchange",
                   "Invalid internal link word width or identity");
     }},
    {"word.wide_attachment", "NCL_TRANSPORT_WORD_COMBINATION", Scope::Link, Stage::Plan,
     wide_attachment},
    {"word.wide_axi5", "NCL_TRANSPORT_WORD_COMBINATION", Scope::Network, Stage::Plan,
     wide_axi5_route},
    {"word.wide_levels", "NCL_TRANSPORT_WORD_COMBINATION", Scope::Network, Stage::Plan,
     wide_levels},
    {"link.stage_position", "NCL_LINK_STAGE_POSITION", Scope::Link, Stage::Plan,
     [](const RuleView &v) { return unplaced_stages(v.def, v.plan.links[v.at]); }},
    {"link.stage_clock", "NCL_LINK_STAGE_CLOCK", Scope::Link, Stage::Plan,
     [](const RuleView &v) { return misclocked_stages(v.def, v.plan.links[v.at]); }},
    {"network.link_timing_spans", "NCL_LINK_TIMING", Scope::Network, Stage::Plan,
     [](const RuleView &v) { return misplaced_delays(v.def, v.plan); }},
    {"target.whole_id", "NCL_AXI4_EXCHANGE_ID_WIDTH", Scope::Target, Stage::Plan,
     [](const RuleView &v) {
       const auto &p = v.plan;
       const auto &t = p.targets[v.at];
       const auto least = t.axi_len_bits ? least_target_id_bits(t) : 0U;
       return when(least && t.id_bits.value() < least, target_field(v.def, t.name, "id_width"),
                   "Target " + t.name + " needs " + std::to_string(least) +
                       " ID bits: the flow and the owner flags of its exclusive accesses");
     }},
    {"target.id_policy", "NCL_TARGET_ID_POLICY", Scope::Target, Stage::Plan,
     [](const RuleView &v) {
       const auto &t = v.plan.targets[v.at];
       const auto at = target_field(v.def, t.name, "id_policy");
       if (t.translation_target && folds_target_id(v.plan, v.at))
         return when(true, at,
                     "A translation target cannot use folded IDs. Widen id_width or use "
                     "id_policy: pooled");
       if (t.axi5 && t.axi5->mte != Axi5Tagging::None && folds_target_id(v.plan, v.at))
         return when(true, at,
                     "A tag-capable target cannot use folded IDs. Widen id_width or use "
                     "id_policy: pooled");
       if (t.axi5 && axi5_forbids_folded_id(*t.axi5) && folds_target_id(v.plan, v.at))
         return when(true, at,
                     "A target with ACE5-Lite persistent, unique or separate ID opcodes cannot "
                     "use folded IDs. Widen id_width or use id_policy: pooled");
       const auto width = t.id_bits.value_or(0);
       const auto needed = v.plan.route_index.target_id_layouts[v.at].bits();
       if (t.atomic == AtomicAccess::Target && t.protocol == Protocol::Axi4 &&
           (folds_target_id(v.plan, v.at) || width < needed))
         return when(true, at,
                     "A native atomic target cannot fold or truncate target IDs (needs " +
                         std::to_string(needed) + " bits)");
       if (t.id_policy != TargetIdPolicy::Folded && t.id_policy != TargetIdPolicy::Fields)
         return std::optional<Finding>{};
       if (t.id_policy == TargetIdPolicy::Folded)
         return when(width <= t.flow_bits(), at,
                     "Folded IDs need at least one bit above the target flow");
       return when(width < needed, at,
                   "The selected ID fields need " + std::to_string(needed) + " bits");
     }},
    {"pair.packet_limit_range", "NCL_AXI4_PACKETS", Scope::Pair, Stage::Plan,
     [](const RuleView &v) {
       const auto pair = packet_pair(v);
       if (!pair || std::get<2>(*pair).error.empty())
         return when(false, {}, {});
       const auto &[source, target, limits] = *pair;
       return when(true, v.plan.pairs[v.at].limit_field,
                   "Packet limit " + limits.error + " for source " + source + " and target " +
                       target);
     }},
    {"pair.packet_alignment", "NCL_AXI4_PACKETS", Scope::Pair, Stage::Plan,
     [](const RuleView &v) {
       const auto pair = packet_pair(v);
       if (!pair)
         return when(false, {}, {});
       const auto &[source, target, limits] = *pair;
       return when(limits.error.empty() && limits.boundary_bytes < limits.bytes, "exchange",
                   "Target " + target + " window is smaller than the " +
                       std::to_string(limits.bytes) + "-byte packet alignment word of source " +
                       source);
     }},
    {"pair.axi5_tags_packets", "NCL_AXI5_TAGS", Scope::Pair, Stage::Plan,
     [](const RuleView &v) -> std::optional<Finding> {
       const auto &p = v.plan;
       const auto &pair = p.pairs[v.at];
       const auto &s = p.sources[pair.source];
       const auto &t = p.targets[pair.target];
       if (!t.axi5 || t.axi5->mte == Axi5Tagging::None)
         return std::nullopt;
       if (pair.max_bytes && pair.max_bytes < 64)
         return Finding{pair.limit_field, "A pair with tag-capable target " + t.name +
                                              " requires packet max_bytes of at least 64"};
       if (pair.boundary_bytes && pair.boundary_bytes < 64)
         return Finding{pair.limit_field, "A pair with tag-capable target " + t.name +
                                              " requires packet boundary_bytes of at least 64"};
       const auto limits = pair_limits(p, pair);
       if (limits.error.empty() && (limits.max_bytes < 64 || limits.boundary_bytes < 64))
         return Finding{target_field(v.def, t.name, "mappings"),
                        "Tag-capable target " + t.name +
                            " requires packet limit, boundary and mappings of at least 64 bytes"};
       for (const auto &m : t.mappings) {
         if (!reaching_flows(p, s.name, t.name, m.flow))
           continue;
         for (const auto &r : m.routes)
           if (r.size < 64 || (r.base & 63) != 0 || (r.size & 63) != 0)
             return Finding{target_field(v.def, t.name, "mappings"),
                            "Every reachable window of tag-capable target " + t.name +
                                " must be at least 64 bytes and 64-byte aligned"};
       }
       return std::nullopt;
     }},
    {"clock.domain_owner", "NCL_EXCHANGE_CLOCK_ASSIGNMENT", Scope::Network, Stage::Plan,
     [](const RuleView &v) {
       std::set<std::string> used;
       if (v.plan.placement)
         std::ranges::transform(v.plan.placement->objects, std::inserter(used, used.end()),
                                [](const auto &object) { return object.second; });
       for (const auto &t : v.plan.targets)
         if (t.log_bank && !t.log_bank->domain.empty())
           used.insert(t.log_bank->domain);
       return when(v.plan.placement && used.size() != v.plan.placement->domains.size(),
                   "exchange.clocks", "Declared clock domains must own an endpoint or switch");
     }},
    {"cdc.crossing_used", "NCL_CDC_CROSSING_UNUSED", Scope::Crossing, Stage::Plan,
     [](const RuleView &v) {
       const auto &c = v.plan.placement->crossings[v.at];
       return when(!crosses(v.plan, c.from_domain, c.to_domain),
                   "clock_crossings[" + std::to_string(v.at) + "]",
                   "No graph segment crosses from " + c.from_domain + " to " + c.to_domain);
     }},
    {"cdc.reset_handshake_ports", "NCL_RESET_PORT", Scope::Crossing, Stage::Plan,
     [](const RuleView &v) {
       const auto &crossing = v.plan.placement->crossings[v.at];
       const auto *async = std::get_if<AsyncClockCrossing>(&crossing.options);
       return when(async && async->reset_handshake.value_or(false) && !v.plan.reset_handshake,
                   "clock_crossings[" + std::to_string(v.at) + "].reset_handshake",
                   "A reset handshake needs two or more reset ports");
     }},
    {"cdc.edge_aligned_relation", "NCL_CDC_EDGE_ALIGNED_RELATION", Scope::Crossing, Stage::Plan,
     [](const RuleView &v) {
       const auto &crossing = v.plan.placement->crossings[v.at];
       if (!std::holds_alternative<EdgeAlignedCrossing>(crossing.options))
         return when(false, {}, {});
       const auto &domains = v.plan.domains;
       const auto &from = *std::ranges::find(domains, crossing.from_domain, &DomainPlan::name);
       const auto &to = *std::ranges::find(domains, crossing.to_domain, &DomainPlan::name);
       return when(
           !edge_ancestor(domains, from.name, to) && !edge_ancestor(domains, to.name, from),
           "clock_crossings[" + std::to_string(v.at) + "]",
           "An edge-aligned crossing requires one domain to be an edge ancestor of the other");
     }},
    {"cdc.default_stages_used", "NCL_CDC_CROSSING_UNUSED", Scope::Network, Stage::Plan,
     [](const RuleView &v) {
       return when(v.plan.placement && v.plan.placement->synchronizer_stages &&
                       std::ranges::all_of(
                           v.plan.cuts,
                           [&](const ClockCut &c) {
                             return !std::holds_alternative<AsyncClockCut>(c.options) ||
                                    v.plan.explicit_stages.contains({c.from_domain, c.to_domain});
                           }),
                   "synchronizer_stages", "No crossing takes the default synchronizer stages");
     }},
    {"cdc.period_used", "NCL_CDC_PERIOD_UNUSED", Scope::Domain, Stage::Plan,
     [](const RuleView &v) {
       const auto &d = v.plan.placement->domains[v.at];
       return when(d.clock_root.empty() && d.period_declared && !crosses(v.plan, d.name, "") &&
                       !crosses(v.plan, "", d.name),
                   "clock_domains[" + std::to_string(v.at) + "].period_ps",
                   "Domain " + d.name + " has no crossing");
     }},
    // A bound cell serves at least one wrapper instance; an integrated synchronizer every chain.
    {"cell.gate_used", "NCL_DOMAIN_REFERENCE", Scope::Network, Stage::Plan,
     [](const RuleView &v) {
       const auto divided = [](const DomainPlan &d) {
         return d.type == DomainEdges::Divided || d.type == DomainEdges::Enabled;
       };
       return when(
           v.def.cells.clock_gate &&
               (!v.def.clock_gating || std::ranges::none_of(domains(v.plan), &DomainPlan::gated)) &&
               std::ranges::none_of(domains(v.plan), divided),
           "cells.clock_gate", "No clock domain is gated or divided");
     }},
    {"cell.sync_used", "NCL_DOMAIN_REFERENCE", Scope::Network, Stage::Plan,
     [](const RuleView &v) {
       return when(v.def.cells.synchronizer && chain_stages(v.plan).empty(), "cells.synchronizer",
                   "No synchronizer chain is generated");
     }},
    {"cell.sync_stages", "NCL_CDC_STAGES_UNSUPPORTED", Scope::Network, Stage::Plan,
     [](const RuleView &v) {
       const auto &cell = v.def.cells.synchronizer;
       const auto chains = chain_stages(v.plan);
       return when(cell && cell->stages > 1 && !chains.empty() && chains != std::set{cell->stages},
                   "cells.synchronizer.stages",
                   "An integrated synchronizer serves only chains of its own stages");
     }},
};

// The element count of each scope, in Scope order. Definition rules see the definition targets
// in their order and no other planned element.
std::size_t elements(Scope scope, const Definition &def, const NetworkPlan &p, Stage stage) {
  if (stage == Stage::Definition && scope == Scope::Target)
    return def.targets.size();
  const auto *placed = p.placement ? &*p.placement : nullptr;
  const auto graphs = p.exchange.graphs();
  const auto outputs = std::accumulate(
      graphs.begin(), graphs.end(), std::size_t{0},
      [](std::size_t n, const SwitchGraphPlan *g) { return n + g->outputs.size(); });
  const std::size_t counts[] = {1,
                                placed ? placed->domains.size() : 0,
                                placed ? placed->crossings.size() : 0,
                                p.targets.size(),
                                p.pairs.size(),
                                outputs,
                                p.output_arbitration.size(),
                                p.nodes.size(),
                                p.links.size()};
  return counts[static_cast<std::size_t>(scope)];
}
} // namespace

const ProtocolCaps &protocol_caps(Protocol protocol) {
  // A value outside the enumeration is neither an initiator nor a target protocol.
  static constexpr ProtocolCaps unknown{P::Axi4, false, false, wide,  wide,  true,
                                        true,    true,  false, false, false, 1};
  const auto *it = std::ranges::find(caps, protocol, &ProtocolCaps::protocol);
  return it == std::end(caps) ? unknown : *it;
}
std::span<const CapabilityRule> capability_rules() { return rules; }
bool axi5_forbids_folded_id(const Axi5Properties &p) {
  return p.persist_cmo || p.cache_stash != Axi5CacheStash::None || p.prefetch || p.write_zero ||
         p.invalidate_hint || p.write_deferrable || p.unstash_translation;
}

std::vector<Diagnostic> check_capabilities(const Definition &def, const NetworkPlan *planned) {
  static const NetworkPlan unplanned;
  const auto &plan = planned ? *planned : unplanned;
  const auto stage = planned ? Stage::Plan : Stage::Definition;
  std::vector<Diagnostic> out;
  std::set<std::tuple<std::string, std::string, std::string>> seen;
  for (const auto &rule : rules)
    for (std::size_t at = 0; rule.stage == stage && at < elements(rule.scope, def, plan, stage);
         ++at)
      if (auto finding = rule.check({def, plan, at});
          finding && seen.emplace(rule.code, finding->field, finding->message).second)
        out.push_back(
            error(std::string(rule.code), std::move(finding->field), std::move(finding->message)));
  return out;
}
} // namespace nocloom::detail
