#include "async_fifo.hpp"
#include "axi4_output.hpp"
#include "backends/optional_outputs.hpp"
#include "capability.hpp"
#include "diagnostic.hpp"
#include "hardware.hpp"
#include "message.hpp"
#include "nocloom/generation.hpp"
#include "path_report.hpp"
#include "shareable.hpp"
#include "switch_graph.hpp"
#include "tilelink.hpp"
#include "timing_results.hpp"
#include <algorithm>
#include <bit>
#include <limits>
#include <map>
#include <numeric>
#include <set>
#include <tuple>

namespace nocloom::detail {
Diagnostic error(std::string code, std::string field, std::string message) {
  return {std::move(code), std::move(field), std::move(message), {}, {}};
}
std::vector<Diagnostic> locate(std::vector<Diagnostic> diagnostics, const SourceMap *sources,
                               const Definition *definition) {
  static const std::string window = "error_logging.registers";
  if (sources && definition && sources->contains(window))
    if (const auto target = std::ranges::find_if(definition->targets, &Target::log_registers);
        target != definition->targets.end()) {
      const auto prefix = "targets[" + std::to_string(target - definition->targets.begin()) + "]";
      for (auto &d : diagnostics) {
        if (!d.field.starts_with(prefix + ".") && d.field != prefix)
          continue;
        auto rest = d.field.substr(prefix.size());
        if (rest.starts_with(".mappings[0]"))
          rest.erase(0, 12);
        const bool key = rest == ".name" || rest == ".clock_domain" || rest == ".base" ||
                         rest == ".size" || rest == ".local_address";
        d.field = window + (key ? rest : "");
      }
    }
  for (auto &d : diagnostics)
    for (auto key = d.field; sources && !d.location && !key.empty();) {
      if (auto it = sources->find(key); it != sources->end())
        d.location = it->second;
      const auto pos = key.find_last_of(".[");
      key = pos == std::string::npos ? "" : key.substr(0, pos);
    }
  return diagnostics;
}

namespace {
std::set<std::string_view> words(std::string_view all) {
  std::set<std::string_view> set;
  for (std::size_t at = 0; at < all.size();) {
    const auto end = std::min(all.find(' ', at), all.size());
    set.insert(all.substr(at, end - at));
    at = end + 1;
  }
  return set;
}
// The Verilog-2001 keywords.
const std::set<std::string_view> &verilog_keywords() {
  static const auto set = words(
      "always and assign automatic begin buf bufif0 bufif1 case casex casez cell cmos config "
      "deassign default defparam design disable edge else end endcase endconfig endfunction "
      "endgenerate endmodule endprimitive endspecify endtable endtask event for force forever "
      "fork function generate genvar highz0 highz1 if ifnone incdir include initial inout input "
      "instance integer join large liblist library localparam macromodule medium module nand "
      "negedge nmos nor noshowcancelled not notif0 notif1 or output parameter pmos posedge "
      "primitive pull0 pull1 pulldown pullup pulsestyle_ondetect pulsestyle_onevent rcmos real "
      "realtime reg release repeat rnmos rpmos rtran rtranif0 rtranif1 scalared showcancelled "
      "signed small specify specparam strong0 strong1 supply0 supply1 table task time tran "
      "tranif0 tranif1 tri tri0 tri1 triand trior trireg unsigned use vectored wait wand "
      "weak0 weak1 while wire wor xnor xor");
  return set;
}
} // namespace

bool keyword(std::string_view name) { return verilog_keywords().contains(name); }
namespace {
// Letters, digits and underscores from a letter, at most limit characters.
bool identifier(std::string_view name, std::size_t limit) {
  const auto letter = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
  if (name.empty() || name.size() > limit || !letter(name.front()))
    return false;
  return std::ranges::all_of(
      name, [&](char c) { return letter(c) || (c >= '0' && c <= '9') || c == '_'; });
}
} // namespace

bool valid_name(std::string_view name) {
  return identifier(name, 128) && !name.starts_with("nl_") && !name.starts_with("nocloom_") &&
         !keyword(name);
}

bool derived_name(std::string_view name) { return identifier(name, 1024) && !keyword(name); }

} // namespace nocloom::detail

namespace nocloom {
namespace {
using detail::apb_initiator;
using detail::axi4_port;
using detail::axi_response_protocol;
using detail::connects;
using detail::exclusive_keys;
using detail::full_axi;
using detail::layout_mappings;
using detail::network_data_width;
using detail::source_data_width;
using detail::source_engine_width;
using detail::unconnected_flows;
// Connectivity rules. Pair diagnostics name the source row and the position of the target
// in it, as the YAML map writes them.
template <typename Reject> void check_connectivity(const Definition &d, Reject &reject) {
  if (!d.connectivity) {
    reject("NCL_CONNECTIVITY_REQUIRED", "connectivity",
           "Every network needs a connectivity matrix: map each source to its targets, or "
           "write connectivity: all");
    return;
  }
  // A named default target is one the initiator reaches.
  for (std::size_t i = 0; i < d.initiators.size(); ++i)
    if (const auto &x = d.initiators[i];
        x.default_target &&
        (std::ranges::find(d.targets, *x.default_target, &Target::name) == d.targets.end() ||
         !connects(d, x.name, *x.default_target)))
      reject("NCL_CONNECTIVITY_REFERENCE", "initiators[" + std::to_string(i) + "].default_target",
             "Initiator " + x.name + " reaches no target " + *x.default_target);
  const auto &c = *d.connectivity;
  if (c.all) {
    if (!c.pairs.empty())
      reject("NCL_CONNECTIVITY_DUPLICATE", "connectivity",
             "connectivity all already connects every pair; it takes no pair list");
    return;
  }
  // The flow pairs each entry connects: one flow, or every flow of a side without one.
  std::set<std::tuple<std::string, std::string, unsigned, unsigned>> seen;
  std::set<std::string> used_sources, used_targets;
  std::map<std::string, unsigned> position;
  for (const auto &pair : c.pairs) {
    const auto row = "connectivity." + pair.source;
    const auto field = row + "[" + std::to_string(position[pair.source]++) + "]";
    const auto initiator = std::ranges::find(d.initiators, pair.source, &Initiator::name);
    const auto target = std::ranges::find(d.targets, pair.target, &Target::name);
    const bool source = initiator != d.initiators.end(), sink = target != d.targets.end();
    if (!source)
      reject("NCL_CONNECTIVITY_REFERENCE", row, "Unknown initiator " + pair.source);
    if (!sink)
      reject("NCL_CONNECTIVITY_REFERENCE", field, "Unknown target " + pair.target);
    const unsigned flows = source ? std::max<unsigned>(1, initiator->route_classes.size()) : 1,
                   target_paths = sink ? std::max(1U, target->flows) : 1;
    if (pair.source_path && *pair.source_path >= flows)
      reject("NCL_CONNECTIVITY_REFERENCE", field + ".source_path",
             pair.source + " has flows 0 to " + std::to_string(flows - 1));
    if (pair.target_path && *pair.target_path >= target_paths)
      reject("NCL_CONNECTIVITY_REFERENCE", field + ".target_path",
             pair.target + " has flows 0 to " + std::to_string(target_paths - 1));
    bool again = false;
    for (unsigned f = 0; f < flows; ++f)
      for (unsigned g = 0; g < target_paths; ++g)
        if (pair.source_path.value_or(f) == f && pair.target_path.value_or(g) == g)
          again = !seen.emplace(pair.source, pair.target, f, g).second || again;
    if (again)
      reject("NCL_CONNECTIVITY_DUPLICATE", field,
             "Target " + pair.target + " is listed twice for " + pair.source);
    if (source && sink) {
      used_sources.insert(pair.source);
      used_targets.insert(pair.target);
    }
  }
  for (const auto &initiator : d.initiators)
    if (!used_sources.contains(initiator.name))
      reject("NCL_CONNECTIVITY_UNUSED_SOURCE", "connectivity",
             "Initiator " + initiator.name + " reaches no target");
  for (const auto &t : d.targets)
    if (!used_targets.contains(t.name))
      reject("NCL_CONNECTIVITY_UNUSED_TARGET", "connectivity",
             "Target " + t.name + " is reached by no initiator");
}
// A connected flow pair needs a mapping below the initiator's address limit, a window's first block
// starting at its base, and every mapping a source that reaches it. Runs on a definition whose
// widths and mappings passed their own checks.
template <typename Reject> void check_connected_mappings(const Definition &d, Reject &reject) {
  const auto check = [&](const Initiator &i, const Target &t, std::optional<unsigned> flow,
                         const std::string &field) {
    const auto bits = i.address_width.value_or(d.address_width);
    for (unsigned g = 0; g < std::max(1U, t.flows); ++g)
      if (flow.value_or(g) == g &&
          std::ranges::none_of(
              t.mappings,
              [&](const AddressMapping &m) { return m.flow == g && m.base >> bits == 0; }) &&
          std::ranges::none_of(d.address_stripes, [&](const AddressStripe &s) {
            return s.base >> bits == 0 &&
                   std::ranges::any_of(s.members, [&](const StripeMember &m) {
                     return m.target == t.name && m.flow == g;
                   });
          })) {
        reject("NCL_CONNECTIVITY_REFERENCE", field,
               "Initiator " + i.name + " connects flow " + std::to_string(g) + " of target " +
                   t.name + ", which has no mapping below its address limit");
        return;
      }
  };
  // The widest address space connected to each target flow.
  std::map<std::pair<std::string, unsigned>, unsigned> widest;
  const auto connect = [&](const Initiator &i, const Target &t, std::optional<unsigned> flow) {
    for (unsigned g = 0; g < std::max(1U, t.flows); ++g)
      if (flow.value_or(g) == g) {
        auto &bits = widest[{t.name, g}];
        bits = std::max(bits, i.address_width.value_or(d.address_width));
      }
  };
  if (d.connectivity->all) {
    for (const auto &i : d.initiators)
      for (const auto &t : d.targets) {
        check(i, t, std::nullopt, "connectivity");
        connect(i, t, std::nullopt);
      }
  } else {
    std::map<std::string, unsigned> position;
    for (const auto &pair : d.connectivity->pairs) {
      const auto &i = *std::ranges::find(d.initiators, pair.source, &Initiator::name);
      const auto &t = *std::ranges::find(d.targets, pair.target, &Target::name);
      check(i, t, pair.target_path,
            "connectivity." + pair.source + "[" + std::to_string(position[pair.source]++) + "]");
      connect(i, t, pair.target_path);
    }
  }
  // Every aligned block of a mapping needs a connected source that addresses it.
  for (std::size_t t = 0; t < d.targets.size(); ++t)
    for (std::size_t m = 0; m < d.targets[t].mappings.size(); ++m) {
      const auto &mapping = d.targets[t].mappings[m];
      const auto at = widest.find({d.targets[t].name, mapping.flow});
      if (at == widest.end() ||
          detail::aligned_blocks(mapping.window()).back().base >> at->second != 0)
        reject("NCL_CONNECTIVITY_UNUSED_TARGET",
               "targets[" + std::to_string(t) + "].mappings[" + std::to_string(m) + "]",
               "No initiator connected to target " + d.targets[t].name +
                   " addresses all of this mapping");
    }
}
// An initiator's burst capacity (its own or the transport's) and the field that sets it.
std::pair<unsigned, std::string> capacity_at(const Definition &d, const Initiator &s,
                                             const std::string &field) {
  if (s.max_outstanding)
    return {*s.max_outstanding, field + ".max_outstanding"};
  return {d.transport.value_or(TransportOptions{}).max_outstanding, "transport.max_outstanding"};
}
template <typename Reject>
void check_apb_initiator(const Definition &d, const Initiator &initiator, const std::string &field,
                         Reject &reject) {
  const auto unsupported = [&](bool set, const char *name, const char *why) {
    if (set)
      reject("NCL_APB_INITIATOR", field + "." + name, std::string("APB initiators ") + why);
  };
  const auto width = initiator.data_width.value_or(32);
  if (width != 8 && width != 16 && width != 32)
    reject("NCL_ENDPOINT_DATA_WIDTH", field + ".data_width",
           "APB initiators support 8, 16 or 32 data bits");
  if (initiator.address_width.value_or(d.address_width) > 32)
    reject("NCL_ENDPOINT_ADDRESS_WIDTH", field + ".address_width",
           "APB initiators have at most 32 address bits; set address_width");
  unsupported(initiator.id_width.has_value(), "id_width", "carry no ID");
  unsupported(initiator.len_width.has_value(), "len_width", "carry no burst length");
  unsupported(initiator.access.has_value(), "access",
              "are read-write: PWRITE selects the direction of each transfer");
  unsupported(initiator.narrow_bursts.has_value(), "narrow_bursts", "issue no bursts");
  // A capacity outside 1..64 has its own diagnostic.
  if (const auto [capacity, at] = capacity_at(d, initiator, field); capacity > 1 && capacity <= 64)
    reject("NCL_AXI4_CAPACITY_COMBINATION", at,
           "APB initiator " + initiator.name +
               " keeps one transfer in flight; set its max_outstanding to 1");
}
// An AHB initiator is an AHB-Lite subordinate face of a full AXI4 source of its width: no ID or
// length ports, read-write, one burst in flight.
template <typename Reject>
void check_ahb_initiator(const Definition &d, const Initiator &initiator, const std::string &field,
                         Reject &reject) {
  const auto unsupported = [&](bool set, const char *name, const char *why) {
    if (set)
      reject("NCL_AHB_INITIATOR", field + "." + name, std::string("AHB initiators ") + why);
  };
  unsupported(initiator.id_width.has_value(), "id_width", "carry no ID");
  unsupported(initiator.len_width.has_value(), "len_width",
              "carry no burst length port; HBURST gives at most 16 beats");
  unsupported(initiator.access.has_value(), "access",
              "are read-write: HWRITE selects the direction of each transfer");
  unsupported(initiator.narrow_bursts.has_value(), "narrow_bursts",
              "answer a narrow burst with ERROR; only SINGLE transfers may be narrow");
  if (const auto [capacity, at] = capacity_at(d, initiator, field); capacity > 1 && capacity <= 64)
    reject("NCL_AXI4_CAPACITY_COMBINATION", at,
           "AHB initiator " + initiator.name +
               " keeps one burst in flight; set its max_outstanding to 1");
}
// Arbitration settings that need no graph planning: legal policies per scope, fixed
// priority only per output with a duplicate-free order, and one entry per output. Candidate sets
// (existence, count, the priority permutation and the FIFO size) are checked when the graph is
// planned.
template <typename Reject> void check_arbitration_settings(const Definition &d, Reject &reject) {
  using P = ArbitrationPolicy;
  const auto selectable = [](P p) {
    return p == P::RoundRobin || p == P::Fifo || p == P::RotatingPriority ||
           p == P::LevelRoundRobin;
  };
  if (d.arbitration == P::FixedPriority)
    reject("NCL_ARBITRATION_PRIORITY", "arbitration.policy",
           "fixed_priority needs the priority order of one output; set it per output under "
           "topology.<request|response>.nodes[].arbitration");
  else if (!selectable(d.arbitration))
    reject("NCL_UNSUPPORTED_ARBITRATION", "arbitration.policy",
           "Expected round_robin, fifo, rotating_priority or level_round_robin");
  if (!d.topology)
    return;
  for (const auto &[graph, direction] :
       {std::pair{&d.topology->request, "request"}, std::pair{&d.topology->response, "response"}})
    for (std::size_t i = 0; i < graph->nodes.size(); ++i) {
      std::set<std::string> outputs;
      const auto &node = graph->nodes[i];
      for (std::size_t j = 0; j < node.arbitration.size(); ++j) {
        const auto &o = node.arbitration[j];
        const auto field = std::string("topology.") + direction + ".nodes[" + std::to_string(i) +
                           "].arbitration[" + std::to_string(j) + "]";
        if (!o.output.starts_with("node/") && !o.output.starts_with("endpoint/"))
          reject("NCL_ARBITRATION_OUTPUT", field + ".output",
                 "Expected node/<successor> or endpoint/<name>");
        else if (!outputs.insert(o.output).second)
          reject("NCL_ARBITRATION_OUTPUT", field + ".output",
                 "Each output takes at most one arbitration entry");
        if (o.policy != P::FixedPriority && !selectable(o.policy))
          reject(
              "NCL_UNSUPPORTED_ARBITRATION", field + ".policy",
              "Expected round_robin, fifo, rotating_priority, fixed_priority or level_round_robin");
        else if (o.policy == P::FixedPriority && o.priority.empty())
          reject("NCL_ARBITRATION_PRIORITY", field + ".priority",
                 "fixed_priority requires the priority list of every candidate");
        else if (o.policy != P::FixedPriority && !o.priority.empty())
          reject("NCL_ARBITRATION_PRIORITY", field + ".priority",
                 "Only fixed_priority takes a priority list");
        if (std::set<std::string>(o.priority.begin(), o.priority.end()).size() != o.priority.size())
          reject("NCL_ARBITRATION_PRIORITY", field + ".priority",
                 "Each candidate appears once in the priority list");
      }
    }
}
// Every endpoint states its protocol and data width; there is no global one.
template <typename Reject> void check_endpoint_shape(const Definition &d, Reject &reject) {
  check_arbitration_settings(d, reject);
  const auto endpoint = [&](const auto &list, const char *kind) {
    for (std::size_t i = 0; i < list.size(); ++i) {
      const auto field = std::string(kind) + "[" + std::to_string(i) + "]";
      if (!list[i].protocol)
        reject("NCL_SCHEMA_MISSING_FIELD", field + ".protocol",
               "Each endpoint must state its protocol");
      if (!list[i].data_width)
        reject("NCL_SCHEMA_MISSING_FIELD", field + ".data_width",
               "Each endpoint must state its data width");
      // Narrow APB faces attach to legal 32-bit internal engines.
      else if (const auto &caps = detail::protocol_caps(list[i].protocol.value_or(Protocol::Axi4));
               !detail::width_in(std::string_view(kind) == "targets" ? caps.egress_widths
                                                                     : caps.ingress_widths,
                                 *list[i].data_width))
        reject("NCL_ENDPOINT_DATA_WIDTH", field + ".data_width",
               list[i].protocol == Protocol::Wishbone
                   ? "Wishbone supports 32-bit or 64-bit data"
                   : "Endpoint data width must be 32, 64, 128, 256, 512 or 1024");
    }
  };
  endpoint(d.initiators, "initiators");
  endpoint(d.targets, "targets");
  if (d.transport && d.transport->data_width && *d.transport->data_width != 32 &&
      *d.transport->data_width != 64)
    reject("NCL_UNSUPPORTED_WIDTH", "transport.data_width",
           "The network data width must be 32 or 64 bits");
}
// The planning faults of one direction's routes, named in configured node names (planning would
// name them in hardware names): an explicit route off the graph, a cycle of route waits (a packet
// holding one link waits for the next link of its route, over the routes of every flow) or a link
// back into its own switch. A cycle of links that no route chains is accepted.
template <typename Reject>
void check_routes(const Definition &d, const ExchangeGraph &graph, bool response,
                  const std::string &field, const ValidationOptions &limits, Reject &reject) {
  detail::DirectedSwitchGraph named;
  std::ranges::transform(graph.nodes, std::back_inserter(named.nodes), &ExchangeNode::name);
  for (const auto &link : graph.links)
    named.edges.push_back({link.from, link.to});
  for (const auto &a : graph.entries)
    named.entries.push_back({a.endpoint, a.node});
  for (const auto &a : graph.exits)
    named.exits.push_back({a.endpoint, a.node});
  named.response = response;
  for (const auto &i : d.initiators)
    if (i.route_classes.size() > 1)
      named.flows[i.name] = static_cast<unsigned>(i.route_classes.size());
  for (const auto &t : d.targets)
    if (t.flows > 1)
      named.target_paths[t.name] = t.flows;
  named.unconnected = unconnected_flows(d);
  auto &pairs = named.admitted_pairs.emplace();
  for (const auto &i : d.initiators)
    for (const auto &t : d.targets)
      if (connects(d, i.name, t.name))
        pairs.push_back(response ? detail::SwitchPair{t.name, i.name}
                                 : detail::SwitchPair{i.name, t.name});
  std::vector<std::size_t> rows;
  const auto &routes = d.topology->routes;
  for (std::size_t i = 0; i < routes.size(); ++i)
    if (const auto &path = response ? routes[i].response : routes[i].request; !path.empty()) {
      named.fixed_routes.push_back(
          response ? detail::SwitchRoute{routes[i].target, routes[i].initiator, path}
                   : detail::SwitchRoute{routes[i].initiator, routes[i].target, path});
      if (named.flows.contains(routes[i].initiator))
        named.fixed_routes.back().flows = {routes[i].source_path};
      if (named.target_paths.contains(routes[i].target))
        named.fixed_routes.back().target_path = routes[i].target_path;
      rows.push_back(i);
    }
  // Other planning faults are reported by planning itself.
  auto planned = detail::plan_switch_graph(named, limits);
  if (planned)
    return;
  // A cycle report has one diagnostic for each cycle, with the waits in its notes.
  for (const auto &fault : planned.diagnostics())
    if (fault.code == "NCL_SWITCH_ROUTE_CYCLE")
      reject(fault.code, field + ".links", fault.message, fault.notes);
    else if (fault.field.starts_with("switches.routes["))
      reject(fault.code,
             "topology.routes[" + std::to_string(rows.at(std::stoul(fault.field.substr(16)))) +
                 (response ? "].response" : "].request"),
             fault.message);
}
// Each explicit route names a flow pair of a connected pair once and gives a request or a response
// path.
template <typename Reject> void check_route_rows(const Definition &d, Reject &reject) {
  std::set<std::tuple<std::string, std::string, unsigned, unsigned>> seen;
  const auto &routes = d.topology->routes;
  for (std::size_t i = 0; i < routes.size(); ++i) {
    const auto &r = routes[i];
    const auto field = "topology.routes[" + std::to_string(i) + "]";
    auto fault = [&](std::string code, const std::string &at, std::string message) {
      reject(std::move(code), field + at, std::move(message));
    };
    const auto initiator = std::ranges::find(d.initiators, r.initiator, &Initiator::name);
    const bool source = initiator != d.initiators.end();
    const auto at = std::ranges::find(d.targets, r.target, &Target::name);
    const bool target = at != d.targets.end();
    if (!source)
      fault("NCL_ROUTE_REFERENCE", ".initiator", "Unknown initiator " + r.initiator);
    else if (const auto flows = std::max<std::size_t>(1, initiator->route_classes.size());
             r.source_path >= flows)
      fault("NCL_ROUTE_REFERENCE", ".source_path",
            r.initiator + " has flows 0 to " + std::to_string(flows - 1));
    if (!target)
      fault("NCL_ROUTE_REFERENCE", ".target", "Unknown target " + r.target);
    else if (const auto flows = std::max(1U, at->flows); r.target_path >= flows)
      fault("NCL_ROUTE_REFERENCE", ".target_path",
            r.target + " has flows 0 to " + std::to_string(flows - 1));
    if (source && target && !connects(d, r.initiator, r.source_path, r.target, r.target_path))
      fault("NCL_ROUTE_REFERENCE", "", r.initiator + " does not connect to " + r.target);
    if (!seen.emplace(r.initiator, r.target, r.source_path, r.target_path).second)
      fault("NCL_ROUTE_DUPLICATE", "", "Each flow pair of a connected pair takes one route entry");
    if (r.request.empty() && r.response.empty())
      fault("NCL_SCHEMA_MISSING_FIELD", "",
            "A route gives a request path, a response path or both");
  }
}
template <typename Reject>
void check_link_pipe(const LinkPipeline &pipe, const std::string &field, Reject &reject) {
  if (pipe.slice < PipeSlice::None || pipe.slice > PipeSlice::Half)
    reject("NCL_AXI4_TOPOLOGY", field + ".slice", "Expected forward, backward, full or half");
  if (!pipe.bypass_port.empty() && !pipe.forward_stage())
    reject("NCL_AXI4_TOPOLOGY", field + ".bypass_port",
           "bypass_port requires slice forward, full or half");
  if (pipe.ungated && pipe.slice == PipeSlice::None)
    reject("NCL_AXI4_TOPOLOGY", field + ".ungated", "ungated requires a slice");
}
bool transport_word_valid(unsigned bytes) {
  return bytes == 4 || bytes == 8 || bytes == 16 || bytes == 32 || bytes == 64 || bytes == 128;
}
// The shape of a link's stage lists; their positions and domains are checked on the plan
// (capability.cpp).
template <typename Reject>
void check_stage_lists(const std::vector<LinkStages> &lists, const std::string &field,
                       Reject &reject) {
  for (std::size_t i = 0; i < lists.size(); ++i) {
    const auto &list = lists[i];
    const auto at = field + "[" + std::to_string(i) + "]";
    if (list.side != LinkSide::Sender && list.side != LinkSide::Receiver)
      reject("NCL_LINK_STAGE_POSITION", at + ".side", "Expected sender or receiver");
    if (const auto word = list.word_bytes; word && !transport_word_valid(*word))
      reject("NCL_LINK_STAGE_POSITION", at + ".word_bytes",
             "A link position passes a word of 4, 8, 16, 32, 64 or 128 bytes");
    if (list.pipes.empty() || list.pipes.size() > detail::link_stage_pipes_max)
      reject("NCL_LINK_STAGE_LIST", at + ".pipes",
             "A stage list has 1 to " + std::to_string(detail::link_stage_pipes_max) + " pipes");
    for (std::size_t k = 0; k < list.pipes.size(); ++k) {
      const auto pipe = at + ".pipes[" + std::to_string(k) + "]";
      if (list.pipes[k].slice == PipeSlice::None)
        reject("NCL_LINK_STAGE_LIST", pipe + ".slice", "Every listed pipe sets a slice");
      else
        check_link_pipe(list.pipes[k], pipe, reject);
    }
  }
}
template <typename Reject>
void check_endpoint_pipe(const LinkPipeline &pipe, const std::string &field, Reject &reject) {
  if (pipe.slice < PipeSlice::None || pipe.slice > PipeSlice::Full || !pipe.bypass_port.empty() ||
      pipe.ungated)
    reject("NCL_ENDPOINT_PIPE", field,
           "Half slices, bypass_port and ungated apply only to link and attachment pipes");
}
// The switch graphs of an explicit topology and the crossing parameters of a clocked one, checked
// once the endpoints are valid: switch names and uses, switch domains, CDC value ranges.
template <typename Reject>
void check_graphs(const Definition &d, const ValidationOptions &limits, Reject &reject) {
  const bool clocked = detail::clocked_graph(d);
  std::set<std::string> domains;
  std::ranges::transform(d.clock_domains, std::inserter(domains, domains.end()),
                         &ClockDomain::name);
  for (const bool response : {false, true}) {
    if (!d.topology)
      break;
    const auto *graph = response ? &d.topology->response : &d.topology->request;
    const auto field = std::string("topology.") + (response ? "response" : "request");
    std::set<std::string> nodes, faults;
    auto fault = [&](const std::string &message) {
      if (faults.insert(message).second)
        reject("NCL_AXI4_TOPOLOGY", field, message);
    };
    if (graph->nodes.empty() || graph->nodes.size() > 128)
      fault("Expected 1..128 switch nodes per direction");
    for (const auto &node : graph->nodes) {
      if (!detail::valid_name(node.name) || !nodes.insert(node.name).second)
        fault("Node names must be valid and unique within their direction");
      if (clocked && !node.clock_domain)
        fault("Every switch in a clocked graph requires clock_domain");
    }
    for (std::size_t i = 0; i < graph->nodes.size(); ++i)
      for (std::size_t j = 0; j < graph->nodes[i].arbitration.size(); ++j) {
        const auto &o = graph->nodes[i].arbitration[j];
        const auto at =
            field + ".nodes[" + std::to_string(i) + "].arbitration[" + std::to_string(j) + "]";
        auto absent = [&](const std::string &key) {
          return key.starts_with("node/") && !nodes.contains(key.substr(5));
        };
        if (absent(o.output))
          reject("NCL_ARBITRATION_OUTPUT", at + ".output",
                 "The output names no node of this graph");
        for (std::size_t k = 0; k < o.priority.size(); ++k)
          if (absent(o.priority[k]))
            reject("NCL_ARBITRATION_PRIORITY", at + ".priority[" + std::to_string(k) + "]",
                   "The candidate names no node of this graph");
      }
    for (std::size_t i = 0; i < graph->links.size(); ++i) {
      const auto &link = graph->links[i];
      const auto at = field + ".links[" + std::to_string(i) + "]";
      if (!nodes.contains(link.from) || !nodes.contains(link.to))
        fault("Link references an absent node");
      check_link_pipe(link.pipeline, at + ".pipeline", reject);
      check_link_pipe(link.sender_pipeline, at + ".sender_pipeline", reject);
      check_stage_lists(link.stages, at + ".stages", reject);
    }
    for (const auto *attachments : {&graph->entries, &graph->exits})
      for (std::size_t i = 0; i < attachments->size(); ++i) {
        const auto &attachment = (*attachments)[i];
        if (!nodes.contains(attachment.node))
          fault("Attachment references an absent node");
        const auto key = attachments == &graph->entries ? ".entries[" : ".exits[";
        check_link_pipe(attachment.pipeline, field + key + std::to_string(i) + "].pipeline",
                        reject);
      }
    if (!faults.empty())
      continue;
    check_routes(d, *graph, response, field, limits, reject);
    if (!clocked)
      continue;
    const auto identities = detail::switch_identities(d, *graph, response);
    for (const auto &node : graph->nodes)
      if (!domains.contains(*node.clock_domain))
        reject("NCL_EXCHANGE_CLOCK_ASSIGNMENT", "exchange.clocks",
               std::string("Unknown clock placement object or domain: ") +
                   (response ? "rsp/" : "req/") + identities.at(node.name));
  }
  if (!clocked)
    return;
  auto stages = [&](std::optional<unsigned> n, const std::string &at) {
    if (n && (*n < 2 || *n > detail::async_fifo_max_stages))
      reject("NCL_CDC_STAGES_UNSUPPORTED", at, "Synchronizer stages must be 2 to 10");
  };
  for (std::size_t i = 0; i < d.clock_domains.size(); ++i)
    if (const auto period = d.clock_domains[i].period_ps;
        period &&
        (*period < detail::crossing_min_period_ps || *period > detail::crossing_max_period_ps))
      reject("NCL_CDC_PERIOD_RANGE", "clock_domains[" + std::to_string(i) + "].period_ps",
             "A declared domain period must be 100 to 576460752303423487 picoseconds");
  stages(d.synchronizer_stages, "synchronizer_stages");
  std::set<std::pair<std::string, std::string>> listed;
  for (std::size_t i = 0; i < d.clock_crossings.size(); ++i) {
    const auto &c = d.clock_crossings[i];
    const auto path = "clock_crossings[" + std::to_string(i) + "]";
    for (const auto &[name, field] :
         {std::pair{&c.from_domain, ".from_domain"}, std::pair{&c.to_domain, ".to_domain"}})
      if (!domains.contains(*name))
        reject("NCL_DOMAIN_REFERENCE", path + field, "Unknown clock domain");
    if (c.from_domain == c.to_domain)
      reject("NCL_CDC_CROSSING_SAME_DOMAIN", path, c.from_domain + " never crosses into itself");
    if (!listed.emplace(c.from_domain, c.to_domain).second)
      reject("NCL_CDC_CROSSING_DUPLICATE", path,
             "Each directed domain pair takes one crossing entry");
    if (const auto *a = std::get_if<AsyncClockCrossing>(&c.options)) {
      if (!a->depth && !a->synchronizer_stages && !a->reset_handshake)
        reject(
            "NCL_SCHEMA_MISSING_FIELD", path,
            "An asynchronous crossing sets depth, synchronizer_stages, reset_handshake or several");
      if (a->depth &&
          (*a->depth < detail::async_fifo_min_depth || *a->depth > detail::async_fifo_max_depth))
        reject("NCL_CDC_DEPTH_RANGE", path + ".depth", "A crossing depth must be 2 to 22 entries");
      stages(a->synchronizer_stages, path + ".synchronizer_stages");
    } else if (const auto *s = std::get_if<RelatedClockCrossing>(&c.options)) {
      if (s->depth && (*s->depth < 2 || *s->depth > 4))
        reject("NCL_CDC_DEPTH_RANGE", path + ".depth",
               "A related crossing depth must be 2 to 4 entries");
      if (s->fast && s->depth.value_or(3) != 2)
        reject("NCL_CDC_FAST_RELATED_DEPTH", path + ".fast",
               "A fast related crossing requires depth 2");
    }
    if (!std::holds_alternative<AsyncClockCrossing>(c.options)) {
      const auto from = std::ranges::find(d.clock_domains, c.from_domain, &ClockDomain::name);
      const auto to = std::ranges::find(d.clock_domains, c.to_domain, &ClockDomain::name);
      if (from == d.clock_domains.end() || to == d.clock_domains.end())
        continue;
      if (!from->clock_root || from->clock_root != to->clock_root)
        reject("NCL_CDC_RELATED_ROOT", path,
               "A related crossing requires both domains to name the same explicit clock root");
      if (from->reset_port != to->reset_port)
        reject("NCL_CDC_RELATED_RESET", path,
               "Related and edge-aligned crossings require one common reset port");
      if (from->enable_port)
        reject("NCL_CDC_RELATED_ENABLE_PORT", path + ".from_domain",
               "Related crossings do not support a domain with an enable port");
      if (to->enable_port)
        reject("NCL_CDC_RELATED_ENABLE_PORT", path + ".to_domain",
               "Related crossings do not support a domain with an enable port");
    }
  }
}
// The element checks of one definition. A check records each diagnostic in order; the network
// width, the source width default and the declared domains are set as the checks reach them.
struct Checks {
  explicit Checks(const Definition &definition) : d(definition) {}
  const Definition &d;
  std::vector<Diagnostic> errors;
  unsigned network_bits = 0, source_bits = 0;
  bool clocked = false;
  std::set<std::string> domains;
  void operator()(std::string code, std::string field, std::string message,
                  std::vector<std::string> notes = {}) {
    errors.push_back(detail::error(std::move(code), std::move(field), std::move(message)));
    errors.back().notes = std::move(notes);
  }
  void name(const std::string &value, const std::string &field) {
    if (detail::keyword(value))
      (*this)("NCL_NAME_INVALID", field, value + " is a Verilog-2001 keyword");
    else if (!detail::valid_name(value))
      (*this)("NCL_NAME_INVALID", field,
              "Expected a nonreserved identifier of 1 to 128 characters");
  }
};
// The derived network and source default widths (endpoint widths are checked before). The first
// violation alone is reported.
std::optional<Diagnostic> check_widths(const Checks &c) {
  for (auto [width, field] :
       {std::pair{c.source_bits, "initiators"}, std::pair{c.network_bits, "targets"}})
    if (width < 8 || !std::has_single_bit(width))
      return detail::error("NCL_DATA_WIDTH_DOMAIN", field,
                           "Data width must be a power of two of at least 8 bits");
  if (c.d.address_width == 0)
    return detail::error("NCL_ADDRESS_WIDTH", "address_width", "Address width must be positive");
  return std::nullopt;
}
// Error logs name the window's target and data targets of this definition; the window serves at
// least one log, and is one window.
void check_error_logging(Checks &c) {
  const auto &d = c.d;
  const auto &logging = d.error_logging;
  const auto windows = std::ranges::count_if(d.targets, &Target::log_registers);
  if (windows > 1)
    c("NCL_UNSUPPORTED_TOPOLOGY", "error_logging.registers", "Expected one window of registers");
  if (windows != 0 && logging.logs.empty())
    c("NCL_UNSUPPORTED_TOPOLOGY", "error_logging.logs", "A window of registers serves a log");
  if (windows == 0 && (!logging.logs.empty() || !logging.audit_flags.empty() || logging.revision ||
                       !logging.capture_class))
    c("NCL_UNSUPPORTED_TOPOLOGY", "error_logging.registers", "Error logs need a window");
  const auto known_flag = [&](const std::string &flag) {
    const auto &user = d.transport.value_or(TransportOptions{}).user_flags;
    return std::ranges::find(logging.audit_flags, flag) != logging.audit_flags.end() ||
           std::ranges::find(user, flag) != user.end();
  };
  // Each logger has a bank of registers, named in the map and in the C header: the first logger
  // of the first log takes the window's name, the first of a later log the log's name, and logger
  // n of a log <log>_<n>.
  const auto window = std::ranges::find_if(d.targets, &Target::log_registers);
  std::set<std::string> names, banks;
  for (std::size_t i = 0; i < logging.logs.size(); ++i) {
    const auto &log = logging.logs[i];
    const auto at = "error_logging.logs[" + std::to_string(i) + "]";
    if (!names.insert(log.name).second) {
      c("NCL_NAME_OUTPUT_COLLISION", at + ".name",
        "The error log name " + log.name + " is already used by an earlier log");
      continue;
    }
    if (window == d.targets.end())
      continue;
    for (std::size_t n = 0; n < std::max<std::size_t>(1, log.loggers.size()); ++n) {
      const auto bank = n ? log.name + "_" + std::to_string(n) : i ? log.name : window->name;
      if (!banks.insert(bank).second)
        c("NCL_NAME_OUTPUT_COLLISION",
          n ? at + ".loggers[" + std::to_string(n) + "]" : at + ".name",
          "The bank of this logger takes the name " + bank + " of an earlier bank");
    }
  }
  for (std::size_t i = 0; i < logging.logs.size(); ++i) {
    const auto &log = logging.logs[i];
    const auto at = "error_logging.logs[" + std::to_string(i) + "]";
    c.name(log.name, at + ".name");
    if (log.serial_word_bits != 8 && log.serial_word_bits != 16 && log.serial_word_bits != 32)
      c("NCL_UNSUPPORTED_TOPOLOGY", at + ".serial_word_bits", "Expected 8, 16 or 32 bits");
    if (log.target_address_bits && *log.target_address_bits > d.address_width)
      c("NCL_UNSUPPORTED_TOPOLOGY", at + ".target_address_bits",
        "target_address_bits must be between 0 and address_width");
    if (log.watch.empty() && !log.watch_parity)
      c("NCL_UNSUPPORTED_TOPOLOGY", at + ".watch", "A log watches at least one target");
    if (log.watch_parity) {
      if (!d.transport || !d.transport->link_parity.enabled())
        c("NCL_LINK_PARITY", at + ".watch_parity", "A parity log needs transport.link_parity");
      if (!log.watch.empty() || log.whole_record || log.target_address_bits ||
          log.serial_word_bits != 32)
        c("NCL_LINK_PARITY", at + ".watch_parity",
          "A parity log has no watched targets, whole_record, target_address_bits, or custom "
          "serial word width");
    }
    for (const auto &name : log.watch) {
      const auto target = std::ranges::find(d.targets, name, &Target::name);
      if (target == d.targets.end() || target->log_registers)
        c("NCL_UNSUPPORTED_TOPOLOGY", at + ".watch", "Expected data targets of this definition");
    }
    if (log.clock_domain && std::ranges::find(d.clock_domains, *log.clock_domain,
                                              &ClockDomain::name) == d.clock_domains.end())
      c("NCL_UNSUPPORTED_TOPOLOGY", at + ".clock_domain", "No such clock domain");
    for (std::size_t j = 0; j < log.loggers.size(); ++j) {
      const auto &logger = log.loggers[j];
      const auto classes = at + ".loggers[" + std::to_string(j) + "].accept.classes";
      if (logger.accept.classes) {
        if (log.watch_parity) {
          for (const auto &code : *logger.accept.classes)
            if (code != "parity")
              c("NCL_UNSUPPORTED_TOPOLOGY", classes, "Expected parity");
        } else {
          const bool has_tf = detail::has_translation_fault_path(d);
          bool has_target = false, has_decode = false, has_translation_fault = false;
          for (const auto &code : *logger.accept.classes) {
            if (code == "target")
              has_target = true;
            else if (code == "decode")
              has_decode = true;
            else if (has_tf && code == "translation_fault")
              has_translation_fault = true;
            else
              c("NCL_UNSUPPORTED_TOPOLOGY", classes,
                has_tf ? "Expected target, decode or translation_fault"
                       : "Expected target or decode");
          }
          if (!logging.capture_class &&
              !(has_target && has_decode && (!has_tf || has_translation_fault)))
            c("NCL_UNSUPPORTED_TOPOLOGY", classes,
              "Filtering by class requires error_logging.capture_class");
        }
      }
      if (log.watch_parity && !logger.accept.flags.empty())
        c("NCL_LINK_PARITY", at + ".loggers.accept.flags", "A parity record has no flags to match");
      for (const auto &[flag, value] : logger.accept.flags)
        if (!known_flag(flag))
          c("NCL_UNSUPPORTED_TOPOLOGY", at + ".loggers.accept.flags", "No such flag: " + flag);
    }
  }
}

// Full AXI4 burst options (capability gates; defaults applied when the block is absent).
void check_transport(Checks &c) {
  const auto &d = c.d;
  const auto options = d.transport.value_or(TransportOptions{});
  if (options.max_outstanding == 0)
    c("NCL_AXI4_CAPACITY", "transport.max_outstanding",
      "The shared outstanding capacity must be at least one");
  // Pair packet limits: connected pairs of an AXI4 source, each once, with powers of two (the
  // capability rules check each against the pair's range).
  std::set<std::pair<std::string, std::string>> limited;
  for (std::size_t i = 0; i < options.packet_limits.size(); ++i) {
    const auto &limit = options.packet_limits[i];
    const auto field = "transport.packet_limits[" + std::to_string(i) + "]";
    const auto source = std::ranges::find(d.initiators, limit.source, &Initiator::name);
    const bool target =
        std::ranges::any_of(d.targets, [&](const Target &t) { return t.name == limit.target; });
    auto power = [](std::uint64_t value) { return value && !(value & (value - 1)); };
    if (source == d.initiators.end() || !target)
      c("NCL_AXI4_PACKETS", field, "A packet limit names an unknown source or target");
    else if (!connects(d, limit.source, limit.target))
      c("NCL_AXI4_PACKETS", field,
        "A packet limit names a pair that the connectivity matrix does not carry");
    else if (detail::ahb_protocol(source->protocol))
      c("NCL_AXI4_PACKETS", field,
        "AHB initiators take the target packet limits; a pair limit needs a full AXI initiator");
    else if (!full_axi(source->protocol))
      c("NCL_AXI4_PACKETS", field, "A packet limit requires a full AXI initiator");
    else if (!limited.emplace(limit.source, limit.target).second)
      c("NCL_AXI4_PACKETS", field, "A pair takes at most one packet limit");
    else if (!limit.max_bytes && !limit.boundary_bytes)
      c("NCL_AXI4_PACKETS", field, "A packet limit sets max_bytes, boundary_bytes or both");
    else if ((limit.max_bytes && !power(*limit.max_bytes)) ||
             (limit.boundary_bytes && !power(*limit.boundary_bytes)))
      c("NCL_AXI4_PACKETS", field, "Packet limits are powers of two");
  }
  if (options.max_outstanding > 64)
    c("NCL_AXI4_CAPACITY", "transport.max_outstanding",
      "The shared outstanding capacity must be 1 to 64");
  if (options.transport_word_bytes && !transport_word_valid(*options.transport_word_bytes))
    c("NCL_AXI4_TRANSPORT_WORD", "transport.transport_word_bytes",
      "The transport word must be 4, 8, 16, 32, 64 or 128 bytes");
}
// Network-wide settings: crossing parameters without a clocked graph, widths, transport options,
// the address width and the domain and endpoint counts.
std::optional<Diagnostic> check_network(Checks &c) {
  const auto &d = c.d;
  // Crossing parameters need a clocked graph; check_graphs checks their values.
  if (!c.clocked) {
    if (!d.clock_roots.empty())
      c("NCL_CLOCK_ROOT", "clock_roots", "Clock roots require an explicitly clocked graph");
    if (d.synchronizer_stages)
      c("NCL_SCHEMA_FIELD_VERSION", "synchronizer_stages",
        "Synchronizer stages require an explicitly clocked graph");
    for (std::size_t i = 0; i < d.clock_domains.size(); ++i)
      if (d.clock_domains[i].period_ps)
        c("NCL_CDC_PERIOD_UNUSED", "clock_domains[" + std::to_string(i) + "].period_ps",
          "A clock period requires a crossing of an explicitly clocked graph");
    for (std::size_t i = 0; i < d.clock_crossings.size(); ++i)
      c("NCL_CDC_CROSSING_UNUSED", "clock_crossings[" + std::to_string(i) + "]",
        "A crossing requires an explicitly clocked graph");
  }
  if (auto fatal = check_widths(c))
    return fatal;
  check_transport(c);
  if (d.address_width < 1 || d.address_width > 48)
    c("NCL_ADDRESS_WIDTH", "address_width", "Address width must be 2 to 48");
  if (d.address_width < 2)
    c("NCL_ADDRESS_WIDTH", "address_width", "Full AXI endpoints require at least two address bits");
  if (c.clocked ? (d.clock_domains.empty() || d.clock_domains.size() > 64)
                : d.clock_domains.size() != 1U)
    c("NCL_UNSUPPORTED_TOPOLOGY", "clock_domains",
      c.clocked ? "Clocked networks require 1 to 64 clock domains"
                : "Without an explicitly clocked topology the network is single-domain; "
                  "several domains need a topology whose switches bind clock_domain");
  if (d.initiators.empty() || d.initiators.size() > detail::max_endpoints)
    c("NCL_UNSUPPORTED_TOPOLOGY", "initiators", "A network needs 1 to 256 initiators");
  if (d.targets.empty())
    c("NCL_UNSUPPORTED_TOPOLOGY", "targets", "At least one target is required");
  if (d.targets.empty() || d.targets.size() > detail::max_endpoints)
    c("NCL_UNSUPPORTED_TOPOLOGY", "targets", "A network needs 1 to 256 targets");
  c.name(d.name, "name");
  check_error_logging(c);
  return std::nullopt;
}
// Clock, reset, control and static bypass ports are top-level inputs named as written.
void check_ports(Checks &c) {
  const auto &d = c.d;
  std::set<std::string> port_names;
  auto check_port = [&](const std::string &name, const std::string &field) {
    c.name(name, field);
    if (!port_names.insert(name).second)
      c("NCL_NAME_COLLISION", field, "Duplicate clock or reset port name");
  };
  auto check_named = [&](const auto &ports, const char *stem, const char *field, auto member) {
    for (std::size_t i = 0; i < ports.size(); ++i)
      check_port(ports[i].*member, std::string(stem) + "[" + std::to_string(i) + "]." + field);
  };
  if (d.clock_roots.empty())
    check_named(d.clock_domains, "clock_domains", "clock_port", &ClockDomain::clock_port);
  else
    check_named(d.clock_roots, "clock_roots", "clock_port", &ClockRoot::clock_port);
  for (std::size_t i = 0; i < d.reset_ports.size(); ++i) {
    const auto &port = d.reset_ports[i];
    const auto path = "reset_ports[" + std::to_string(i) + "]";
    check_port(port.name, path + ".name");
    if (std::ranges::none_of(d.clock_domains,
                             [&](const auto &domain) { return domain.reset_port == port.name; }))
      c("NCL_RESET_PORT", path, "Reset port " + port.name + " resets no clock domain");
  }
  check_named(d.test_ports, "test_ports", "name", &TestPort::name);
  check_named(d.enable_ports, "enable_ports", "name", &EnablePort::name);
  check_named(d.ungate_ports, "ungate_ports", "name", &UngatePort::name);
  check_named(d.address_inputs, "address_inputs", "name", &AddressInput::name);
  for (std::size_t i = 0; i < d.clock_domains.size(); ++i)
    if (const auto &port = d.clock_domains[i].parity_error_port)
      check_port(*port, "clock_domains[" + std::to_string(i) + "].parity_error_port");
  std::set<std::string> bypasses;
  auto bypass = [&](const LinkPipeline &pipe, const std::string &field) {
    if (!pipe.bypass_port.empty() && bypasses.insert(pipe.bypass_port).second)
      check_port(pipe.bypass_port, field);
  };
  if (d.topology)
    for (std::size_t g = 0; g < 2; ++g) {
      const auto &graph = g ? d.topology->response : d.topology->request;
      const auto stem = std::string("topology.") + (g ? "response" : "request");
      for (std::size_t i = 0; i < graph.links.size(); ++i) {
        const auto at = stem + ".links[" + std::to_string(i) + "]";
        bypass(graph.links[i].pipeline, at + ".pipeline.bypass_port");
        bypass(graph.links[i].sender_pipeline, at + ".sender_pipeline.bypass_port");
        const auto &lists = graph.links[i].stages;
        for (std::size_t j = 0; j < lists.size(); ++j)
          for (std::size_t k = 0; k < lists[j].pipes.size(); ++k)
            bypass(lists[j].pipes[k], at + ".stages[" + std::to_string(j) + "].pipes[" +
                                          std::to_string(k) + "].bypass_port");
      }
      for (const auto *attachments : {&graph.entries, &graph.exits})
        for (std::size_t i = 0; i < attachments->size(); ++i)
          bypass((*attachments)[i].pipeline,
                 stem + (attachments == &graph.entries ? ".entries[" : ".exits[") +
                     std::to_string(i) + "].pipeline.bypass_port");
    }
}
// Link parity reports through one error port per domain that holds a link end: an endpoint or a
// switch. Every such domain names its port and no other domain does.
void check_link_parity(Checks &c) {
  const auto &d = c.d;
  const bool enabled = d.transport.value_or(TransportOptions{}).link_parity.enabled();
  std::set<std::string> ends;
  for (const auto &initiator : d.initiators)
    ends.insert(initiator.clock_domain);
  for (const auto &target : d.targets)
    ends.insert(target.clock_domain);
  if (d.topology)
    for (const auto *graph : {&d.topology->request, &d.topology->response})
      for (const auto &node : graph->nodes)
        if (node.clock_domain)
          ends.insert(*node.clock_domain);
  for (std::size_t i = 0; i < d.clock_domains.size(); ++i) {
    const auto &domain = d.clock_domains[i];
    const auto field = "clock_domains[" + std::to_string(i) + "].parity_error_port";
    if (domain.parity_error_port && !enabled)
      c("NCL_LINK_PARITY", field, "parity_error_port requires transport.link_parity");
    else if (enabled && ends.contains(domain.name) && !domain.parity_error_port)
      c("NCL_LINK_PARITY", field,
        "Domain " + domain.name + " holds link parity checkers and needs parity_error_port");
    else if (enabled && !ends.contains(domain.name) && domain.parity_error_port)
      c("NCL_LINK_PARITY", field, "Domain " + domain.name + " holds no endpoint or switch");
  }
}
// Address inputs, selectors and mapping conditions (docs/address-map.md#address-selectors).
// Overlapping mappings take one condition or conditions that exclude each other: in every mode the
// mappings that decode follow the overlap rules of one plane. Whether two mode conditions exclude
// each other: a selector takes both values, or the selectors that must hold need two values of one
// address input.
bool exclusive(const Definition &d, const std::map<std::string, bool> &a,
               const std::map<std::string, bool> &b) {
  std::map<std::string, std::uint32_t> ports;
  for (const auto &[name, value] : a)
    if (b.contains(name) && b.at(name) != value)
      return true;
  for (const auto *when : {&a, &b})
    for (const auto &[name, value] : *when)
      if (const auto f = std::ranges::find(d.address_selectors, name, &AddressSelector::name);
          value && f != d.address_selectors.end())
        for (const auto &[port, level] : f->equals)
          if (const auto [at, fresh] = ports.emplace(port, level); !fresh && at->second != level)
            return true;
  return false;
}
void check_modes(Checks &c) {
  const auto &d = c.d;
  std::map<std::string, const AddressInput *> ports;
  for (std::size_t i = 0; i < d.address_inputs.size(); ++i) {
    const auto &port = d.address_inputs[i];
    const auto path = "address_inputs[" + std::to_string(i) + "]";
    ports[port.name] = &port;
    if (port.width < 1 || port.width > 32)
      c("NCL_ADDRESS_INPUT", path + ".width", "An address input is 1 to 32 bits wide");
    if (!c.domains.contains(port.clock_domain))
      c("NCL_DOMAIN_REFERENCE", path + ".clock_domain", "Unknown clock domain");
    if (std::ranges::none_of(d.address_selectors,
                             [&](const auto &f) { return f.equals.contains(port.name); }))
      c("NCL_ADDRESS_INPUT", path, "Address input " + port.name + " is compared by no selector");
  }
  if (d.address_selectors.size() > 32)
    c("NCL_ADDRESS_SELECTOR", "address_selectors", "A network has at most 32 address selectors");
  std::map<std::string, const AddressSelector *> flags;
  for (std::size_t i = 0; i < d.address_selectors.size(); ++i) {
    const auto &flag = d.address_selectors[i];
    const auto path = "address_selectors[" + std::to_string(i) + "]";
    c.name(flag.name, path + ".name");
    if (!flags.emplace(flag.name, &flag).second)
      c("NCL_NAME_COLLISION", path + ".name", "Duplicate address selector name");
    if (flag.equals.empty())
      c("NCL_ADDRESS_SELECTOR", path + ".equals", "A selector compares at least one address input");
    for (const auto &[port, value] : flag.equals)
      if (!ports.contains(port) || (ports.at(port)->width < 32 && value >> ports.at(port)->width))
        c("NCL_ADDRESS_SELECTOR", path + ".equals." + port,
          "Expected an address input and a value that fits its width");
    if (std::ranges::none_of(d.targets, [&](const Target &t) {
          return std::ranges::any_of(t.mappings,
                                     [&](const auto &m) { return m.when.contains(flag.name); });
        }))
      c("NCL_ADDRESS_SELECTOR", path, "Address selector " + flag.name + " is named by no mapping");
  }
  std::vector<std::tuple<const AddressMapping *, std::string, const Target *>> all;
  for (const auto &t : d.targets)
    for (std::size_t k = 0; k < t.mappings.size(); ++k)
      all.emplace_back(&t.mappings[k],
                       "targets[" + std::to_string(&t - d.targets.data()) + "].mappings[" +
                           std::to_string(k) + "]",
                       &t);
  for (std::size_t i = 0; i < all.size(); ++i) {
    const auto &[m, field, t] = all[i];
    if (!m->when.empty() && (m->base % 4096 || m->size % 4096 || m->local_address % 4096))
      c("NCL_ADDRESS_CONDITION", field + ".when", "A conditional mapping is whole 4 KiB pages");
    if (exclusive(d, m->when, m->when))
      c("NCL_ADDRESS_CONDITION", field + ".when", "The condition never holds");
    // Every initiator reaching it samples the address inputs in its own domain.
    for (const auto &[name, value] : m->when)
      if (!flags.contains(name))
        c("NCL_ADDRESS_CONDITION", field + ".when." + name, "Unknown address selector " + name);
      else
        for (const auto &[port, _] : flags.at(name)->equals)
          for (const auto &s : d.initiators)
            if (ports.contains(port) && ports.at(port)->clock_domain != s.clock_domain &&
                connects(d, s.name, t->name))
              c("NCL_ADDRESS_INPUT", field + ".when." + name,
                "Initiator " + s.name + " samples address input " + port + " outside its domain");
    for (std::size_t j = 0; j < i; ++j)
      if (const auto *o = std::get<0>(all[j]); m->when != o->when && m->base < o->base + o->size &&
                                               o->base < m->base + m->size &&
                                               !exclusive(d, m->when, o->when))
        c("NCL_ADDRESS_OVERLAP", field,
          "Overlapping mappings take one condition, or conditions that exclude each other");
  }
  if (const auto bits = detail::plane_bits(d); bits && d.address_width + bits > 48)
    c("NCL_ADDRESS_CONDITION", "address_width",
      "address_width and the " + std::to_string(bits) +
          " bits of the mapping conditions exceed 48");
}
// Bound library cells: identifier module and pin names, each pin in one role or tie, and the
// synchronizer stages a flip-flop (1) or an integrated synchronizer (2..10) gives.
void check_cells(Checks &c) {
  const auto &cells = c.d.cells;
  auto check = [&](const std::string &path, const std::string &module,
                   std::vector<std::pair<const char *, std::string>> pins,
                   const std::map<std::string, bool> &tie, std::string_view model_net) {
    c.name(module, path + ".module");
    for (const auto &[pin, value] : tie)
      pins.emplace_back("tie", pin);
    std::set<std::string> used;
    for (const auto &[role, pin] : pins) {
      const auto field = path + "." + role + (std::string_view(role) == "tie" ? "." + pin : "");
      c.name(pin, field);
      if (!used.insert(pin).second)
        c("NCL_NAME_COLLISION", field, "Pin " + pin + " has another role or tie");
      if (pin == model_net)
        c("NCL_NAME_OUTPUT_COLLISION", field,
          "Pin " + pin + " is the net that the behavioral model of the cell declares");
    }
  };
  if (const auto &g = cells.clock_gate) {
    std::vector<std::pair<const char *, std::string>> pins{
        {"clock", g->clock}, {"enable", g->enable}, {"output", g->output}};
    if (g->test)
      pins.emplace_back("test", *g->test);
    check("cells.clock_gate", g->module, pins, g->tie, detail::clock_gate_model_net);
  }
  if (const auto &s = cells.synchronizer) {
    check("cells.synchronizer", s->module,
          {{"clock", s->clock}, {"data", s->data}, {"reset", s->reset}, {"output", s->output}},
          s->tie, detail::synchronizer_model_net);
    if (s->stages < 1 || s->stages > detail::async_fifo_max_stages)
      c("NCL_CDC_STAGES_UNSUPPORTED", "cells.synchronizer.stages",
        "A synchronizer cell has 1 (a flip-flop) to 10 stages");
    if (cells.clock_gate && cells.clock_gate->module == s->module)
      c("NCL_NAME_COLLISION", "cells.synchronizer.module", "One module binds both cells");
  }
}

// Clock domains, their ports and the endpoint domains of a single-domain network.
void check_domains(Checks &c) {
  const auto &d = c.d;
  std::map<std::string, const ClockRoot *> roots;
  for (std::size_t i = 0; i < d.clock_roots.size(); ++i) {
    const auto &root = d.clock_roots[i];
    const auto path = "clock_roots[" + std::to_string(i) + "]";
    c.name(root.name, path + ".name");
    c.name(root.clock_port, path + ".clock_port");
    if (!roots.emplace(root.name, &root).second)
      c("NCL_NAME_COLLISION", path + ".name", "Duplicate clock root");
    if (root.period_ps && (*root.period_ps < detail::crossing_min_period_ps ||
                           *root.period_ps > detail::input_max_period_ps))
      c("NCL_CDC_PERIOD_RANGE", path + ".period_ps",
        "A clock period must be 100 to 1000000000 picoseconds");
  }
  for (std::size_t i = 0; i < d.clock_domains.size(); ++i) {
    const auto &domain = d.clock_domains[i];
    const auto path = "clock_domains[" + std::to_string(i) + "]";
    c.name(domain.name, path + ".name");
    if (!c.domains.insert(domain.name).second)
      c("NCL_NAME_COLLISION", path + ".name", "Duplicate clock domain");
    if (std::ranges::none_of(d.reset_ports,
                             [&](const auto &r) { return r.name == domain.reset_port; }))
      c("NCL_DOMAIN_REFERENCE", path + ".reset_port", "Unknown reset port");
    if (d.clock_roots.empty()) {
      if (domain.clock_root || domain.edge_parent)
        c("NCL_CLOCK_ROOT", path, "clock_root and edge_parent require clock_roots");
    } else {
      if (!domain.clock_root || !roots.contains(*domain.clock_root))
        c("NCL_CLOCK_ROOT", path + ".clock_root", "Unknown or missing clock root");
      else if (roots.at(*domain.clock_root)->clock_port != domain.clock_port)
        c("NCL_CLOCK_ROOT", path + ".clock_port",
          "A domain clock port must equal its declared root clock port");
    }
    if (domain.ratio && *domain.ratio == 0)
      c("NCL_CLOCK_DIVISION", path + ".ratio", "A division ratio must be at least 1");
    if (domain.ratio && domain.enable_port)
      c("NCL_CLOCK_DIVISION", path + ".enable_port",
        "A domain takes ratio or enable_port, not both");
    const auto known_port = [&](const std::optional<std::string> &port, const auto &ports,
                                const char *field, const char *message) {
      if (port && std::ranges::none_of(ports, [&](const auto &p) { return p.name == *port; }))
        c("NCL_DOMAIN_REFERENCE", path + "." + field, message);
    };
    known_port(domain.enable_port, d.enable_ports, "enable_port", "Unknown enable port");
    known_port(domain.ungate_port, d.ungate_ports, "ungate_port", "Unknown ungate port");
    if (!d.clock_roots.empty()) {
      const bool divided = domain.ratio || domain.enable_port;
      if (divided != domain.edge_parent.has_value())
        c("NCL_CLOCK_EDGE", path + ".edge_parent",
          divided ? "A domain with ratio or enable_port requires an edge_parent"
                  : "edge_parent applies only to a domain with ratio or enable_port");
      if (domain.edge_parent) {
        const auto parent =
            std::ranges::find(d.clock_domains, *domain.edge_parent, &ClockDomain::name);
        if (parent == d.clock_domains.end() || parent->name == domain.name)
          c("NCL_CLOCK_EDGE", path + ".edge_parent", "Unknown or self-referential edge parent");
        else if (parent->clock_root != domain.clock_root)
          c("NCL_CLOCK_EDGE", path + ".edge_parent", "An edge parent must belong to the same root");
      }
    }
  }
  for (std::size_t i = 0; i < d.clock_domains.size(); ++i) {
    std::set<std::string> seen;
    auto at = std::optional<std::size_t>{i};
    std::uint64_t ratio = 1;
    while (at) {
      const auto &domain = d.clock_domains[*at];
      if (!seen.insert(domain.name).second) {
        c("NCL_CLOCK_EDGE", "clock_domains[" + std::to_string(i) + "].edge_parent",
          "Clock edge parents contain a cycle");
        break;
      }
      const auto level = domain.ratio.value_or(1);
      if (!level || ratio > std::numeric_limits<std::uint64_t>::max() / level) {
        c("NCL_CLOCK_DIVISION", "clock_domains[" + std::to_string(i) + "].ratio",
          "The product of division ratios along the clock edge chain exceeds 64 bits");
        break;
      }
      ratio *= level;
      if (!domain.edge_parent)
        break;
      const auto parent =
          std::ranges::find(d.clock_domains, *domain.edge_parent, &ClockDomain::name);
      at = parent == d.clock_domains.end()
               ? std::nullopt
               : std::optional{static_cast<std::size_t>(parent - d.clock_domains.begin())};
    }
  }
  for (const auto &port : d.enable_ports)
    if (std::ranges::none_of(d.clock_domains,
                             [&](const auto &x) { return x.enable_port == port.name; }))
      c("NCL_CLOCK_DIVISION", "enable_ports",
        "Enable port " + port.name + " enables no clock domain");
  check_ports(c);
  check_cells(c);
  const bool gating = d.clock_gating;
  for (std::size_t i = 0; i < d.clock_domains.size(); ++i)
    if (const auto &port = d.clock_domains[i].test_port;
        port ? std::ranges::find(d.test_ports, *port, &TestPort::name) == d.test_ports.end()
             : gating && d.clock_domains[i].gated)
      c("NCL_DOMAIN_REFERENCE", "clock_domains[" + std::to_string(i) + "].test_port",
        port ? "Unknown test port" : "A gated domain needs a test port, or gated: false");
  const auto &source_domain = d.initiators.front().clock_domain;
  const auto &target_domain = d.targets.front().clock_domain;
  if (!c.clocked && (!c.domains.contains(source_domain) || !c.domains.contains(target_domain) ||
                     source_domain != target_domain))
    c("NCL_DOMAIN_REFERENCE", "clock_domains",
      "Endpoint domains do not match the selected topology");
}
void check_ahb5(Checks &c, std::optional<Protocol> protocol,
                const std::optional<Ahb5Properties> &properties, const std::string &field,
                bool source) {
  if (!properties)
    return;
  const auto &p = *properties;
  if (protocol != Protocol::Ahb5)
    c("NCL_AHB5_PROPERTIES", field + ".ahb5", "The ahb5 object requires protocol: ahb5");
  else if ((p.hprot_width != 4 && p.hprot_width != 7) || p.hmaster_width > 32)
    c("NCL_AHB5_PROPERTIES", field + ".ahb5",
      "AHB5 requires hprot_width 4 or 7 and hmaster_width 0..32");
  else if (p.exclusive && !source)
    c("NCL_AHB5_PROPERTIES", field + ".ahb5.exclusive",
      "An AHB5 target has HEXCL and HEXOKAY with exclusive: target");
}
// A property of the axi5 object that the network refuses when enabled: its field, the property
// names of IHI 0022 Issue L table B2.4 it declares, and whether a value enables it.
struct Axi5Refusal {
  const char *field, *properties;
  bool (*enabled)(const Axi5Properties &);
};
constexpr Axi5Refusal axi5_refusals[] = {
    {"wakeup", "Wakeup_Signals", [](const Axi5Properties &p) { return p.wakeup; }},
    {"qos_accept", "QoS_Accept", [](const Axi5Properties &p) { return p.qos_accept; }},
    {"busy", "Busy_Support", [](const Axi5Properties &p) { return p.busy; }},
    {"read_chunking", "Read_Data_Chunking, RCHUNKNUM_WIDTH and RCHUNKSTRB_WIDTH",
     [](const Axi5Properties &p) { return p.read_chunking; }},
    {"rme", "RME_Support", [](const Axi5Properties &p) { return p.rme; }},
    {"gdi", "GDI_Support", [](const Axi5Properties &p) { return p.gdi; }},
    {"mec", "MEC_Support and MECID_WIDTH", [](const Axi5Properties &p) { return p.mec; }},
    {"storage_cmo", "Storage_CMO", [](const Axi5Properties &p) { return p.storage_cmo; }},
    {"dvm", "DVM_Message_Support, DVM_v8, DVM_v8.1, DVM_v8.4 and DVM_v9.2",
     [](const Axi5Properties &p) { return p.dvm != Axi5Dvm::None; }},
    {"coherency_connection", "Coherency_Connection_Signals",
     [](const Axi5Properties &p) { return p.coherency_connection; }},
    {"flow_control",
     "AXI_Transport, Credit_Control, Num_RP_AR, Num_RP_AWW, Shared_Credits_AR, Shared_Credits_AW "
     "and Shared_Credits_W",
     [](const Axi5Properties &p) { return p.flow_control != Axi5FlowControl::Ready; }},
    {"act", "ACT_Support, ACT_R_WIDTH and ACT_W_WIDTH",
     [](const Axi5Properties &p) { return p.act; }},
    {"cache_line_bytes", "Cache_Line_Size other than 64 bytes",
     [](const Axi5Properties &p) { return p.cache_line_bytes != 64; }},
    {"pas_width", "PAS_WIDTH above 1, which needs RME_Support or GDI_Support",
     [](const Axi5Properties &p) { return p.pas_width > 1; }}};
// The ACE5-Lite constraints on the AXI5 properties (IHI 0022 Issue L, table B2.4, and the signal
// presence of table B2.2): shareable transactions, no AxPRIV, AxINST or AxPAS, AxSNOOP on an
// initiator port (a Subordinate interface) and AxPROT on a target port (a Manager interface).
void check_ace5_lite(Checks &c, const Axi5Properties &p, const std::string &at, bool initiator) {
  for (const auto &[key, bad, message] :
       {std::tuple{"shareable", !p.shareable.value_or(true),
                   "An ace5_lite endpoint has shareable transactions. Remove shareable: false"},
        {"priv_inst", p.priv_inst, "ACE5-Lite has no AxPRIV or AxINST: priv_inst is false"},
        {"pas_width", p.pas_width != 0, "ACE5-Lite has no AxPAS: pas_width is 0"},
        {"prot", !initiator && !p.prot, "An ace5_lite target port drives AxPROT: prot is true"},
        {"write_snoop_width",
         initiator && p.write_snoop_width.value_or(4) != 4 && p.write_snoop_width.value_or(4) != 5,
         "An ace5_lite initiator port takes AWSNOOP: write_snoop_width is 4 or 5"},
        {"read_snoop_width", initiator && p.read_snoop_width.value_or(4) != 4,
         "An ace5_lite initiator port takes ARSNOOP: read_snoop_width is 4"},
        {"storage_cmo", p.storage_cmo, "ACE5-Lite has no Storage_CMO: storage_cmo is false"}})
    if (bad)
      c("NCL_AXI5_PROPERTIES", at + "." + key, message);
}
void check_read_cmo(Checks &c, const auto &endpoint, const std::string &field) {
  if (!detail::axi5_port(endpoint.protocol) || !endpoint.axi5 || !endpoint.axi5->cmo_on_read)
    return;
  const auto &p = *endpoint.axi5;
  const auto at = field + ".axi5";
  if (p.read_snoop_width.value_or(4) != 4)
    c("NCL_AXI5_PROPERTIES", at + ".read_snoop_width", "cmo_on_read requires a four-bit ARSNOOP");
  if (!p.cache)
    c("NCL_AXI5_PROPERTIES", at + ".cache", "cmo_on_read requires ARCACHE for Normal memory");
  if (endpoint.access == Access::WriteOnly)
    c("NCL_AXI5_PROPERTIES", at + ".cmo_on_read", "cmo_on_read requires a read channel");
  const auto bytes = endpoint.data_width.value_or(c.network_bits) / 8;
  const auto len_bits = endpoint.len_width.value_or(4);
  if (bytes && len_bits < 4 &&
      static_cast<unsigned>(std::bit_width(detail::shareable::line_length(bytes))) > len_bits)
    c("NCL_AXI5_PROPERTIES", field + ".len_width",
      "cmo_on_read needs enough ARLEN bits for a 64-byte Regular transaction");
}
void check_write_line_op(Checks &c, const auto &endpoint, const std::string &field,
                         const std::string &at, const char *name, unsigned wsnoop,
                         bool line_len_short, bool need_5bit = false,
                         const char *cache_reason = "Normal memory") {
  if (need_5bit ? wsnoop != 5 : (wsnoop != 4 && wsnoop != 5))
    c("NCL_ACE5_LITE_OPCODES", at + ".write_snoop_width",
      std::string(name) +
          (need_5bit ? " requires write_snoop_width: 5" : " requires an AWSNOOP port"));
  if (cache_reason && !endpoint.axi5->cache)
    c("NCL_ACE5_LITE_OPCODES", at + ".cache",
      std::string(name) + " requires AWCACHE for " + cache_reason);
  if (endpoint.access == Access::ReadOnly)
    c("NCL_ACE5_LITE_OPCODES", at + "." + name, std::string(name) + " requires a write channel");
  if (line_len_short)
    c("NCL_ACE5_LITE_OPCODES", field + ".len_width",
      std::string(name) + " needs enough AWLEN bits for a 64-byte Regular transaction");
}
void check_ace5_opcodes(Checks &c, const auto &endpoint, const std::string &field) {
  if (!detail::axi5_port(endpoint.protocol) || !endpoint.axi5)
    return;
  const auto &p = *endpoint.axi5;
  const auto at = field + ".axi5";
  const bool ace = endpoint.protocol == Protocol::Ace5Lite;
  const unsigned wsnoop = p.write_snoop_width.value_or(ace ? 4U : 0U);
  const auto bytes = endpoint.data_width.value_or(c.network_bits) / 8;
  const auto len_bits = endpoint.len_width.value_or(4);
  const bool line_len_short =
      bytes && len_bits < 4 &&
      static_cast<unsigned>(std::bit_width(detail::shareable::line_length(bytes))) > len_bits;
  if (p.write_plus_cmo && !p.cmo_on_write)
    c("NCL_ACE5_LITE_OPCODES", at + ".write_plus_cmo", "write_plus_cmo requires cmo_on_write");
  if (p.persist_cmo && !p.cmo_on_write && !p.cmo_on_read)
    c("NCL_ACE5_LITE_OPCODES", at + ".persist_cmo",
      "persist_cmo requires cmo_on_write or cmo_on_read");
  if (p.stash_nid && p.cache_stash != Axi5CacheStash::Full)
    c("NCL_ACE5_LITE_OPCODES", at + ".stash_nid", "stash_nid requires cache_stash: full");
  if (p.stash_lpid && p.cache_stash != Axi5CacheStash::Full)
    c("NCL_ACE5_LITE_OPCODES", at + ".stash_lpid", "stash_lpid requires cache_stash: full");
  if (p.cache_stash != Axi5CacheStash::None) {
    if (!p.shareable.value_or(ace))
      c("NCL_ACE5_LITE_OPCODES", at + ".shareable", "cache_stash requires shareable: true");
    check_write_line_op(c, endpoint, field, at, "cache_stash", wsnoop, line_len_short, false,
                        "Modifiable memory");
  }
  if (p.cmo_on_write)
    check_write_line_op(c, endpoint, field, at, "cmo_on_write", wsnoop, line_len_short);
  if (p.prefetch)
    check_write_line_op(c, endpoint, field, at, "prefetch", wsnoop, line_len_short, false,
                        "Modifiable memory");
  if (p.write_zero)
    check_write_line_op(c, endpoint, field, at, "write_zero", wsnoop, line_len_short, false,
                        nullptr);
  if (p.write_no_snoop_full)
    check_write_line_op(c, endpoint, field, at, "write_no_snoop_full", wsnoop, line_len_short);
  if (p.invalidate_hint)
    check_write_line_op(c, endpoint, field, at, "invalidate_hint", wsnoop, line_len_short, true,
                        "Normal Cacheable memory");
  if (p.write_deferrable)
    check_write_line_op(c, endpoint, field, at, "write_deferrable", wsnoop, line_len_short, true,
                        nullptr);
  if (p.unstash_translation) {
    if (p.untranslated == Axi5Untranslated::None)
      c("NCL_ACE5_LITE_OPCODES", at + ".untranslated", "unstash_translation requires untranslated");
    if (wsnoop != 5)
      c("NCL_ACE5_LITE_OPCODES", at + ".write_snoop_width",
        "unstash_translation requires write_snoop_width: 5");
    if (endpoint.access == Access::ReadOnly)
      c("NCL_ACE5_LITE_OPCODES", at + ".unstash_translation",
        "unstash_translation requires a write channel");
  }
  if (p.deallocation) {
    const unsigned rsnoop = p.read_snoop_width.value_or(ace || p.cmo_on_read ? 4U : 0U);
    if (!p.shareable.value_or(ace))
      c("NCL_ACE5_LITE_OPCODES", at + ".shareable", "deallocation requires shareable: true");
    if (rsnoop != 4)
      c("NCL_ACE5_LITE_OPCODES", at + ".read_snoop_width", "deallocation requires an ARSNOOP port");
    if (!p.cache)
      c("NCL_ACE5_LITE_OPCODES", at + ".cache", "deallocation requires ARCACHE for Normal memory");
    if (endpoint.access == Access::WriteOnly)
      c("NCL_ACE5_LITE_OPCODES", at + ".deallocation", "deallocation requires a read channel");
  }
  if (p.shareable_cache) {
    const unsigned rsnoop = p.read_snoop_width.value_or(ace || p.cmo_on_read ? 4U : 0U);
    if (!p.shareable.value_or(ace))
      c("NCL_ACE5_LITE_OPCODES", at + ".shareable", "shareable_cache requires shareable: true");
    if (rsnoop != 4)
      c("NCL_ACE5_LITE_OPCODES", at + ".read_snoop_width",
        "shareable_cache requires an ARSNOOP port");
    if (endpoint.access == Access::WriteOnly)
      c("NCL_ACE5_LITE_OPCODES", at + ".shareable_cache",
        "shareable_cache requires a read channel");
    check_write_line_op(c, endpoint, field, at, "shareable_cache", wsnoop, line_len_short);
  }
}
// The axi5 object of an endpoint (docs/axi5.md). Field checks that span connected pairs are in
// check_axi5_pairs.
void check_axi5(Checks &c, std::optional<Protocol> protocol,
                const std::optional<Axi5Properties> &properties, const std::string &field,
                bool initiator) {
  if (!properties)
    return;
  const auto at = field + ".axi5";
  if (!detail::axi5_port(protocol)) {
    c("NCL_AXI5_PROPERTIES", at, "The axi5 object requires protocol: axi5 or ace5_lite");
    return;
  }
  const auto &p = *properties;
  if (protocol == Protocol::Ace5Lite)
    check_ace5_lite(c, p, at, initiator);
  const auto pow2 = [](unsigned value, unsigned low, unsigned high) {
    return std::has_single_bit(value) && value >= low && value <= high;
  };
  for (const auto &[key, bad, message] :
       {std::tuple{"subsystem_id_width", p.subsystem_id_width > 8,
                   "subsystem_id_width is 0 to 8 bits"},
        {"subsystem_id", p.subsystem_id > 255U, "subsystem_id is 0 to 255"},
        {"write_loop_width", p.write_loop_width > 8, "write_loop_width is 0 to 8 bits"},
        {"read_loop_width", p.read_loop_width > 8, "read_loop_width is 0 to 8 bits"},
        {"pas_width", p.pas_width > 3, "pas_width is 0 to 3 bits"},
        {"untranslated",
         p.untranslated < Axi5Untranslated::None || p.untranslated > Axi5Untranslated::V4,
         "untranslated is none, v1, v2, v3 or v4"},
        {"mte", p.mte < Axi5Tagging::None || p.mte > Axi5Tagging::Standard,
         "mte is none, basic, simplified or standard"},
        {"cache_stash",
         p.cache_stash < Axi5CacheStash::None || p.cache_stash > Axi5CacheStash::Full,
         "cache_stash is none, basic or full"},
        {"sid_width", p.sid_width > 32, "sid_width is 0 to 32 bits"},
        {"ssid_width", p.ssid_width > 20, "ssid_width is 0 to 20 bits"},
        {"interface_check",
         p.interface_check != Axi5InterfaceCheck::None &&
             p.interface_check != Axi5InterfaceCheck::Data &&
             p.interface_check != Axi5InterfaceCheck::All,
         "interface_check is none, data or all"},
        {"write_snoop_width",
         p.write_snoop_width && *p.write_snoop_width != 0 && *p.write_snoop_width != 4 &&
             *p.write_snoop_width != 5,
         "write_snoop_width is 0, 4 or 5 bits"},
        {"read_snoop_width",
         p.read_snoop_width && *p.read_snoop_width != 0 && *p.read_snoop_width != 4,
         "read_snoop_width is 0 or 4 bits"},
        {"max_transaction_bytes", !pow2(p.max_transaction_bytes, 64, 4096),
         "max_transaction_bytes is a power of two from 64 to 4096"},
        {"cache_line_bytes", !pow2(p.cache_line_bytes, 16, 2048),
         "cache_line_bytes is a power of two from 16 to 2048"}})
    if (bad)
      c("NCL_AXI5_PROPERTIES", at + "." + key, message);
  // A constant subsystem ID belongs to an initiator without the AxSUBSYSID port.
  if (p.subsystem_id && (!initiator || p.subsystem_id_width))
    c("NCL_AXI5_PROPERTIES", at + ".subsystem_id",
      "subsystem_id is the value of an initiator with subsystem_id_width: 0");
  // IHI 0022 Issue L A4.5.1: AxPROT excludes the AxPRIV, AxINST and AxPAS signals.
  if (p.prot && (p.priv_inst || p.pas_width))
    c("NCL_AXI5_PROPERTIES", at + ".prot",
      "prot: true excludes priv_inst and pas_width. Set prot: false to use them");
  if (p.untranslated == Axi5Untranslated::None) {
    if (p.sid_width && p.sid_width <= 32)
      c("NCL_AXI5_UNTRANSLATED", at + ".sid_width", "sid_width requires untranslated");
    if (p.ssid_width && p.ssid_width <= 20)
      c("NCL_AXI5_UNTRANSLATED", at + ".ssid_width", "ssid_width requires untranslated");
    if (p.mmu_flow)
      c("NCL_AXI5_UNTRANSLATED", at + ".mmu_flow", "mmu_flow requires untranslated");
  }
  if (p.mte >= Axi5Tagging::Basic && p.mte <= Axi5Tagging::Standard) {
    if (!p.cache)
      c("NCL_AXI5_TAGS", at + ".cache", "Memory tagging requires AxCACHE ports");
    if (p.untranslated == Axi5Untranslated::V1 || p.untranslated == Axi5Untranslated::V2)
      c("NCL_AXI5_TAGS", at + ".mte", "Memory tagging requires untranslated none, v3 or v4");
  }
  for (const auto &refusal : axi5_refusals)
    if (refusal.enabled(p) && !(refusal.field == std::string_view("pas_width") && p.pas_width > 3))
      c("NCL_AXI5_UNSUPPORTED", at + "." + refusal.field,
        std::string("The network does not support ") + refusal.properties);
  // A target port issues the bursts that the network forms from packet splitting and merging.
  if (!initiator)
    for (const auto &[key, set, property] :
         {std::tuple{"regular_only", p.regular_only, "Regular_Transactions_Only"},
          {"wrap_line_only", p.wrap_line_only, "Wrap_CLS_Modifiable"},
          {"no_fixed_bursts", p.no_fixed_bursts, "Fixed_Burst_Disable"}})
      if (set)
        c("NCL_AXI5_UNSUPPORTED", at + "." + key,
          std::string("A target port does not support ") + property +
              ". The network issues bursts of every shape");
}
// The pair rules of the axi5 constraint properties (docs/axi5.md#constraints).
void check_axi5_pairs(Checks &c) {
  const auto &d = c.d;
  const auto declared = [](const auto &endpoint, bool Axi5Properties::*member) {
    return detail::axi5_port(endpoint.protocol) && endpoint.axi5 && (*endpoint.axi5).*member;
  };
  // A mapping below one 64-byte cache line leaves a decode miss inside a line.
  const auto small = std::ranges::find_if(d.targets, [](const Target &t) {
    return std::ranges::any_of(t.mappings, [](const AddressMapping &m) { return m.size < 64; });
  });
  for (std::size_t i = 0; i < d.initiators.size(); ++i) {
    const auto &s = d.initiators[i];
    if (!declared(s, &Axi5Properties::consistent_decerr) || s.slverr_only.value_or(false))
      continue;
    const auto at = "initiators[" + std::to_string(i) + "].axi5.consistent_decerr";
    if (small != d.targets.end())
      c("NCL_AXI5_PROPERTIES", at,
        "Consistent_DECERR needs mappings of at least 64 bytes. Target " + small->name +
            " has a smaller one. slverr_only: true also meets the property");
    for (const auto &t : d.targets)
      if (connects(d, s.name, t.name) && axi_response_protocol(t.protocol) &&
          !declared(t, &Axi5Properties::consistent_decerr))
        c("NCL_AXI5_PROPERTIES", at,
          "Target " + t.name +
              " can return DECERR on part of a cache line. Declare consistent_decerr on an axi5 "
              "or ace5_lite target, or set slverr_only: true");
  }
  // A target port holds the request attributes of each initiator that reaches it.
  for (std::size_t k = 0; k < d.targets.size(); ++k) {
    const auto &t = d.targets[k];
    if (!detail::axi5_port(t.protocol) || !t.axi5)
      continue;
    const auto at = "targets[" + std::to_string(k) + "].axi5.";
    for (const auto &s : d.initiators) {
      if (!detail::axi5_port(s.protocol) || !s.axi5 || !connects(d, s.name, t.name))
        continue;
      const auto source_bits = std::max<unsigned>(s.axi5->subsystem_id_width,
                                                  std::bit_width(s.axi5->subsystem_id.value_or(0)));
      if (t.axi5->subsystem_id_width && t.axi5->subsystem_id_width < source_bits)
        c("NCL_AXI5_PROPERTIES", at + "subsystem_id_width",
          "The AxSUBSYSID port must hold the subsystem ID of initiator " + s.name);
      if (t.axi5->mpam == Axi5Mpam::PartId9 && s.axi5->mpam == Axi5Mpam::PartId12)
        c("NCL_AXI5_PROPERTIES", at + "mpam",
          "A 9-bit PARTID port cannot hold the 12-bit PARTID of initiator " + s.name);
    }
  }
  // Max_Transaction_Bytes at a target (IHI 0022 Issue L, A3.1.3): Size x Length of every
  // transaction is at most the value, also for a FIXED burst. The network cuts INCR and WRAP into
  // packets. The admission rules check an exclusive burst as a whole. A FIXED burst also stays
  // whole, so each initiator that reaches the target must send no larger FIXED burst.
  for (std::size_t k = 0; k < d.targets.size(); ++k) {
    const auto &t = d.targets[k];
    if (!detail::axi5_port(t.protocol) || !t.axi5 || t.axi5->max_transaction_bytes >= 4096)
      continue;
    const auto most = t.axi5->max_transaction_bytes;
    // An illegal value has its own diagnostic, and no pair rule names it.
    if (!std::has_single_bit(most) || most < 64)
      continue;
    const auto at = "targets[" + std::to_string(k) + "].axi5.max_transaction_bytes";
    const auto target_bytes = t.data_width.value_or(c.network_bits) / 8;
    for (const auto &s : d.initiators) {
      if (!connects(d, s.name, t.name))
        continue;
      const auto bytes = source_engine_width(s, c.source_bits) / 8;
      if (std::max(bytes, target_bytes) > most) {
        c("NCL_AXI5_PROPERTIES", at,
          "max_transaction_bytes must hold one data word of the target and of initiator " + s.name);
        continue;
      }
      const bool declares =
          detail::axi5_port(s.protocol) && s.axi5 && s.axi5->max_transaction_bytes <= most;
      const auto beats = std::min(16U, 1U << std::min(4U, s.len_width.value_or(8)));
      if (full_axi(s.protocol) && s.len_width.value_or(8) && bytes * beats > most && !declares)
        c("NCL_AXI5_PROPERTIES", at,
          "Initiator " + s.name + " can send a FIXED burst of " + std::to_string(bytes * beats) +
              " bytes, which the network does not cut. Declare max_transaction_bytes of " +
              std::to_string(most) + " or less at the initiator");
    }
  }
  for (std::size_t k = 0; k < d.targets.size(); ++k) {
    const auto &t = d.targets[k];
    if (!declared(t, &Axi5Properties::device_normal_independence))
      continue;
    for (const auto &s : d.initiators)
      if (connects(d, s.name, t.name) && !declared(s, &Axi5Properties::device_normal_independence))
        c("NCL_AXI5_PROPERTIES",
          "targets[" + std::to_string(k) + "].axi5.device_normal_independence",
          "Device_Normal_Independence at a target needs the same declaration at each initiator "
          "that reaches it. Initiator " +
              s.name + " does not declare it");
  }
  const auto untranslated_of = [](const auto &endpoint) {
    return detail::axi5_port(endpoint.protocol) && endpoint.axi5 ? endpoint.axi5->untranslated
                                                                 : Axi5Untranslated::None;
  };
  const auto is_v12 = [](Axi5Untranslated v) {
    return v == Axi5Untranslated::V1 || v == Axi5Untranslated::V2;
  };
  const auto is_v34 = [](Axi5Untranslated v) {
    return v == Axi5Untranslated::V3 || v == Axi5Untranslated::V4;
  };
  for (std::size_t i = 0; i < d.initiators.size(); ++i) {
    const auto &s = d.initiators[i];
    const auto s_ver = untranslated_of(s);
    const auto at = "initiators[" + std::to_string(i) + "].translation_target";
    if (is_v34(s_ver) && !s.translation_target)
      c("NCL_AXI5_UNTRANSLATED", at,
        "Initiator " + s.name + " with untranslated v3 or v4 requires translation_target");
    if (!s.translation_target) {
      // With several bursts in flight the engine needs a destination: an MMU target that the
      // address map can reach, since other windows only answer DECERR.
      if (is_v12(s_ver) && capacity_at(d, s, "initiators[" + std::to_string(i) + "]").first > 1 &&
          std::ranges::none_of(d.targets, [&](const Target &t) {
            return !t.log_registers && untranslated_of(t) != Axi5Untranslated::None &&
                   connects(d, s.name, t.name);
          }))
        c("NCL_AXI5_TRANSLATION_TARGET", at,
          "Initiator " + s.name +
              " with untranslated v1 or v2 and more than one burst in flight needs "
              "translation_target or a connected target with untranslated");
      continue;
    }
    if (s_ver == Axi5Untranslated::None) {
      c("NCL_AXI5_UNTRANSLATED", at,
        "translation_target requires an axi5 or ace5_lite initiator with untranslated");
      continue;
    }
    const auto t = std::ranges::find(d.targets, *s.translation_target, &Target::name);
    if (t == d.targets.end() || t->log_registers || !connects(d, s.name, t->name)) {
      c("NCL_AXI5_UNTRANSLATED", at,
        "translation_target " + *s.translation_target + " must name a connected target");
      continue;
    }
    if (untranslated_of(*t) == Axi5Untranslated::None) {
      c("NCL_AXI5_UNTRANSLATED", at,
        "translation_target " + t->name + " must be an axi5 or ace5_lite target with untranslated");
      continue;
    }
    if (t->address_width.value_or(d.address_width) < s.address_width.value_or(d.address_width))
      c("NCL_AXI5_UNTRANSLATED", at,
        "Translation target " + t->name + " address_width must be at least initiator " + s.name +
            " address_width");
  }
  for (std::size_t k = 0; k < d.targets.size(); ++k) {
    const auto &t = d.targets[k];
    if (t.log_registers)
      continue;
    const auto t_ver = untranslated_of(t);
    const auto at = "targets[" + std::to_string(k) + "].axi5.";
    for (const auto &s : d.initiators) {
      if (!connects(d, s.name, t.name))
        continue;
      const auto s_ver = untranslated_of(s);
      if (is_v12(t_ver)) {
        if (s_ver == Axi5Untranslated::None)
          c("NCL_AXI5_UNTRANSLATED", at + "untranslated",
            "A v1 or v2 target cannot accept physical requests from initiator " + s.name);
        else if (is_v34(s_ver))
          c("NCL_AXI5_UNTRANSLATED", at + "untranslated",
            "A v1 or v2 target cannot connect to v3 or v4 initiator " + s.name);
        else if (t_ver == Axi5Untranslated::V1 && s_ver == Axi5Untranslated::V2 && s.axi5->mmu_flow)
          c("NCL_AXI5_UNTRANSLATED", at + "untranslated",
            "A v1 target cannot carry AxMMUFLOW from initiator " + s.name);
      }
      if (s_ver != Axi5Untranslated::None && t_ver != Axi5Untranslated::None &&
          (!s.translation_target || *s.translation_target == t.name)) {
        if (t.axi5->sid_width < s.axi5->sid_width)
          c("NCL_AXI5_UNTRANSLATED", at + "sid_width",
            "Target sid_width must hold AxMMUSID of initiator " + s.name);
        if (t.axi5->ssid_width < s.axi5->ssid_width)
          c("NCL_AXI5_UNTRANSLATED", at + "ssid_width",
            "Target ssid_width must hold AxMMUSSID of initiator " + s.name);
      }
    }
  }
  const auto mte_of = [](const auto &endpoint) {
    return detail::axi5_port(endpoint.protocol) && endpoint.axi5 ? endpoint.axi5->mte
                                                                 : Axi5Tagging::None;
  };
  for (std::size_t k = 0; k < d.targets.size(); ++k) {
    const auto &t = d.targets[k];
    if (t.log_registers)
      continue;
    const auto t_mte = mte_of(t);
    if (t_mte < Axi5Tagging::Basic || t_mte > Axi5Tagging::Standard)
      continue;
    const auto at = "targets[" + std::to_string(k) + "].axi5.mte";
    for (const auto &s : d.initiators) {
      if (!connects(d, s.name, t.name))
        continue;
      const auto s_mte = mte_of(s);
      if (s_mte >= Axi5Tagging::Basic && s_mte <= Axi5Tagging::Standard && s_mte > t_mte)
        c("NCL_AXI5_TAGS", at,
          "Tag-capable target " + t.name + " cannot serve higher MTE level of initiator " + s.name);
    }
  }
}
template <class Endpoint>
void check_wishbone(Checks &c, const Endpoint &e, const std::string &field, bool source) {
  const bool wb = e.protocol == Protocol::Wishbone;
  if (e.cycles &&
      (!wb || (*e.cycles != WishboneCycles::Classic && *e.cycles != WishboneCycles::Pipelined)))
    c("NCL_WISHBONE_CYCLES", field + ".cycles",
      "cycles requires wishbone and must be classic or pipelined");
  if (e.burst_tags && (!wb || (*e.burst_tags && e.cycles == WishboneCycles::Pipelined)))
    c("NCL_WISHBONE_OPTION", field + ".burst_tags",
      wb ? "burst_tags requires classic Wishbone cycles" : "burst_tags requires protocol wishbone");
  if (e.address_unit && !wb)
    c("NCL_WISHBONE_OPTION", field + ".address_unit", "address_unit requires wishbone");
  if (e.retry && (!wb || source || *e.retry != WishboneRetry::Error))
    c("NCL_WISHBONE_OPTION", field + ".retry", "retry: error requires a Wishbone target");
  if (!wb)
    return;
  if (!e.address_unit ||
      (*e.address_unit != AddressUnit::Byte && *e.address_unit != AddressUnit::Word))
    c("NCL_WISHBONE_ADDRESS_UNIT", field + ".address_unit",
      "Wishbone requires address_unit: byte or word");
  const auto width = e.data_width.value_or(32);
  const unsigned address_min = width == 64 ? 4U : 3U;
  const auto bits = e.address_width.value_or(c.d.address_width);
  if ((!source && bits > 32) || (e.address_unit == AddressUnit::Word && bits < address_min))
    c("NCL_ENDPOINT_ADDRESS_WIDTH", field + ".address_width",
      "Wishbone targets use at most 32 byte-address bits and word addressing needs at least " +
          std::to_string(address_min));
}
void check_wishbone_source(Checks &c, const Initiator &e, const std::string &field) {
  if (e.protocol != Protocol::Wishbone)
    return;
  for (const auto &[set, key] : {std::pair{e.id_width.has_value(), "id_width"},
                                 {e.len_width.has_value(), "len_width"},
                                 {e.access.has_value(), "access"},
                                 {e.narrow_bursts.has_value(), "narrow_bursts"},
                                 {e.id_table_entries.has_value(), "id_table_entries"},
                                 {e.pipes.request != InitiatorPipes{}.request, "pipes.request"}})
    if (set)
      c("NCL_WISHBONE_OPTION", field + "." + key,
        "This field does not apply to a Wishbone initiator");
  if (const auto [capacity, at] = capacity_at(c.d, e, field);
      capacity != 1 && e.cycles != WishboneCycles::Pipelined)
    c("NCL_AXI4_CAPACITY_COMBINATION", at, "Classic Wishbone keeps one transfer in flight");
}
// The protocol, data width and address width of an initiator.
void check_initiator_face(Checks &c, const Initiator &initiator, const std::string &field) {
  const auto &d = c.d;
  if (initiator.slverr_only && !detail::axi_response_protocol(initiator.protocol))
    c("NCL_UNSUPPORTED_PROTOCOL", field + ".slverr_only",
      "This protocol has its own error signal. slverr_only applies to AXI initiators");
  check_wishbone(c, initiator, field, true);
  check_wishbone_source(c, initiator, field);
  check_ahb5(c, initiator.protocol, initiator.ahb5, field, true);
  check_axi5(c, initiator.protocol, initiator.axi5, field, true);
  check_read_cmo(c, initiator, field);
  check_ace5_opcodes(c, initiator, field);
  if (detail::axi5_port(initiator.protocol) && initiator.axi5 &&
      initiator.axi5->atomic.value_or(false) &&
      initiator.access.value_or(Access::ReadWrite) != Access::ReadWrite)
    c("NCL_AXI5_PROPERTIES", field + ".axi5.atomic",
      "Atomic transactions require a read-write initiator (AW, W, R and B)");
  if (initiator.protocol) {
    if (*initiator.protocol == Protocol::Apb2)
      c("NCL_UNSUPPORTED_PROTOCOL", field + ".protocol",
        "APB2 initiators are not supported: an APB2 manager expects every transfer to complete in "
        "its first access cycle, which a network does not provide; use apb3 or apb4");
    else if (*initiator.protocol == Protocol::Apb5 || *initiator.protocol == Protocol::Apb4 ||
             *initiator.protocol == Protocol::Apb3)
      check_apb_initiator(d, initiator, field, c);
    else if (detail::ahb_protocol(initiator.protocol))
      check_ahb_initiator(d, initiator, field, c);
    else if (initiator.protocol == Protocol::Axi4Lite && initiator.data_width > 64)
      c("NCL_UNSUPPORTED_PROTOCOL", field + ".protocol",
        "AXI4-Lite initiators support 32 or 64 data bits");
    else if (!detail::protocol_caps(*initiator.protocol).ingress)
      c("NCL_UNSUPPORTED_PROTOCOL", field + ".protocol",
        "Initiators support " + detail::supported_protocols(true));
  }
  const unsigned source_address_min =
      apb_initiator(initiator) ? 1U
      : (initiator.protocol == Protocol::Axi4Lite || initiator.protocol == Protocol::TlUl ||
         initiator.protocol == Protocol::TlUh)
          ? 2U
          : 12U;
  if (!initiator.address_width && d.address_width < source_address_min)
    c("NCL_ENDPOINT_ADDRESS_WIDTH", field + ".address_width",
      "The source address width is below its protocol minimum; widen the global address or "
      "set address_width");
  if (initiator.address_width &&
      (*initiator.address_width < source_address_min || *initiator.address_width > d.address_width))
    c("NCL_ENDPOINT_ADDRESS_WIDTH", field + ".address_width",
      "Source addresses require at least 1 bit for APB, 2 for AXI4-Lite or 12 for full AXI, AHB "
      "and Wishbone, and no more than the global width");
}
// The transaction ports, narrow bursts, capacity and ID table of an initiator. Returns whether
// it is a full AXI4 or AXI3 initiator with more than one outstanding burst.
bool check_initiator_bursts(Checks &c, const Initiator &initiator, const std::string &field) {
  const auto options = c.d.transport.value_or(TransportOptions{});
  const bool lite_source = initiator.protocol == Protocol::Axi4Lite;
  // check_apb_initiator and check_ahb_initiator own the port and burst rules of their faces.
  const bool face_source = apb_initiator(initiator) || detail::ahb_protocol(initiator.protocol) ||
                           initiator.protocol == Protocol::Wishbone;
  const auto protocol = initiator.protocol.value_or(Protocol::Axi4);
  const std::string protocol_name = protocol == Protocol::Axi5       ? "AXI5"
                                    : protocol == Protocol::Ace5Lite ? "ACE5-Lite"
                                    : protocol == Protocol::Axi3     ? "AXI3"
                                                                     : "AXI4";
  // An AXI3 AxLEN has four bits: bursts of at most 16 beats.
  const bool axi3 = protocol == Protocol::Axi3;
  for (const auto &[name, value, limit] :
       {std::tuple{"id_width", initiator.id_width, 16U},
        std::tuple{"len_width", initiator.len_width, axi3 ? 4U : 8U}}) {
    if (!value || face_source)
      continue;
    if (lite_source)
      c("NCL_ENDPOINT_TRANSACTION_WIDTH", field + "." + name,
        "AXI4-Lite sources carry no ID or length ports");
    else if (*value > limit)
      c("NCL_ENDPOINT_TRANSACTION_WIDTH", field + "." + name,
        protocol_name + " source " + name + " must be 0 to " + std::to_string(limit));
  }
  if (initiator.narrow_bursts && !face_source) {
    if (*initiator.narrow_bursts != NarrowBursts::Merge &&
        *initiator.narrow_bursts != NarrowBursts::MergeModifiable)
      c("NCL_AXI4_NARROW_BURSTS", field + ".narrow_bursts", "Expected merge or merge_modifiable");
    else if (lite_source)
      c("NCL_AXI4_NARROW_BURSTS", field + ".narrow_bursts",
        *initiator.narrow_bursts == NarrowBursts::Merge
            ? "AXI4-Lite initiators issue single beats and have no narrow bursts to merge"
            : "AXI4-Lite initiators issue single beats and have no narrow bursts to split");
  }
  if (initiator.max_outstanding &&
      (*initiator.max_outstanding == 0 || *initiator.max_outstanding > 64))
    c("NCL_AXI4_CAPACITY", field + ".max_outstanding",
      "The shared outstanding capacity must be 1 to 64");
  // APB initiators keep one transfer (check_apb_initiator diagnoses it). A Lite source has one
  // ordering key per direction; its shared table can limit those two keys to one entry.
  const auto capacity = capacity_at(c.d, initiator, field).first;
  const bool multi = capacity > 1 && capacity <= 64 && !face_source;
  // The ID table: the {direction, AXI ID} keys a source has in flight at once, reads and writes
  // together. Lite has no AXI ID, so its key is just the direction.
  const auto ids =
      initiator.id_table_entries ? initiator.id_table_entries : options.id_table_entries;
  if (face_source && initiator.id_table_entries)
    c("NCL_AXI4_ID_CAPACITY", field + ".id_table_entries",
      "APB, AHB and Wishbone initiators have no source ID table");
  else if (ids && !face_source && (capacity > 1 || initiator.id_table_entries)) {
    const auto ids_at = initiator.id_table_entries ? field + ".id_table_entries"
                                                   : std::string("transport.id_table_entries");
    const unsigned width = initiator.id_width.value_or(4);
    const bool one_way =
        initiator.access == Access::ReadOnly || initiator.access == Access::WriteOnly;
    const unsigned keys = lite_source ? 1U : (1U << std::min(width, 6U));
    const unsigned bound = std::min(capacity, keys * (one_way ? 1U : 2U));
    if (!lite_source && initiator.id_table_entries && capacity < 2)
      c("NCL_AXI4_ID_CAPACITY", ids_at, "An ID table needs more than one outstanding burst");
    else if (*ids == 0 || *ids > bound)
      c("NCL_AXI4_ID_CAPACITY", ids_at,
        lite_source ? "The AXI4-Lite ID table holds 1 to min(max_outstanding, directions) = " +
                          std::to_string(bound) + " entries for this initiator"
                    : "The ID table holds 1 to min(max_outstanding, directions * 2^ID width) = " +
                          std::to_string(bound) + " entries for this initiator");
  }
  return multi;
}
// Validate classes before building their total, disjoint numeric partition.
void check_source_paths(Checks &c, const Initiator &initiator, const std::string &field) {
  const auto &classes = initiator.route_classes;
  const auto at = field + ".route_classes";
  const auto fail = [&](const std::string &where, const std::string &message) {
    c("NCL_SOURCE_PATH", where, message);
  };
  if (classes.empty()) {
    if (initiator.default_class || !initiator.id_ranges.empty())
      fail(at, "Declare route_classes before default_class or id_ranges");
    return;
  }
  const unsigned width = initiator.id_width.value_or(4);
  if (!full_axi(initiator.protocol) || width > 16 || classes.size() > std::min(32U, 1U << width)) {
    fail(at, "A full AXI source has 1 to min(32, 2^id_width) route classes");
    return;
  }
  std::set<std::string> names;
  if (std::ranges::any_of(
          classes, [&](const auto &name) { return name.empty() || !names.insert(name).second; })) {
    fail(at, "Route class names must be nonempty and unique");
    return;
  }
  if (!initiator.default_class || !names.contains(*initiator.default_class)) {
    fail(field + ".default_class", "default_class must name a declared route class");
    return;
  }
  auto ranges = initiator.id_ranges;
  std::ranges::sort(ranges, {}, &IdRange::first);
  unsigned last = 0;
  std::string previous;
  for (const auto &r : ranges) {
    if (r.first > r.last || r.last >= (1U << width) || !names.contains(r.route_class)) {
      fail(field + ".id_ranges", "Each closed ID range must fit AxID and name a declared class");
      return;
    }
    if (!previous.empty() && r.first <= last && r.route_class != previous) {
      fail(field + ".id_ranges", "ID ranges of different classes must not overlap");
      return;
    }
    if (previous.empty() || r.first > last) {
      previous = r.route_class;
      last = r.last;
    } else {
      last = std::max(last, r.last);
    }
  }
  std::set<unsigned> reached;
  for (const auto &r : detail::class_partition(initiator))
    reached.insert(r.path);
  if (reached.size() != classes.size())
    fail(at, "Every declared route class must receive at least one AxID");
}
void check_initiators(Checks &c) {
  const auto &d = c.d;
  std::set<std::string> names;
  bool multi_sources = false;
  for (std::size_t i = 0; i < d.initiators.size(); ++i) {
    const auto &initiator = d.initiators[i];
    const auto field = "initiators[" + std::to_string(i) + "]";
    c.name(initiator.name, field + ".name");
    const auto &qos = initiator.qos;
    if (qos.levels.read > 7 || qos.levels.write > 7)
      c("NCL_QOS_LEVEL", field + ".qos.levels", "Fixed scheduling levels must be 0..7");
    if (const auto &l = qos.shaper;
        l && (l->bytes_per_1024_cycles.value_or(0) > 65535 || l->burst_bytes > 65535))
      c("NCL_QOS_SHAPER", field + ".qos.shaper",
        "A shaper's bytes_per_1024_cycles and burst_bytes are each 0..65535");
    else if (l && l->bytes_per_1024_cycles && l->bytes_per_32768_cycles)
      c("NCL_QOS_SHAPER", field + ".qos.shaper",
        "Choose either bytes_per_1024_cycles or bytes_per_32768_cycles");
    else if (l && l->bytes_per_32768_cycles.value_or(0) > 2097151)
      c("NCL_QOS_SHAPER", field + ".qos.shaper", "A shaper's bytes_per_32768_cycles is 0..2097151");
    if (const auto &g = qos.marker;
        g && (g->under_level > 7 || g->over_level > 7 || g->threshold_percent > 100))
      c("NCL_QOS_MARKER", field + ".qos.marker",
        "A marker's levels are 0..7 and its threshold_percent 0..100");
    else if (g && (!qos.shaper || qos.levels != QosLevels{}))
      c("NCL_QOS_MARKER", field + ".qos.marker",
        "A marker needs a shaper and excludes fixed levels");
    if (const auto &m = initiator.qos.axqos_map; !m.empty()) {
      const auto at = field + ".qos.axqos_map";
      if (!full_axi(initiator.protocol))
        c("NCL_QOS_MAP", at, "An AxQOS map needs a full AXI initiator");
      else if (m.size() > 16 || !std::has_single_bit(m.size()) ||
               std::ranges::any_of(m, [](unsigned v) { return v > 7; }) ||
               !std::ranges::is_sorted(m) || m.size() < 2)
        c("NCL_QOS_MAP", at, "An AxQOS map lists 2, 4, 8 or 16 levels of 0..7 that never decrease");
      else if (qos.shaper || qos.marker || qos.levels != QosLevels{})
        c("NCL_QOS_MAP", at,
          "An AxQOS map sets the source's levels and excludes fixed levels, a shaper and a "
          "marker");
    }
    for (const auto &[key, pipe] : {std::pair{"request", &initiator.pipes.request},
                                    std::pair{"packets", &initiator.pipes.packets},
                                    std::pair{"response", &initiator.pipes.response}})
      check_endpoint_pipe(*pipe, field + ".pipes." + key, c);
    if (initiator.pipes.request != InitiatorPipes{}.request && !full_axi(initiator.protocol))
      c("NCL_ENDPOINT_PIPE", field + ".pipes.request", "Port pipes need a full AXI initiator");
    else if (initiator.pipes.request.slice == PipeSlice::None)
      c("NCL_ENDPOINT_PIPE", field + ".pipes.request", "Expected slice backward, forward or full");
    if (initiator.pipes.response != InitiatorPipes{}.response && !full_axi(initiator.protocol))
      c("NCL_ENDPOINT_PIPE", field + ".pipes.response", "Port pipes need a full AXI initiator");
    if (initiator.pipes.response.slice != PipeSlice::Forward &&
        initiator.pipes.response.slice != PipeSlice::Full)
      c("NCL_ENDPOINT_PIPE", field + ".pipes.response", "Expected slice forward or full");
    check_initiator_face(c, initiator, field);
    multi_sources |= check_initiator_bursts(c, initiator, field);
    check_source_paths(c, initiator, field);
    if (!names.insert(initiator.name).second)
      c("NCL_NAME_COLLISION", field + ".name", "Duplicate initiator name");
    if (c.clocked)
      c.name(initiator.clock_domain, field + ".clock_domain");
    if (c.clocked ? !c.domains.contains(initiator.clock_domain)
                  : initiator.clock_domain != d.initiators.front().clock_domain)
      c("NCL_DOMAIN_REFERENCE", field + ".clock_domain", "Unknown clock domain");
  }
  if (d.transport && d.transport->id_table_entries && !multi_sources)
    c("NCL_AXI4_ID_CAPACITY", "transport.id_table_entries",
      "An ID table needs an initiator with more than one outstanding transaction that is not APB, "
      "AHB or Wishbone");
}
// The protocol profile, data width and transaction ports of a target.
void check_target_face(Checks &c, const Target &t, const std::string &field) {
  const auto &d = c.d;
  const auto network_bits = c.network_bits;
  const auto protocol = t.protocol.value_or(Protocol::Axi4);
  const auto &caps = detail::protocol_caps(protocol);
  const bool narrow_address = t.address_width.value_or(d.address_width) <= 32;
  if (!caps.egress)
    c("NCL_UNSUPPORTED_PROTOCOL", field + ".protocol",
      "Targets support " + detail::supported_protocols(false));
  else if (detail::ahb_protocol(t.protocol) && !narrow_address)
    c("NCL_AHB_OUTLET_PROFILE", field + ".protocol",
      "AHB targets support at most 32 local address bits; set address_width when the global width "
      "exceeds 32");
  else if (caps.apb && (!narrow_address || (network_bits == 64 && t.data_width > 32)))
    c("NCL_APB_BURST_OUTLET_PROFILE", field + ".protocol",
      "APB targets support 8, 16 or 32 data bits and at most 32 local address bits; set "
      "address_width when the global width exceeds 32");
  else if (t.protocol == Protocol::Axi4Lite && ((t.data_width.value_or(network_bits) != 32 &&
                                                 t.data_width.value_or(network_bits) != 64) ||
                                                !narrow_address))
    c("NCL_AXI_LITE_OUTLET_PROFILE", field + ".protocol",
      "Dedicated AXI4-Lite targets require 32- or 64-bit target data and at most 32 local "
      "address bits; set address_width when the global width exceeds 32");
  if (t.data_width) {
    const auto width = *t.data_width;
    // Only APB targets take 8 or 16 bits, a narrow face of a 32-bit engine.
    if (!detail::width_in(caps.egress_widths, width))
      c("NCL_ENDPOINT_DATA_WIDTH", field + ".data_width",
        "Target data width must be 32, 64, 128, 256, 512 or 1024");
    else if (caps.apb && width > 32)
      c("NCL_ENDPOINT_DATA_WIDTH", field + ".data_width",
        "APB targets support 8, 16 or 32 data bits");
  }
  // Ports of an AXI4 target; its AxLEN carries one beat of every source.
  const auto wide = std::ranges::find_if(d.initiators, [&](const Initiator &i) {
    return connects(d, i.name, t.name) &&
           source_engine_width(i, c.source_bits) > t.data_width.value_or(network_bits)
                                                       << t.len_width.value_or(4);
  });
  const bool axi = full_axi(protocol);
  const bool bad_id = !axi ? t.id_width.has_value() : t.id_width > 31U;
  // The text names the protocol of the rejected port.
  const std::string name = protocol == Protocol::Axi5       ? "AXI5"
                           : protocol == Protocol::Ace5Lite ? "ACE5-Lite"
                           : protocol == Protocol::Axi3     ? "AXI3"
                                                            : "AXI4";
  if (bad_id || (!axi ? t.len_width.has_value() : t.len_width.value_or(4) - 4 > 4))
    c("NCL_ENDPOINT_TRANSACTION_WIDTH", field + (bad_id ? ".id_width" : ".len_width"),
      !axi     ? "Only full AXI targets have ID ports, 0 to 31 bits, and length ports, 4 to 8 bits"
      : bad_id ? name + " target ID ports have 0 to 31 bits"
      : protocol == Protocol::Axi3 ? "AXI3 targets have 4-bit length ports"
                                   : name + " target length ports have 4 to 8 bits");
  // An AXI3 AxLEN has four bits.
  else if (protocol == Protocol::Axi3 && t.len_width.value_or(4) != 4)
    c("NCL_ENDPOINT_TRANSACTION_WIDTH", field + ".len_width",
      "AXI3 targets have 4-bit length ports");
  else if (axi && wide != d.initiators.end())
    c("NCL_ENDPOINT_TRANSACTION_WIDTH", field + ".len_width",
      "2^len_width target words must hold one beat of initiator " + wide->name);
}
// Attribute mapping of a target: signals the protocol lacks must hold a preset's bits, never a
// mapping that would be silently dropped.
void check_target_attributes(Checks &c, const Target &t, const std::string &field) {
  const auto protocol = t.protocol.value_or(Protocol::Axi4);
  const auto &caps = detail::protocol_caps(protocol);
  if (!t.attributes && caps.attributes)
    c("NCL_TARGET_ATTRIBUTES", field + ".attributes",
      "Full AXI, AXI4-Lite, APB5, APB4 and AHB targets need attributes, for example amba");
  if (!t.attributes)
    return;
  if (t.protocol == Protocol::Ahb5 && *t.attributes != TargetAttributes::amba())
    c("NCL_AHB5_PROPERTIES", field + ".attributes", "AHB5 targets require attributes: amba");
  const auto valid = [](const auto &bits) {
    return std::ranges::all_of(bits, [](const AttributeBit &bit) {
      return bit.source >= AttributeSource::Zero && bit.source <= AttributeSource::Instruction;
    });
  };
  const auto amba = TargetAttributes::amba(), zero = TargetAttributes::zero();
  const auto unused = [&](auto member) {
    return (*t.attributes).*member != amba.*member && (*t.attributes).*member != zero.*member;
  };
  const bool axi = full_axi(protocol), ahb = detail::ahb_protocol(protocol);
  // An AXI5 target can omit AxCACHE, and AxPROT with its AxPRIV, AxINST and AxPAS replacements.
  const auto ports = detail::axi5_request_ports(detail::axi5_properties(protocol, t.axi5));
  const bool cache_port = axi && ports.cache;
  const bool prot_port = !ahb && (ports.prot || ports.priv_inst || ports.pas);
  // AxDOMAIN goes out unchanged, so AxCACHE keeps its memory type: Device and Non-cacheable stay
  // System requests (IHI 0022 Issue L, A8.3.1 and A8.3.4).
  if (ports.domain && cache_port &&
      (t.attributes->read_cache != amba.read_cache ||
       t.attributes->write_cache != amba.write_cache))
    c("NCL_TARGET_ATTRIBUTES", field + ".attributes",
      "A target with AxDOMAIN ports needs the amba AxCACHE mapping, so that AxCACHE and AxDOMAIN "
      "agree");
  if (!ports.domain && ports.read_cmo && cache_port && t.attributes->read_cache != amba.read_cache)
    c("NCL_TARGET_ATTRIBUTES", field + ".attributes",
      "A target with cmo_on_read needs the amba ARCACHE mapping to keep the memory type");
  if (!ports.domain &&
      (ports.write_cmo || ports.prefetch || ports.write_zero || ports.write_no_snoop_full ||
       ports.invalidate_hint) &&
      cache_port && t.attributes->write_cache != amba.write_cache)
    c("NCL_TARGET_ATTRIBUTES", field + ".attributes",
      "A target with write cache maintenance or line-hint opcodes needs the amba AWCACHE mapping "
      "to keep the memory type");
  if (!caps.attributes)
    c("NCL_TARGET_ATTRIBUTES", field + ".attributes",
      protocol == Protocol::Wishbone ? "Wishbone targets have no protection or cache signals"
                                     : "APB3 and APB2 targets have no PPROT to map");
  else if (!valid(t.attributes->read_cache) || !valid(t.attributes->write_cache) ||
           !valid(t.attributes->prot) || !valid(t.attributes->hprot))
    c("NCL_TARGET_ATTRIBUTES", field + ".attributes", "Unknown attribute source");
  else if ((!cache_port &&
            (unused(&TargetAttributes::read_cache) || unused(&TargetAttributes::write_cache))) ||
           (!prot_port && unused(&TargetAttributes::prot)) ||
           (!ahb && unused(&TargetAttributes::hprot)))
    c("NCL_TARGET_ATTRIBUTES", field + ".attributes",
      "A mapping for a signal this target protocol lacks would be ignored");
}
// Protocol options of a target: back-to-back APB access, FIXED bursts, AHB burst shaping and
// HRESP width, the timeout and the in-flight capacity. Burst shaping exists only on the AHB
// outlet: other targets have no HBURST, so even an explicit default is rejected there.
void check_target_options(Checks &c, const Target &t, const std::string &field) {
  check_wishbone(c, t, field, false);
  if (t.protocol == Protocol::Wishbone && t.flows != 1)
    c("NCL_WISHBONE_OPTION", field + ".flows", "Wishbone targets require one flow");
  check_ahb5(c, t.protocol, t.ahb5, field, false);
  check_axi5(c, t.protocol, t.axi5, field, false);
  check_read_cmo(c, t, field);
  check_ace5_opcodes(c, t, field);
  if (const auto &m = t.axqos_levels; !m.empty()) {
    const auto at = field + ".axqos_levels";
    if (!axi4_port(t.protocol))
      c("NCL_QOS_MAP", at, "AxQOS levels need an axi4, axi5 or ace5_lite target");
    else if (m.size() != 8 || std::ranges::any_of(m, [](unsigned v) { return v > 15; }) ||
             !std::ranges::is_sorted(m))
      c("NCL_QOS_MAP", at,
        "AxQOS levels list 8 values of 0..15, one per level, that never decrease");
  }
  if (t.region_port && !axi4_port(t.protocol))
    c("NCL_TARGET_REGION", field + ".region_port",
      "AxREGION ports need an axi4, axi5 or ace5_lite target");
  if (t.protocol == Protocol::Ahb5 && t.hresp_width.value_or(1) != 1)
    c("NCL_TARGET_AHB_HRESP", field + ".hresp_width", "AHB5 requires one-bit HRESP");
  const auto &caps = detail::protocol_caps(t.protocol.value_or(Protocol::Axi4));
  for (const auto &[key, pipe] :
       {std::pair{"arrival", &t.pipes.arrival}, std::pair{"response", &t.pipes.response},
        std::pair{"request", &t.pipes.request}})
    check_endpoint_pipe(*pipe, field + ".pipes." + key, c);
  if (t.apb_back_to_back && !caps.apb)
    c("NCL_TARGET_APB_ACCESS", field + ".apb_back_to_back",
      "Back-to-back access requires an APB5, APB4, APB3 or APB2 target");
  // An outlet timer must see its target's handshakes.
  if (t.pipes.request != TargetPipes{}.request && (!full_axi(t.protocol) || t.timeout))
    c("NCL_ENDPOINT_PIPE", field + ".pipes.request",
      "Port pipes need a full AXI target without timeout");
  if (t.pipes.request.slice != PipeSlice::Forward && t.pipes.request.slice != PipeSlice::Full)
    c("NCL_ENDPOINT_PIPE", field + ".pipes.request", "Expected slice forward or full");
  if (t.fixed_bursts && *t.fixed_bursts != FixedBursts::Reject &&
      *t.fixed_bursts != FixedBursts::Single)
    c("NCL_TARGET_FIXED_BURSTS", field + ".fixed_bursts", "Expected reject or single");
  else if (t.fixed_bursts && !caps.fixed_single)
    c("NCL_TARGET_FIXED_BURSTS", field + ".fixed_bursts",
      "Full AXI targets receive FIXED bursts unchanged; fixed_bursts applies to dedicated apb5, "
      "apb4, apb3, apb2, axi4_lite, ahb_lite, ahb5, wishbone, tl_ul and tl_uh targets");
  if (t.undefined_length_bursts && !caps.ahb_shape)
    c("NCL_TARGET_AHB_BURSTS", field + ".undefined_length_bursts",
      "Burst shaping applies to AHB targets only");
  if (t.hresp_width && !caps.ahb_shape)
    c("NCL_TARGET_AHB_HRESP", field + ".hresp_width", "hresp_width applies to AHB targets only");
  else if (t.hresp_width && *t.hresp_width != 1 && *t.hresp_width != 2)
    c("NCL_TARGET_AHB_HRESP", field + ".hresp_width",
      "Expected 1 (AHB-Lite/AHB5) or 2 (AMBA 2 AHB)");
  if (t.timeout && !detail::valid_timeout_cycles(t.timeout->cycles))
    c("NCL_TARGET_TIMEOUT", field + ".timeout.cycles", "Timeout cycles must be 16 to 1048576");
  else if (t.timeout && t.timeout->on_expiry != TimeoutAction::Report &&
           t.timeout->on_expiry != TimeoutAction::Error)
    c("NCL_TARGET_TIMEOUT", field + ".timeout.on_expiry", "Expected report or error");
  else if (t.timeout && !caps.timeout)
    c("NCL_TARGET_TIMEOUT", field + ".timeout",
      "APB2 targets complete every access in a fixed number of cycles and cannot stall");
  // A dedicated AXI4-Lite target pipelines up to 256 packets of one direction; AXI4 and AXI3
  // targets keep 1..16, 32, 64 or 128 bursts in flight; AXI5, ACE5-Lite, TileLink and pipelined
  // Wishbone targets keep 1..16.
  const auto proto = t.protocol.value_or(Protocol::Axi4);
  const bool lite = proto == Protocol::Axi4Lite;
  const bool wb_pipeline = proto == Protocol::Wishbone && t.cycles == WishboneCycles::Pipelined;
  const bool axi_large = proto == Protocol::Axi4 || proto == Protocol::Axi3;
  if (t.max_outstanding) {
    const unsigned n = *t.max_outstanding;
    if (lite) {
      if (n == 0 || n > 256U)
        c("NCL_AXI4_CAPACITY", field + ".max_outstanding",
          "An AXI4-Lite target keeps 1 to 256 packets of one direction in flight");
    } else if (axi_large) {
      if (!detail::valid_axi_target_capacity(n))
        c("NCL_AXI4_CAPACITY", field + ".max_outstanding",
          "An AXI4 or AXI3 target keeps 1 to 16, 32, 64 or 128 packets in flight");
    } else if (n == 0 || n > detail::max_target_packet_contexts) {
      c("NCL_AXI4_CAPACITY", field + ".max_outstanding",
        proto == Protocol::Axi5 || proto == Protocol::Ace5Lite
            ? "AXI5 and ACE5-Lite targets keep 1 to 16 packets in flight"
        : detail::tilelink_protocol(proto)
            ? "TileLink targets keep 1 to 16 packet contexts in flight"
        : proto == Protocol::Wishbone
            ? "Wishbone targets keep at most 16 requests in flight"
            : "The in-flight capacity of a target (reads and writes combined) must be 1 to 16");
    } else if (n > caps.max_outstanding && !wb_pipeline) {
      c("NCL_AXI4_CAPACITY_COMBINATION", field + ".max_outstanding",
        "Dedicated APB, AHB and Wishbone targets keep one burst in flight");
    }
  }
  if (t.capacity_split) {
    const unsigned total = t.max_outstanding.value_or(1);
    const auto &split = *t.capacity_split;
    if (!axi_large)
      c("NCL_AXI4_CAPACITY", field + ".capacity_split",
        "capacity_split applies only to AXI4 and AXI3 targets");
    else if (t.access.value_or(Access::ReadWrite) != Access::ReadWrite)
      c("NCL_AXI4_CAPACITY", field + ".capacity_split",
        "capacity_split requires a read-write target");
    else if (total <= 1)
      c("NCL_AXI4_CAPACITY", field + ".capacity_split",
        "capacity_split requires max_outstanding above 1");
    else if (split.reads == 0 || split.writes == 0 ||
             std::uint64_t{split.reads} + std::uint64_t{split.writes} != total)
      c("NCL_AXI4_CAPACITY", field + ".capacity_split",
        "capacity_split reads and writes must each be at least 1 and sum to max_outstanding");
  }
  if (t.wrap_start_words) {
    const auto at = field + ".wrap_start_words";
    const unsigned reads = t.max_outstanding.value_or(1);
    if (proto != Protocol::Axi4)
      c("NCL_TARGET_WRAP_START_WORDS", at, "wrap_start_words applies only to AXI4 targets");
    else if (reads <= 1)
      c("NCL_TARGET_WRAP_START_WORDS", at, "wrap_start_words requires max_outstanding above 1");
    else if (*t.wrap_start_words == 0 || *t.wrap_start_words > reads)
      c("NCL_TARGET_WRAP_START_WORDS", at,
        "wrap_start_words must be 1 to max_outstanding (" + std::to_string(reads) + ")");
  }
  if (wb_pipeline && t.max_outstanding > 1 &&
      t.exclusive.value_or(ExclusiveAccess::None) != ExclusiveAccess::None)
    c("NCL_AXI4_CAPACITY_COMBINATION", field + ".max_outstanding",
      "A pipelined Wishbone target with several requests in flight cannot monitor exclusives");
}
// The exclusive access mode and monitors of a target.
void check_target_exclusive(Checks &c, const Target &t, const std::string &field) {
  if (!t.exclusive && !t.exclusive_monitor && t.exclusive_owner_flags.empty())
    return;
  const auto mode = t.exclusive.value_or(ExclusiveAccess::None);
  const auto at = field + (t.exclusive ? ".exclusive" : ".exclusive_monitor");
  const auto keys = exclusive_keys(c.d, t);
  if (mode != ExclusiveAccess::None && mode != ExclusiveAccess::Network &&
      mode != ExclusiveAccess::Target)
    c("NCL_TARGET_EXCLUSIVE", field + ".exclusive", "Expected none, network or target");
  else if (t.exclusive_monitor && mode != ExclusiveAccess::Network)
    c("NCL_TARGET_EXCLUSIVE", field + ".exclusive_monitor",
      "exclusive_monitor applies to exclusive: network only");
  else if (mode == ExclusiveAccess::None && !t.exclusive_owner_flags.empty())
    c("NCL_TARGET_EXCLUSIVE", field + ".exclusive_owner_flags",
      "exclusive_owner_flags applies to exclusive: network or target only");
  else if (mode == ExclusiveAccess::None)
    ;
  else if (mode == ExclusiveAccess::Network &&
           std::ranges::any_of(c.d.initiators,
                               [&](const Initiator &i) { return i.translation_target == t.name; }))
    c("NCL_TARGET_EXCLUSIVE", at,
      "A translation target cannot use exclusive: network. Use exclusive: target or none");
  else if (mode == ExclusiveAccess::Target &&
           !detail::protocol_caps(t.protocol.value_or(Protocol::Axi4)).lock &&
           t.protocol != Protocol::Ahb5)
    c("NCL_TARGET_EXCLUSIVE", at,
      "Only AXI5, ACE5-Lite, AXI4, AXI3 and AHB5 targets have exclusive ports. APB, AHB-Lite, "
      "AXI4-Lite and Wishbone targets use exclusive: network");
  else if (t.access == Access::ReadOnly)
    c("NCL_TARGET_EXCLUSIVE", at, "A read-only target supports no exclusive access (AXI A10.2.2)");
  else if (t.access == Access::WriteOnly)
    c("NCL_TARGET_EXCLUSIVE", at,
      "A write-only target supports no exclusive access: an exclusive write follows an exclusive "
      "read (AXI A7.2)");
  else if (keys == 0)
    c("NCL_TARGET_EXCLUSIVE", at,
      "No read-write AXI5, ACE5-Lite, AXI4 or AXI3 initiator and no AHB5 initiator with "
      "exclusive: true reaches this target, so no exclusive access can arrive");
  else if (mode == ExclusiveAccess::Target && t.exclusive_owner_flags.empty())
    c("NCL_TARGET_EXCLUSIVE", field + ".exclusive_owner_flags",
      "exclusive: target requires exclusive_owner_flags to identify the owner");
  else {
    const auto &flags = c.d.transport.value_or(TransportOptions{}).user_flags;
    for (std::size_t i = 0; i < t.exclusive_owner_flags.size(); ++i) {
      const auto &name = t.exclusive_owner_flags[i];
      if (std::ranges::find(flags, name) == flags.end())
        c("NCL_TARGET_EXCLUSIVE", field + ".exclusive_owner_flags[" + std::to_string(i) + "]",
          "Not a user flag of transport.user_flags");
      else if (std::ranges::count(t.exclusive_owner_flags, name) > 1)
        c("NCL_TARGET_EXCLUSIVE", field + ".exclusive_owner_flags[" + std::to_string(i) + "]",
          "Duplicate user flag name");
    }
    if (const auto &monitor = t.exclusive_monitor) {
      if (!std::has_single_bit(monitor->granule_bytes) || monitor->granule_bytes > 128)
        c("NCL_TARGET_EXCLUSIVE", field + ".exclusive_monitor.granule_bytes",
          "granule_bytes must be a power of two from 1 to 128");
      if (const auto count = monitor->reservations) {
        const auto limit = detail::exclusive_reservation_limit(c.d, t);
        if (*count == 0 || *count > 16)
          c("NCL_TARGET_EXCLUSIVE", field + ".exclusive_monitor.reservations",
            "reservations must be 1 to 16");
        else if (*count > limit)
          c("NCL_TARGET_EXCLUSIVE", field + ".exclusive_monitor.reservations",
            "reservations exceeds the " + std::to_string(limit) + " owner values");
      }
    }
  }
}
// Atomic transaction support of a target (AXI5 A6.4).
void check_target_atomic(Checks &c, const Target &t, const std::string &field) {
  const auto mode = t.atomic.value_or(AtomicAccess::None);
  if (detail::axi5_port(t.protocol) && t.axi5 && t.axi5->atomic) {
    const bool want = mode == AtomicAccess::Target;
    if (*t.axi5->atomic != want)
      c("NCL_AXI5_PROPERTIES", field + ".axi5.atomic",
        want ? "Target axi5.atomic cannot be false when target atomic is target"
             : "Target axi5.atomic can be true only when target atomic is target");
  }
  if (!t.atomic)
    return;
  const auto at = field + ".atomic";
  if (mode != AtomicAccess::None && mode != AtomicAccess::Network && mode != AtomicAccess::Target)
    c("NCL_TARGET_ATOMIC", at, "Expected none, network or target");
  else if (mode == AtomicAccess::None)
    ;
  else if (mode == AtomicAccess::Target && !detail::axi5_port(t.protocol) &&
           t.protocol != Protocol::TlUh)
    c("NCL_TARGET_ATOMIC", at, "atomic: target requires an axi5, ace5_lite or tl_uh target");
  else if (mode == AtomicAccess::Network && !full_axi(t.protocol))
    c("NCL_TARGET_ATOMIC", at, "atomic: network requires a full AXI target");
  else if (t.access == Access::ReadOnly || t.access == Access::WriteOnly)
    c("NCL_TARGET_ATOMIC", at,
      "A read-only or write-only target cannot support atomic transactions");
}
// Atomic transactions are not supported in a network that also carries memory tags or
// untranslated v2 to v4 responses: those burst fields and response codes are not verified
// together. Each atomic endpoint gets one diagnostic per missing combination.
void check_atomic_combinations(Checks &c) {
  const auto &d = c.d;
  std::vector<std::pair<std::string, std::string>> atomic; // field and endpoint name
  for (std::size_t i = 0; i < d.initiators.size(); ++i) {
    const auto &s = d.initiators[i];
    if (detail::axi5_port(s.protocol) && s.axi5 && s.axi5->atomic.value_or(false))
      atomic.emplace_back("initiators[" + std::to_string(i) + "].axi5.atomic", s.name);
    else if (s.protocol == Protocol::TlUh && s.atomic.value_or(false))
      atomic.emplace_back("initiators[" + std::to_string(i) + "].atomic", s.name);
  }
  for (std::size_t k = 0; k < d.targets.size(); ++k)
    if (d.targets[k].atomic.value_or(AtomicAccess::None) != AtomicAccess::None)
      atomic.emplace_back("targets[" + std::to_string(k) + "].atomic", d.targets[k].name);
  if (atomic.empty())
    return;
  std::optional<std::string> tagged, untranslated, extended_resp;
  const auto look = [&](const auto &endpoint) {
    if (!detail::axi5_port(endpoint.protocol) || !endpoint.axi5)
      return;
    if (!tagged && endpoint.axi5->mte != Axi5Tagging::None)
      tagged = endpoint.name;
    if (!untranslated && endpoint.axi5->untranslated >= Axi5Untranslated::V2)
      untranslated = endpoint.name;
    if (!extended_resp && (endpoint.axi5->prefetch || endpoint.axi5->write_deferrable ||
                           endpoint.axi5->shareable_cache))
      extended_resp = endpoint.name;
  };
  for (const auto &s : d.initiators)
    look(s);
  for (const auto &t : d.targets)
    look(t);
  for (const auto &[field, name] : atomic) {
    if (tagged)
      c("NCL_AXI5_ATOMIC_TAGS", field,
        "Atomic transactions of " + name + " are not supported in a network with memory tagging (" +
            *tagged + ")");
    if (untranslated)
      c("NCL_AXI5_ATOMIC_UNTRANSLATED", field,
        "Atomic transactions of " + name +
            " are not supported in a network with untranslated v2 to v4 (" + *untranslated + ")");
    if (extended_resp)
      c("NCL_AXI5_ATOMIC_RESPONSES", field,
        "Atomic transactions of " + name +
            " are not supported in a network with three-bit ACE5-Lite responses (" +
            *extended_resp + ")");
  }
}
// Target mappings as (begin, field, end).
// One mapping of a target: inside the address space, whole pages or a power-of-two sub-page
// aligned to its size, its local interval within the local address port.
void check_mapping(Checks &c, const Target &t, const AddressMapping &m, const std::string &field) {
  if (m.region > 15)
    c("NCL_TARGET_REGION", field + ".region", "A region is 0 to 15");
  else if (m.region && !t.region_port)
    c("NCL_TARGET_REGION", field + ".region", "A nonzero region needs region_port: true");
  const auto limit = std::uint64_t{1} << c.d.address_width;
  const bool sized = t.address_width >= 2U && t.address_width <= c.d.address_width;
  const auto local = std::uint64_t{1} << (sized ? *t.address_width : c.d.address_width);
  if (m.base >= limit || m.size == 0 || m.size > limit - m.base) {
    c("NCL_ADDRESS_RANGE", field, "Mapping exceeds the address space or is empty");
    return;
  }
  if (m.local_address >= local || m.size > local - m.local_address)
    c("NCL_ENDPOINT_ADDRESS_WIDTH",
      t.log_registers ? field + (m.size > local ? ".size" : ".local_address") : field,
      "Every local byte address of the mapping must fit the target address port");
  const bool page = m.base % 4096 == 0 && m.size % 4096 == 0 && m.local_address % 4096 == 0;
  if (!page && (m.size < 4 || m.size > 4096 || !std::has_single_bit(m.size) ||
                m.base % m.size != 0 || m.local_address % m.size != 0))
    c("NCL_ADDRESS_RANGE", field,
      "A mapping is whole 4 KiB pages, or a power-of-two sub-page of at least four bytes whose "
      "base and local address are aligned to its size");
  // A wide word decodes as one beat, and an AXI4 packet never crosses a mapping edge: the
  // mapping holds one word.
  else if ((detail::ahb_protocol(t.protocol) || t.protocol == Protocol::Axi4Lite ||
            axi4_port(t.protocol)) &&
           m.size < t.data_width.value_or(c.network_bits) / 8)
    c("NCL_ADDRESS_RANGE", field,
      "An AHB, AXI4-Lite, AXI4, AXI5 or ACE5-Lite target mapping must hold at least one target "
      "data word");
  else if (t.protocol == Protocol::Wishbone && m.size < t.data_width.value_or(32) / 8)
    c("NCL_ADDRESS_RANGE", field, "A Wishbone target mapping must hold at least one data word");
}
// The local address width, name, domain and mappings of a target.
void check_target_place(Checks &c, const Target &t, const std::string &field,
                        std::set<std::string> &names) {
  if (t.address_width && (*t.address_width < 2 || *t.address_width > c.d.address_width))
    c("NCL_ENDPOINT_ADDRESS_WIDTH", field + ".address_width",
      "Target address width must be between two and the global address width");
  if (!names.insert(t.name).second)
    c("NCL_NAME_COLLISION", field + ".name", "Duplicate target name");
  if (c.clocked)
    c.name(t.clock_domain, field + ".clock_domain");
  if (c.clocked ? !c.domains.contains(t.clock_domain)
                : t.clock_domain != c.d.targets.front().clock_domain)
    c("NCL_DOMAIN_REFERENCE", field + ".clock_domain", "Unknown clock domain");
  const bool in_stripe = std::ranges::any_of(c.d.address_stripes, [&](const AddressStripe &s) {
    return std::ranges::any_of(s.members,
                               [&](const StripeMember &m) { return m.target == t.name; });
  });
  if (t.mappings.empty() && !in_stripe)
    c("NCL_ADDRESS_RANGE", field + ".mappings", "A target needs at least one mapping");
  else
    for (std::size_t m = 0; m < t.mappings.size(); ++m)
      check_mapping(c, t, t.mappings[m], field + ".mappings[" + std::to_string(m) + "]");
}
// The shapes a read interleave size was verified on (Target read interleaving options).
bool interleave_size_target(const Target &t) {
  return t.len_width == 8U && t.access != Access::WriteOnly && t.flows == 1 && !t.exclusive &&
         t.atomic.value_or(AtomicAccess::None) == AtomicAccess::None && !t.timeout &&
         t.pipes == TargetPipes{} && !t.response_user_width && !t.data_user_width &&
         t.user.empty() && !t.read_side_effects.value_or(false) && t.mappings.size() == 1;
}
bool interleave_size_network(const Definition &d, const Target &t) {
  return !d.topology && !d.transport && d.address_stripes.empty() && d.clock_domains.size() == 1 &&
         d.initiators.size() <= 2 && d.targets.size() <= 2 &&
         std::ranges::all_of(d.targets, [&](const Target &other) {
           return other.protocol == t.protocol && other.data_width == t.data_width &&
                  other.max_outstanding == t.max_outstanding && other.access == t.access;
         });
}
bool interleave_size_source(const Definition &d, const Initiator &i, const Target &t,
                            unsigned width) {
  const auto &first = d.initiators.front();
  return connects(d, i.name, t.name) && i.protocol && axi4_port(i.protocol) &&
         (width == 32 || width == 64) && i.data_width == first.data_width && i.len_width == 8U &&
         i.max_outstanding == first.max_outstanding && !i.access && !i.narrow_bursts &&
         !i.id_table_entries && !i.default_target && !i.translation_target && !i.user_width &&
         !i.response_user_width && !i.data_user_width && i.qos == InitiatorQos{} &&
         i.route_classes.empty() && i.pipes == InitiatorPipes{};
}
void check_read_interleave(Checks &c, const Target &t, const std::string &field) {
  if (!t.read_interleaving_disabled && !t.read_block_words)
    return;
  const auto &d = c.d;
  const auto option = t.read_block_words ? ".read_block_words" : ".read_interleaving_disabled";
  const auto reject = [&](const std::string &message) {
    c("NCL_TARGET_READ_INTERLEAVE", field + option, message);
  };
  if (!axi4_port(t.protocol))
    return reject(
        "Only AXI4, AXI5 and ACE5-Lite targets set read_interleaving_disabled or read_block_words");
  const auto word = t.data_width.value_or(c.network_bits) / 8;
  if (word != 4 && word != 8)
    return reject("A read interleaving option needs a 32- or 64-bit target");
  const auto words = t.read_block_words.value_or(1);
  if (!std::has_single_bit(words) || words > 32 / word)
    return reject("read_block_words is 1, 2, 4 or 8 and at most 32 bytes of target words");
  const bool disabled = t.read_interleaving_disabled.value_or(false);
  if (disabled && words > 1)
    return reject("A target with read_interleaving_disabled takes no read_block_words above 1");
  const auto bytes = disabled ? 0 : words * word;
  if (!interleave_size_target(t))
    return reject("Read interleaving options need a target that reads, with len_width 8, one flow "
                  "and one mapping, and no exclusive "
                  "access, timeout, pipes, user fields or read side effects");
  if (!interleave_size_network(d, t))
    return reject("Read interleaving options need the automatic exchange with one "
                  "clock domain, at most two sources and two targets of one protocol, width, "
                  "access and burst count, and no transport options");
  for (const auto &i : d.initiators) {
    const auto width = source_engine_width(i, c.source_bits);
    if (!interleave_size_source(d, i, t, width))
      return reject("Read interleaving options need every source to reach the target and use "
                    "AXI4, AXI5 or ACE5-Lite, with matching data widths of 32 or 64 bits, "
                    "len_width 8, matching capacities and no extra source options: " +
                    i.name);
    if (bytes > word && width / 8 > bytes)
      return reject("A block above one word needs sources with words no wider: " + i.name);
  }
  if (!disabled && t.access == Access::ReadOnly && t.id_width.value_or(4) == 0)
    reject("A read-only target with one flow and no ID has nothing to interleave; "
           "set read_interleaving_disabled: true");
}
void check_target_id_policy(Checks &c, const Target &t, const std::string &field) {
  if (t.id_policy == TargetIdPolicy::Automatic)
    return;
  const auto reject = [&](const char *message) {
    c("NCL_TARGET_ID_POLICY", field + ".id_policy", message);
  };
  if (!full_axi(t.protocol))
    return reject("An ID policy needs a full AXI target");
  if (t.id_policy == TargetIdPolicy::Folded &&
      std::ranges::any_of(c.d.initiators,
                          [&](const Initiator &i) { return i.translation_target == t.name; }))
    return reject("A translation target cannot use id_policy: folded");
  if (t.id_policy == TargetIdPolicy::Folded && detail::axi5_port(t.protocol) && t.axi5 &&
      t.axi5->mte >= Axi5Tagging::Basic && t.axi5->mte <= Axi5Tagging::Standard)
    return reject("A tag-capable target cannot use id_policy: folded");
  if (t.id_policy == TargetIdPolicy::Folded && detail::axi5_port(t.protocol) && t.axi5 &&
      detail::axi5_forbids_folded_id(*t.axi5))
    return reject("A target with ACE5-Lite persistent, unique or separate ID opcodes cannot use "
                  "id_policy: folded");
  if (t.id_policy == TargetIdPolicy::Fields)
    return;
  if (t.id_policy == TargetIdPolicy::Folded) {
    if (t.atomic == AtomicAccess::Target)
      reject("A native atomic target does not support folded target IDs");
    return;
  }
  if (t.id_policy != TargetIdPolicy::Pooled)
    return reject("Unknown target ID policy");
  if (t.atomic == AtomicAccess::Target)
    return reject("A native atomic target does not support pooled target IDs");
  if (!axi4_port(t.protocol) || t.flows != 1 || t.timeout ||
      t.exclusive.value_or(ExclusiveAccess::None) != ExclusiveAccess::None)
    return reject("Pooled IDs need an AXI4, AXI5 or ACE5-Lite target with one flow and without "
                  "a timeout or exclusive access");
  if (!t.id_width.value_or(0) || t.max_outstanding.value_or(1) < 2)
    reject("Pooled IDs need an explicit nonzero id_width and max_outstanding of at least two");
}
// The flows of a target: 1..32, several only at an APB, AHB or AXI4-Lite target (one target
// interface each) or a full AXI target with an ID port (the flow number in AxID), every
// mapping naming a flow and every flow reached by a mapping.
void check_target_paths(Checks &c, const Target &t, const std::string &field) {
  if (t.flows < 1 || t.flows > 32) {
    c("NCL_TARGET_PATH", field + ".flows", "A target has 1 to 32 flows");
    return;
  }
  const auto protocol = t.protocol.value_or(Protocol::Axi4);
  if (t.flows > 1 && full_axi(protocol) && !t.id_width.value_or(4)) {
    c("NCL_TARGET_PATH", field + ".flows",
      "Several flows need an ID port at a full AXI target (the flow in AxID); other targets have "
      "an interface per flow");
    return;
  }
  std::vector<bool> reached(t.flows);
  for (std::size_t m = 0; m < t.mappings.size(); ++m)
    if (t.mappings[m].flow >= t.flows)
      c("NCL_TARGET_PATH", field + ".mappings[" + std::to_string(m) + "].flow",
        t.name + " has flows 0 to " + std::to_string(t.flows - 1));
    else
      reached[t.mappings[m].flow] = true;
  for (const auto &s : c.d.address_stripes)
    for (const auto &member : s.members)
      if (member.target == t.name && member.flow < t.flows)
        reached[member.flow] = true;
  if (const auto lost = std::ranges::find(reached, false); lost != reached.end())
    c("NCL_TARGET_PATH", field + ".flows",
      "Flow " + std::to_string(lost - reached.begin()) + " of " + t.name + " has no mapping");
}
// Striped address regions: power-of-two member count (2..256) and stripe size (up to 2^30, at
// least each reaching pair's alignment word), aligned base and size within address_width and
// reaching initiators, uniform supported member targets and reaching initiators (AXI4, AXI3 or
// AXI4-Lite), all-or-none route-class connectivity, no global overlap with mappings or regions,
// and optional cache-line and no-alias verification.
void check_address_stripes(Checks &c) {
  const auto &d = c.d;
  if (d.address_stripes.empty())
    return;
  constexpr std::uint64_t max_stripe_bytes = std::uint64_t{1} << 30;
  const auto limit = std::uint64_t{1} << d.address_width;
  const auto stripe_protocol = [](std::optional<Protocol> p) {
    const auto proto = p.value_or(Protocol::Axi4);
    return proto == Protocol::Axi4 || proto == Protocol::Axi3 || proto == Protocol::Axi4Lite;
  };
  const auto find_target = [&](const std::string &name) -> const Target * {
    const auto it = std::ranges::find(d.targets, name, &Target::name);
    return it == d.targets.end() ? nullptr : &*it;
  };
  const auto conn_field_for = [&](const std::string &init_name, unsigned flow,
                                  const AddressStripe &s) {
    std::string field = "connectivity." + init_name;
    if (!d.connectivity || d.connectivity->all)
      return field;
    unsigned pos = 0;
    for (const auto &pair : d.connectivity->pairs) {
      if (pair.source != init_name)
        continue;
      const bool flow_match = !pair.source_path || *pair.source_path == flow;
      const bool member_match = std::ranges::any_of(s.members, [&](const StripeMember &m) {
        return m.target == pair.target && (!pair.target_path || *pair.target_path == m.flow);
      });
      if (flow_match && member_match)
        return "connectivity." + init_name + "[" + std::to_string(pos) + "]";
      ++pos;
    }
    return field;
  };
  std::set<std::string> region_names;
  for (std::size_t i = 0; i < d.address_stripes.size(); ++i) {
    const auto &s = d.address_stripes[i];
    const auto field = "address_stripes[" + std::to_string(i) + "]";
    c.name(s.name, field + ".name");
    if (!region_names.insert(s.name).second)
      c("NCL_NAME_COLLISION", field + ".name", "Duplicate address stripe region name");
    const std::size_t n = s.members.size();
    const bool n_ok = n >= 2 && n <= 256 && std::has_single_bit(n);
    if (!n_ok)
      c("NCL_STRIPE_SHAPE", field + ".members",
        "A striped region requires a power-of-two member count from 2 to 256");
    const bool g_ok = s.stripe_bytes > 0 && std::has_single_bit(s.stripe_bytes) &&
                      s.stripe_bytes <= max_stripe_bytes;
    if (!g_ok)
      c("NCL_STRIPE_SHAPE", field + ".stripe_bytes",
        "stripe_bytes must be a power of two from 1 to 2^30");
    bool members_ok = true;
    std::set<std::pair<std::string, unsigned>> seen_members;
    const Target *first_target = nullptr;
    for (std::size_t j = 0; j < s.members.size(); ++j) {
      const auto &m = s.members[j];
      const auto mp = field + ".members[" + std::to_string(j) + "]";
      const Target *t = find_target(m.target);
      if (!t || t->log_registers) {
        c("NCL_STRIPE_SHAPE", mp + ".target", "Unknown or register-window target " + m.target);
        members_ok = false;
        continue;
      }
      if (m.flow >= std::max(1U, t->flows)) {
        c("NCL_STRIPE_SHAPE", mp + ".flow",
          t->name + " has flows 0 to " + std::to_string(std::max(1U, t->flows) - 1));
        members_ok = false;
      }
      if (!seen_members.emplace(m.target, m.flow).second) {
        c("NCL_STRIPE_SHAPE", mp,
          "Target " + m.target + " flow " + std::to_string(m.flow) + " is repeated in region " +
              s.name);
        members_ok = false;
      }
      if (t->protocol == Protocol::Axi5 || t->protocol == Protocol::Ace5Lite) {
        c("NCL_STRIPE_SHAPE", mp + ".target",
          "AXI5 and ACE5-Lite targets are not supported as stripe region members");
        members_ok = false;
      } else if (!stripe_protocol(t->protocol)) {
        c("NCL_STRIPE_SHAPE", mp + ".target",
          "Stripe region members must use axi4, axi3 or axi4_lite");
        members_ok = false;
      } else if (!first_target) {
        first_target = t;
      } else {
        if (t->protocol.value_or(Protocol::Axi4) !=
            first_target->protocol.value_or(Protocol::Axi4)) {
          c("NCL_STRIPE_SHAPE", mp + ".target",
            "All members of a striped region must use the same protocol");
          members_ok = false;
        }
        if (t->data_width.value_or(c.network_bits) !=
            first_target->data_width.value_or(c.network_bits)) {
          c("NCL_STRIPE_SHAPE", mp + ".target",
            "All members of a striped region must have the same data width");
          members_ok = false;
        }
        if (t->access.value_or(Access::ReadWrite) !=
            first_target->access.value_or(Access::ReadWrite)) {
          c("NCL_STRIPE_SHAPE", mp + ".target",
            "All members of a striped region must have the same access direction");
          members_ok = false;
        }
        if (t->exclusive.value_or(ExclusiveAccess::None) !=
            first_target->exclusive.value_or(ExclusiveAccess::None)) {
          c("NCL_STRIPE_SHAPE", mp + ".target",
            "All members of a striped region must use the same exclusive mode");
          members_ok = false;
        }
        if (t->read_side_effects.value_or(false) !=
            first_target->read_side_effects.value_or(false)) {
          c("NCL_STRIPE_SHAPE", mp + ".target",
            "All members of a striped region must agree on read_side_effects");
          members_ok = false;
        }
      }
    }
    bool span_ok = false;
    if (n_ok && g_ok) {
      const std::uint64_t stride = s.stripe_bytes * n;
      const bool base_ok = s.base % stride == 0 && s.base < limit;
      if (!base_ok)
        c("NCL_STRIPE_SHAPE", field + ".base",
          "Region base must be aligned to stripe_bytes * members and fit address_width");
      const bool size_ok =
          s.size > 0 && s.size % stride == 0 && (!base_ok || s.size <= limit - s.base);
      if (!size_ok)
        c("NCL_STRIPE_SHAPE", field + ".size",
          "Region size must be a positive multiple of stripe_bytes * members within address_width");
      span_ok = base_ok && size_ok;
      const std::uint64_t member_size = size_ok ? s.size / n : 0;
      for (std::size_t j = 0; j < s.members.size(); ++j) {
        const auto &m = s.members[j];
        const auto mp = field + ".members[" + std::to_string(j) + "].local_address";
        const Target *t = find_target(m.target);
        if (!t)
          continue;
        if (m.local_address % s.stripe_bytes != 0) {
          c("NCL_STRIPE_SHAPE", mp, "Member local_address must be aligned to stripe_bytes");
          continue;
        }
        const unsigned tbits = t->address_width.value_or(d.address_width);
        if (size_ok && tbits >= 2 && tbits <= d.address_width) {
          const auto tlimit = std::uint64_t{1} << tbits;
          if (m.local_address >= tlimit || member_size > tlimit - m.local_address)
            c("NCL_STRIPE_SHAPE", mp,
              "Member local interval exceeds target " + t->name + " address_width");
        }
      }
    }
    if (members_ok && !s.members.empty()) {
      bool any_reaches = false;
      std::uint64_t required_align =
          first_target ? first_target->data_width.value_or(c.network_bits) / 8 : 0;
      for (std::size_t si = 0; si < d.initiators.size(); ++si) {
        const auto &init = d.initiators[si];
        const unsigned classes =
            std::max<unsigned>(1U, static_cast<unsigned>(init.route_classes.size()));
        bool init_reaches = false;
        for (unsigned f = 0; f < classes; ++f) {
          const auto count =
              static_cast<std::size_t>(std::ranges::count_if(s.members, [&](const StripeMember &m) {
                return connects(d, init.name, f, m.target, m.flow);
              }));
          if (count > 0 && count < s.members.size())
            c("NCL_STRIPE_CONNECTIVITY", conn_field_for(init.name, f, s),
              "Route class " + std::to_string(f) + " of initiator " + init.name +
                  " reaches some members of striped region " + s.name + " but not all");
          else if (count == s.members.size()) {
            init_reaches = true;
            any_reaches = true;
          }
        }
        if (!init_reaches)
          continue;
        if (!stripe_protocol(init.protocol))
          c("NCL_STRIPE_SHAPE", "initiators[" + std::to_string(si) + "].protocol",
            "Initiators reaching striped regions must use axi4, axi3 or axi4_lite");
        required_align =
            std::max<std::uint64_t>(required_align, source_engine_width(init, c.source_bits) / 8);
        const unsigned ibits = init.address_width.value_or(d.address_width);
        if (span_ok && ibits >= 1 && ibits <= d.address_width) {
          const auto ilimit = std::uint64_t{1} << ibits;
          if (s.base >= ilimit || s.size > ilimit - s.base)
            c("NCL_STRIPE_SHAPE", s.base >= ilimit ? field + ".base" : field + ".size",
              "Striped region " + s.name + " exceeds the address limit of reaching initiator " +
                  init.name);
        }
      }
      if (!any_reaches)
        c("NCL_CONNECTIVITY_UNUSED_TARGET", field,
          "No initiator route class reaches striped region " + s.name);
      if (g_ok && required_align > 0 && s.stripe_bytes < required_align)
        c("NCL_STRIPE_SHAPE", field + ".stripe_bytes",
          "stripe_bytes (" + std::to_string(s.stripe_bytes) + ") is below the " +
              std::to_string(required_align) + "-byte alignment word");
    }
    if (span_ok) {
      bool mapping_overlap = false;
      for (const auto &t : d.targets)
        for (const auto &m : t.mappings)
          if (!mapping_overlap && m.size > 0 && m.base < limit && m.size <= limit - m.base &&
              s.base < m.base + m.size && m.base < s.base + s.size) {
            c("NCL_ADDRESS_OVERLAP", field,
              "Striped region " + s.name + " overlaps a mapping of target " + t.name);
            mapping_overlap = true;
          }
      for (std::size_t j = 0; j < i; ++j) {
        const auto &o = d.address_stripes[j];
        if (o.size > 0 && o.base < limit && o.size <= limit - o.base && s.base < o.base + o.size &&
            o.base < s.base + s.size) {
          c("NCL_ADDRESS_OVERLAP", field,
            "Striped region " + s.name + " overlaps striped region " + o.name);
          break;
        }
      }
    }
    if (s.line_bytes) {
      const auto line = *s.line_bytes;
      if (line == 0 || !std::has_single_bit(line) || (g_ok && s.stripe_bytes % line != 0) ||
          s.base % line != 0) {
        c("NCL_STRIPE_LINE", field + ".line_bytes",
          "line_bytes must be a power of two dividing stripe_bytes and region base");
      } else if (span_ok && members_ok) {
        const std::uint64_t member_size = s.size / n;
        bool aliased = false;
        for (const auto &m : s.members) {
          if (aliased)
            break;
          const Target *t = find_target(m.target);
          if (!t)
            continue;
          const unsigned tbits = t->address_width.value_or(d.address_width);
          if (tbits < 2 || tbits > d.address_width)
            continue;
          const auto tlimit = std::uint64_t{1} << tbits;
          if (m.local_address >= tlimit || member_size > tlimit - m.local_address)
            continue;
          const auto lo = m.local_address;
          const auto hi = lo + member_size;
          const auto local_overlaps = [&](std::uint64_t ob, std::uint64_t os) {
            return os > 0 && ob < tlimit && os <= tlimit - ob && lo < ob + os && ob < hi;
          };
          if (std::ranges::any_of(t->mappings, [&](const AddressMapping &om) {
                return om.flow == m.flow && local_overlaps(om.local_address, om.size);
              })) {
            c("NCL_STRIPE_LINE", field + ".line_bytes",
              "Member " + m.target +
                  " local interval aliases a mapping; line_bytes forbids aliases");
            aliased = true;
            break;
          }
          for (std::size_t k = 0; !aliased && k < d.address_stripes.size(); ++k) {
            if (k == i)
              continue;
            const auto &other = d.address_stripes[k];
            const std::size_t on = other.members.size();
            if (on < 2 || !std::has_single_bit(on) || other.size == 0 || other.size % on != 0)
              continue;
            const auto osize = other.size / on;
            if (std::ranges::any_of(other.members, [&](const StripeMember &om) {
                  return om.target == m.target && om.flow == m.flow &&
                         local_overlaps(om.local_address, osize);
                })) {
              c("NCL_STRIPE_LINE", field + ".line_bytes",
                "Member " + m.target + " local interval aliases striped region " + other.name +
                    "; line_bytes forbids aliases");
              aliased = true;
            }
          }
        }
      }
    }
  }
}
// Overlapping mappings: the smaller decodes, so blocks of one size never overlap, an initiator
// reaching a mapping reaches every smaller one inside it, and what the smaller ones leave of an
// AHB, AXI4-Lite or AXI4 mapping holds whole target words.
void check_targets(Checks &c) {
  std::set<std::string> names;
  for (std::size_t i = 0; i < c.d.targets.size(); ++i) {
    const auto &t = c.d.targets[i];
    const auto field = "targets[" + std::to_string(i) + "]";
    c.name(t.name, field + ".name");
    check_target_face(c, t, field);
    check_target_attributes(c, t, field);
    check_target_options(c, t, field);
    check_target_exclusive(c, t, field);
    check_target_atomic(c, t, field);
    check_target_place(c, t, field, names);
    check_target_paths(c, t, field);
    check_target_id_policy(c, t, field);
    check_read_interleave(c, t, field);
  }
  check_address_stripes(c);
  if (!c.errors.empty())
    return;
  const auto layout = layout_mappings(c.d);
  auto at = [](std::pair<unsigned, unsigned> m) {
    return "targets[" + std::to_string(m.first) + "].mappings[" + std::to_string(m.second) + "]";
  };
  for (const auto &[outer, inner, same] : layout.overlaps)
    if (same || std::ranges::any_of(c.d.initiators, [&](const Initiator &s) {
          return connects(c.d, s.name, c.d.targets[outer.first].name) &&
                 !connects(c.d, s.name, c.d.targets[inner.first].name);
        }))
      c("NCL_ADDRESS_OVERLAP", at(outer),
        same ? "Mappings overlap in an aligned block of the same size"
             : "An initiator reaching a mapping must reach every smaller mapping inside it");
  for (unsigned i = 0; i < c.d.targets.size(); ++i)
    for (unsigned m = 0; m < layout.mappings[i].size(); ++m)
      if (std::ranges::any_of(layout.mappings[i][m].first, [&](const AddressWindow &r) {
            const auto &t = c.d.targets[i];
            return !detail::protocol_caps(t.protocol.value_or(Protocol::Axi4)).apb &&
                   r.size < t.data_width.value_or(c.network_bits) / 8;
          }))
        c("NCL_ADDRESS_RANGE", at({i, m}),
          "Smaller mappings must leave whole target data words of an AHB, AXI4-Lite or full AXI "
          "target mapping");
  if (c.errors.empty()) {
    const auto flow_has_route = [&](unsigned ti, unsigned g) {
      const auto &t = c.d.targets[ti];
      for (unsigned m = 0; m < t.mappings.size(); ++m)
        if (t.mappings[m].flow == g && !layout.mappings[ti][m].first.empty())
          return true;
      return std::ranges::any_of(c.d.address_stripes, [&](const AddressStripe &stripe) {
        return std::ranges::any_of(stripe.members, [&](const StripeMember &sm) {
          return sm.target == t.name && sm.flow == g;
        });
      });
    };
    const bool observes_miss_address = std::ranges::any_of(
        c.d.error_logging.logs, [](const ErrorLog &log) { return !log.watch_parity; });
    for (std::size_t si = 0; si < c.d.initiators.size(); ++si) {
      const auto &s = c.d.initiators[si];
      const auto sflows = std::max<unsigned>(1, s.route_classes.size());
      const auto reaches_live = [&](unsigned ti) {
        const auto &t = c.d.targets[ti];
        for (unsigned g = 0; g < std::max(1U, t.flows); ++g)
          if (flow_has_route(ti, g))
            for (unsigned f = 0; f < sflows; ++f)
              if (connects(c.d, s.name, f, t.name, g))
                return true;
        return false;
      };
      if (s.default_target) {
        const auto it = std::ranges::find(c.d.targets, *s.default_target, &Target::name);
        if (it != c.d.targets.end()) {
          const auto ti = static_cast<unsigned>(it - c.d.targets.begin());
          if (!reaches_live(ti))
            c("NCL_CONNECTIVITY_REFERENCE", "initiators[" + std::to_string(si) + "].default_target",
              "Default target " + it->name + " has no unshadowed routing window reachable from " +
                  s.name);
        }
        continue;
      }
      const auto [capacity, _] = capacity_at(c.d, s, "initiators[" + std::to_string(si) + "]");
      const bool needs_miss_route = capacity != 1 || s.protocol == Protocol::TlUh ||
                                    s.qos.shaper.has_value() || observes_miss_address ||
                                    !c.d.address_selectors.empty();
      const auto reaches_any_live = [&]() {
        for (unsigned ti = 0; ti < c.d.targets.size(); ++ti)
          if (reaches_live(ti))
            return true;
        return false;
      };
      if (needs_miss_route && !reaches_any_live())
        c("NCL_CONNECTIVITY_REFERENCE", "connectivity",
          "Initiator " + s.name +
              " needs a target miss path but reaches no unshadowed routing window");
    }
  }
  // A source with several bursts in flight records each burst's destination routing window.
  std::size_t windows = 0;
  for (const auto &target : layout.mappings)
    for (const auto &[routes, _] : target)
      windows += routes.size();
  windows = std::accumulate(
      c.d.address_stripes.begin(), c.d.address_stripes.end(), windows,
      [](std::size_t sum, const AddressStripe &stripe) { return sum + stripe.members.size(); });
  for (std::set<std::string> fields; const auto &s : c.d.initiators)
    if (const auto [n, field] =
            capacity_at(c.d, s, "initiators[" + std::to_string(&s - c.d.initiators.data()) + "]");
        windows > detail::max_destinations && n > 1 && n <= 64 && !apb_initiator(s) &&
        fields.insert(field).second)
      c("NCL_AXI4_CAPACITY_COMBINATION", field,
        "A multi-burst source decodes at most 256 routing windows, not " + std::to_string(windows));
}
void check_data_user(Checks &c) {
  const auto k = c.d.transport.value_or(TransportOptions{}).data_user_bits_per_byte;
  if (k > 4)
    c("NCL_APB5_DATA_USER_WIDTH", "transport.data_user_bits_per_byte",
      "Data user bits per byte must be 0 to 4");
  const auto check = [&](const auto &endpoints, const std::string &kind) {
    for (std::size_t i = 0; i < endpoints.size(); ++i) {
      const auto &e = endpoints[i];
      if (!e.data_user_width)
        continue;
      const auto bytes = e.data_width.value_or(c.network_bits) / 8;
      if ((e.protocol != Protocol::Apb5 && e.protocol != Protocol::Ahb5 &&
           e.protocol != Protocol::Axi5) ||
          !bytes || !k || k > 4 || e.data_user_width != k * bytes)
        c(detail::axi5_port(e.protocol) || e.protocol == Protocol::Ahb5
              ? "NCL_DATA_USER_WIDTH"
              : "NCL_APB5_DATA_USER_WIDTH",
          kind + "[" + std::to_string(i) + "].data_user_width",
          "A nonzero data user width needs protocol apb5, ahb5 or axi5 and must equal data bytes "
          "times transport.data_user_bits_per_byte, with 1 to 4 bits per byte");
    }
  };
  check(c.d.initiators, "initiators");
  check(c.d.targets, "targets");
}
// The data side width limit applies to both forms of the AXI5 interface.
void check_axi5_data_width(Checks &c) {
  const auto check = [&](const auto &endpoints, const std::string &kind) {
    for (std::size_t i = 0; i < endpoints.size(); ++i) {
      const auto &e = endpoints[i];
      if (!detail::axi5_port(e.protocol))
        continue;
      const auto bits = e.data_width.value_or(c.network_bits);
      if (e.data_user_width || (e.axi5 && (e.axi5->poison || e.axi5->trace))) {
        if (bits != 32 && bits != 64 && bits != 128)
          c("NCL_AXI5_DATA_WIDTH", kind + "[" + std::to_string(i) + "].data_width",
            "An AXI5 or ACE5-Lite endpoint with data user, poison or trace ports is 32, 64 or 128 "
            "bits wide");
      }
      if (e.axi5 && e.axi5->mte >= Axi5Tagging::Basic && e.axi5->mte <= Axi5Tagging::Standard) {
        if (bits < 64)
          c("NCL_AXI5_TAGS", kind + "[" + std::to_string(i) + "].data_width",
            "An AXI5 or ACE5-Lite endpoint with memory tagging must be at least 64 bits wide");
        else if (bits > 256)
          c("NCL_AXI5_DATA_WIDTH", kind + "[" + std::to_string(i) + "].data_width",
            "An AXI5 or ACE5-Lite endpoint with memory tagging is 64, 128 or 256 bits wide");
      }
    }
  };
  check(c.d.initiators, "initiators");
  check(c.d.targets, "targets");
}
// The estimates and limits of link_timing: ranges, names and duplicates. Span positions
// and adapters are checked on the plan (capability.cpp).
void check_link_timing(Checks &c) {
  if (!c.d.link_timing)
    return;
  const auto &t = *c.d.link_timing;
  constexpr std::uint64_t most = 1000000000;
  const auto time = [&](const std::optional<std::uint64_t> &value, const std::string &field) {
    if (value && *value > most)
      c("NCL_LINK_TIMING", field, "A time is 0 to 1000000000 ps");
  };
  for (std::size_t i = 0; i < t.periods.size(); ++i) {
    const auto &p = t.periods[i];
    const auto at = "link_timing.periods[" + std::to_string(i) + "]";
    const auto domain = std::ranges::find(c.d.clock_domains, p.clock_domain, &ClockDomain::name);
    if (domain == c.d.clock_domains.end())
      c("NCL_LINK_TIMING", at + ".clock_domain", "No clock domain " + p.clock_domain);
    else if (domain->period_ps && *domain->period_ps != p.period_ps)
      c("NCL_LINK_TIMING", at + ".period_ps",
        "The period differs from clock_domains[" +
            std::to_string(domain - c.d.clock_domains.begin()) + "].period_ps");
    if (p.period_ps == 0 || p.period_ps > most)
      c("NCL_LINK_TIMING", at + ".period_ps", "A period is 1 to 1000000000 ps");
    for (std::size_t j = 0; j < i; ++j)
      if (t.periods[j].clock_domain == p.clock_domain)
        c("NCL_LINK_TIMING", at + ".clock_domain",
          "Clock domain " + p.clock_domain + " has a period twice");
  }
  time(t.stage.launch_ps, "link_timing.stage.launch_ps");
  time(t.stage.capture_ps, "link_timing.stage.capture_ps");
  time(t.stage.forward_pass_ps, "link_timing.stage.forward_pass_ps");
  time(t.stage.ready_pass_ps, "link_timing.stage.ready_pass_ps");
  for (std::size_t k = 0; k < t.links.size(); ++k) {
    const auto &l = t.links[k];
    const auto at = "link_timing.links[" + std::to_string(k) + "]";
    if (l.graph != LinkGraph::Request && l.graph != LinkGraph::Response) {
      c("NCL_LINK_TIMING", at + ".graph", "Expected request or response");
      continue;
    }
    const bool response = l.graph == LinkGraph::Response;
    const auto *graph =
        c.d.topology ? &(response ? c.d.topology->response : c.d.topology->request) : nullptr;
    if (!graph || std::ranges::none_of(graph->links, [&](const ExchangeLink &e) {
          return e.from == l.from && e.to == l.to;
        }))
      c("NCL_LINK_TIMING", at,
        "The " + std::string(response ? "response" : "request") + " graph has no link " + l.from +
            " -> " + l.to);
    for (std::size_t j = 0; j < k; ++j)
      if (t.links[j].graph == l.graph && t.links[j].from == l.from && t.links[j].to == l.to)
        c("NCL_LINK_TIMING", at, "Link " + l.from + " -> " + l.to + " has delays twice");
    for (std::size_t j = 0; j < l.spans.size(); ++j) {
      const auto &s = l.spans[j];
      const auto span = at + ".spans[" + std::to_string(j) + "]";
      if (s.side != LinkSide::Sender && s.side != LinkSide::Receiver)
        c("NCL_LINK_TIMING", span + ".side", "Expected sender or receiver");
      if (const auto w = s.word_bytes; w && !transport_word_valid(*w))
        c("NCL_LINK_TIMING", span + ".word_bytes",
          "A link position passes a word of 4, 8, 16, 32, 64 or 128 bytes");
      time(s.forward_ps, span + ".forward_ps");
      time(s.ready_ps, span + ".ready_ps");
      time(s.turn_ps, span + ".turn_ps");
    }
    if (l.crossing) {
      time(l.crossing->forward_ps, at + ".crossing.forward_ps");
      time(l.crossing->ready_ps, at + ".crossing.ready_ps");
    }
    for (const auto &[end, allowance] :
         {std::pair{"sender", &l.allowances.sender}, std::pair{"receiver", &l.allowances.receiver},
          std::pair{"through", &l.allowances.through}}) {
      const auto b = at + ".allowances." + end;
      time(allowance->forward_ps, b + ".forward_ps");
      time(allowance->ready_ps, b + ".ready_ps");
      time(allowance->return_ps, b + ".return_ps");
      if (allowance->return_ps && std::string(end) != "sender")
        c("NCL_LINK_TIMING", b + ".return_ps", "Only the sender end has a return allowance");
    }
  }
  for (std::size_t i = 0; i < t.latency_limits.size(); ++i) {
    const auto &l = t.latency_limits[i];
    const auto at = "link_timing.latency_limits[" + std::to_string(i) + "]";
    if (std::ranges::find(c.d.initiators, l.initiator, &Initiator::name) == c.d.initiators.end())
      c("NCL_LINK_TIMING", at + ".initiator", "No initiator " + l.initiator);
    if (std::ranges::find(c.d.targets, l.target, &Target::name) == c.d.targets.end())
      c("NCL_LINK_TIMING", at + ".target", "No target " + l.target);
    if (!l.request_cycles && !l.response_cycles)
      c("NCL_LINK_TIMING", at, "A latency limit sets request_cycles or response_cycles");
    for (const auto &[value, key] : {std::pair{l.request_cycles, ".request_cycles"},
                                     std::pair{l.response_cycles, ".response_cycles"}})
      if (value && *value > 4096)
        c("NCL_LINK_TIMING", at + key, "A latency limit is 0 to 4096 cycles");
    for (std::size_t j = 0; j < i; ++j)
      if (t.latency_limits[j].initiator == l.initiator && t.latency_limits[j].target == l.target)
        c("NCL_LINK_TIMING", at,
          "The pair " + l.initiator + ", " + l.target + " has a latency limit twice");
  }
}
// The endpoints an external component lists: each exists, is a port of the network and belongs
// to no other entry. Owners maps a role and name to the component that has it.
using Owners = std::map<std::pair<EndpointRole, std::string>, std::string>;
void check_component_endpoints(Checks &c, const ExternalComponent &x, const std::string &at,
                               Owners &owners) {
  const auto reject = [&](const std::string &field, std::string message) {
    c("NCL_EXTERNAL_COMPONENT", field, std::move(message));
  };
  for (const auto role : {EndpointRole::Initiator, EndpointRole::Target}) {
    const bool source = role == EndpointRole::Initiator;
    const auto &names = source ? x.initiators : x.targets;
    const std::string kind = source ? "initiator" : "target";
    for (std::size_t j = 0; j < names.size(); ++j) {
      const auto field = at + "." + kind + "s[" + std::to_string(j) + "]";
      const auto target = std::ranges::find(c.d.targets, names[j], &Target::name);
      if (source ? std::ranges::find(c.d.initiators, names[j], &Initiator::name) ==
                       c.d.initiators.end()
                 : target == c.d.targets.end())
        reject(field, "No " + kind + " " + names[j]);
      else if (!source && target->log_registers)
        reject(field, "Target " + names[j] + " is the register window of the network");
      else if (const auto [owner, added] = owners.try_emplace({role, names[j]}, x.name); !added)
        reject(field, "External component " + owner->second + " has the " + kind + " " + names[j] +
                          " already");
    }
  }
  if (x.initiators.size() + x.targets.size() < 2)
    reject(at, "An external component has two or more endpoints");
}
// The waits of an external component: each channel is an endpoint of the component, the two
// channels are of different endpoints, the awaited channel is one where the component sends
// (a wait for a delivery has no edge in the dependency graph), and no wait is stated twice.
// A buffer has the two supported rules and stands on an initiator's response.
void check_component_waits(Checks &c, const ExternalComponent &x, const std::string &at) {
  const auto reject = [&](const std::string &field, std::string message) {
    c("NCL_EXTERNAL_COMPONENT", field, std::move(message));
  };
  const auto known = [&](const EndpointChannel &channel, const std::string &field) {
    const bool source = channel.role == EndpointRole::Initiator;
    if ((!source && channel.role != EndpointRole::Target) ||
        (channel.direction != ChannelDirection::Request &&
         channel.direction != ChannelDirection::Response)) {
      reject(field, "Expected an initiator or a target, and request or response");
      return false;
    }
    const auto &names = source ? x.initiators : x.targets;
    if (std::ranges::find(names, channel.endpoint) != names.end())
      return true;
    reject(field, "External component " + x.name + " has no " +
                      (source ? "initiator " : "target ") + channel.endpoint);
    return false;
  };
  for (std::size_t k = 0; k < x.waits.size(); ++k) {
    const auto &wait = x.waits[k];
    const auto field = at + ".waits[" + std::to_string(k) + "]";
    const bool channel = known(wait.channel, field + ".channel");
    if (!known(wait.waits_for, field + ".waits_for") || !channel)
      continue;
    if (wait.channel.role == wait.waits_for.role &&
        wait.channel.endpoint == wait.waits_for.endpoint)
      reject(field, "A wait is between two endpoints: the waits inside one endpoint are those "
                    "of its protocol");
    else if ((wait.waits_for.role == EndpointRole::Initiator) !=
             (wait.waits_for.direction == ChannelDirection::Request))
      reject(field + ".waits_for",
             "A wait is for an initiator's request or a target's response, which the network "
             "takes from the component; a wait for a delivery is not supported");
    if (wait.buffer && (wait.buffer->admission != BufferAdmission::ReserveBeforeRequest ||
                        wait.buffer->release != BufferRelease::AfterAwaitedTransfer))
      reject(field + ".buffer", "Expected reserve_before_request and after_awaited_transfer");
    else if (wait.buffer && (wait.channel.role != EndpointRole::Initiator ||
                             wait.channel.direction != ChannelDirection::Response))
      reject(field + ".buffer",
             "A buffer takes the wait off an initiator's response only: the component causes "
             "each response there and can reserve room for it");
    if (std::any_of(x.waits.begin(), x.waits.begin() + static_cast<std::ptrdiff_t>(k),
                    [&](const ComponentWait &w) {
                      return w.channel == wait.channel && w.waits_for == wait.waits_for;
                    }))
      reject(field, "The wait is declared twice");
  }
}
void check_external_components(Checks &c) {
  std::set<std::string> names;
  Owners owners;
  for (std::size_t i = 0; i < c.d.external_components.size(); ++i) {
    const auto &x = c.d.external_components[i];
    const auto at = "external_components[" + std::to_string(i) + "]";
    c.name(x.name, at + ".name");
    if (!names.insert(x.name).second)
      c("NCL_NAME_COLLISION", at + ".name", "Duplicate external component name");
    check_component_endpoints(c, x, at, owners);
    check_component_waits(c, x, at);
  }
}
bool axi_user_protocol(std::optional<Protocol> p) { return full_axi(p) || p == Protocol::Axi4Lite; }
// The request and response user port widths of an initiator: AXI 1..256, APB5 PAUSER 0..128 and
// PBUSER 0..16, and the same widths for AHB5 HAUSER and HBUSER.
void check_source_user_widths(Checks &c, const Initiator &s, const std::string &field) {
  for (const auto &[width, key] : {std::pair{s.user_width, ".user_width"},
                                   std::pair{s.response_user_width, ".response_user_width"}})
    if (width && s.protocol == Protocol::Apb5) {
      const auto limit = key == std::string(".user_width") ? 128U : 16U;
      if (*width > limit)
        c("NCL_APB5_USER_WIDTH", field + key,
          "APB5 request user width is 0 to 128 and response user width is 0 to 16");
    } else if (width && s.protocol == Protocol::Ahb5) {
      if (*width > (key == std::string(".user_width") ? 128U : 16U))
        c("NCL_AHB5_USER_WIDTH", field + key,
          "AHB5 HAUSER width is 0 to 128 and HBUSER width is 0 to 16");
    } else if (width && !axi_user_protocol(s.protocol))
      c("NCL_USER_FLAGS", field + key,
        "Only AXI5, ACE5-Lite, AXI4, AXI3, AXI4-Lite, APB5 and AHB5 initiators have user ports");
    else if (width && (*width == 0 || *width > 256))
      c("NCL_USER_FLAGS", field + key,
        "AXI5, ACE5-Lite, AXI4, AXI3 and AXI4-Lite initiator user widths are 1 to 256 bits");
}
// The user port and response user port of a target and the flags its user bits name.
void check_target_user(Checks &c, const Target &t, const std::string &at,
                       const std::vector<std::string> &flags) {
  const auto field = at + ".user";
  const bool ahb5 = t.protocol == Protocol::Ahb5;
  const bool apb5 = t.protocol == Protocol::Apb5 || ahb5;
  const bool ports = axi_user_protocol(t.protocol);
  if (ahb5 && (t.user.size() > 128 || t.response_user_width.value_or(0) > 16))
    c("NCL_AHB5_USER_WIDTH", at, "AHB5 HAUSER width is 0 to 128 and HBUSER width is 0 to 16");
  else if (apb5 && (t.user.size() > 128 || t.response_user_width.value_or(0) > 16))
    c("NCL_APB5_USER_WIDTH", at,
      "APB5 request user width is 0 to 128 and response user width is 0 to 16");
  const std::string no_port =
      "Only AXI5, ACE5-Lite, AXI4, AXI3, AXI4-Lite, APB5 and AHB5 targets have user ports";
  if (!apb5 && !ports && !t.user.empty())
    c("NCL_USER_FLAGS", field, no_port);
  else if (ports && t.user.size() > 256)
    c("NCL_USER_FLAGS", field, "An AXI target AxUSER port has 1 to 256 bits");
  if (const auto width = t.response_user_width; !apb5 && !ports && width)
    c("NCL_USER_FLAGS", at + ".response_user_width", no_port);
  else if (ports && width && (*width == 0 || *width > 256))
    c("NCL_USER_FLAGS", at + ".response_user_width",
      "AXI target BUSER and RUSER ports have 1 to 256 bits");
  for (std::size_t b = 0; b < t.user.size(); ++b)
    if (const auto &bit = t.user[b];
        !bit.flag.empty() && (bit.value || std::ranges::find(flags, bit.flag) == flags.end()))
      c("NCL_USER_FLAGS", field + "[" + std::to_string(b) + "]",
        "Expected 0, 1 or a user flag of transport.user_flags");
}
// Network user flags: distinct names, a driver of every flag at every source (an AxUSER, PAUSER or
// HAUSER bit of a source with a user port, an attribute flag or a constant) and the user bits of
// AXI5, ACE5-Lite, AXI4, AXI3, AXI4-Lite, APB5 and AHB5 targets that name declared flags.
void check_user_flags(Checks &c) {
  check_data_user(c);
  check_axi5_data_width(c);
  const auto &flags = c.d.transport.value_or(TransportOptions{}).user_flags;
  if (c.d.transport && c.d.transport->response_user_bits > 256)
    c("NCL_USER_FLAGS", "transport.response_user_bits",
      "A response packet carries at most 256 user bits");
  if (flags.size() > 256)
    c("NCL_USER_FLAGS", "transport.user_flags", "A network carries at most 256 user flags");
  for (std::size_t i = 0; i < flags.size(); ++i) {
    if (!detail::valid_name(flags[i]))
      c("NCL_NAME_INVALID", "transport.user_flags[" + std::to_string(i) + "]",
        "Expected a nonreserved identifier of 1 to 128 characters");
    if (std::ranges::count(flags, flags[i]) > 1)
      c("NCL_USER_FLAGS", "transport.user_flags[" + std::to_string(i) + "]",
        "Duplicate user flag name");
  }
  for (std::size_t i = 0; i < c.d.initiators.size(); ++i) {
    const auto &s = c.d.initiators[i];
    const auto field = "initiators[" + std::to_string(i) + "]";
    check_source_user_widths(c, s, field);
    for (const auto &[name, bit] : s.user_flags)
      if (std::ranges::find(flags, name) == flags.end())
        c("NCL_USER_FLAGS", field + ".user_flags." + name,
          "Not a user flag of transport.user_flags");
      else if (bit.source > AttributeSource::User ||
               (bit.source == AttributeSource::User && bit.index >= s.user_width.value_or(0)))
        c("NCL_USER_FLAGS", field + ".user_flags." + name,
          s.protocol == Protocol::Apb5
              ? "Expected a constant, an attribute flag or a bit of this initiator's PAUSER port"
          : s.protocol == Protocol::Ahb5
              ? "Expected a constant, an attribute flag or a bit of this initiator's HAUSER port"
              : "Expected a constant, an attribute flag or a bit of this initiator's AxUSER port");
    for (const auto &name : flags)
      if (!s.user_flags.contains(name))
        c("NCL_USER_FLAGS", field + ".user_flags",
          "Every initiator drives every user flag; " + name + " has no driver");
  }
  for (std::size_t i = 0; i < c.d.targets.size(); ++i)
    check_target_user(c, c.d.targets[i], "targets[" + std::to_string(i) + "]", flags);
}
void check_endpoint_gating(Checks &c) {
  const auto check = [&](const auto &endpoints, const std::string &kind) {
    for (std::size_t i = 0; i < endpoints.size(); ++i) {
      const auto &e = endpoints[i];
      if (!e.clock_gating)
        continue;
      const auto domain = std::ranges::find(c.d.clock_domains, e.clock_domain, &ClockDomain::name);
      const auto path = kind + "[" + std::to_string(i) + "].clock_gating";
      if (!c.d.clock_gating || (domain != c.d.clock_domains.end() && !domain->gated))
        c("NCL_ENDPOINT_CLOCK_GATING", path,
          "An endpoint clock_gating object requires clock gating and a gated domain");
      const auto &gates = *e.clock_gating;
      if (gates.single_gate && !(gates.protocol && gates.transport))
        c("NCL_ENDPOINT_CLOCK_GATING", path + ".single_gate",
          "single_gate requires protocol and transport");
    }
  };
  check(c.d.initiators, "initiators");
  check(c.d.targets, "targets");
}
// Separate read and write paths: the endpoint protocols and options that keep them apart. A
// scheduling level, shaper or marker would need a shared level or byte count across both
// paths. TileLink and Wishbone endpoints, error logs and the endpoint pipes at the transport side
// (an issue, arrival, dispatch or response pipe) have no form for two paths.
void check_read_write(Checks &c) {
  const auto &d = c.d;
  if (detail::path_mode(d) == detail::PathMode::Shared)
    return;
  const auto reject = [&](const std::string &field, const std::string &what) {
    c("NCL_READ_WRITE_PATHS", field, what + " does not support separate read and write paths");
  };
  const auto unsupported = [](std::optional<Protocol> protocol) {
    return protocol == Protocol::TlUl || protocol == Protocol::TlUh ||
           protocol == Protocol::Wishbone;
  };
  for (std::size_t i = 0; i < d.initiators.size(); ++i) {
    const auto &s = d.initiators[i];
    const auto at = "initiators[" + std::to_string(i) + "]";
    if (unsupported(s.protocol))
      reject(at + ".protocol", "A TileLink or Wishbone initiator");
    if (s.qos != InitiatorQos{})
      reject(at + ".qos", "Scheduling, a shaper or a marker");
    if (s.pipes.issue)
      reject(at + ".pipes.issue", "An issue pipe");
    if (detail::axi5_port(s.protocol) && s.axi5 && s.axi5->atomic.value_or(false) &&
        std::ranges::any_of(d.targets, [&](const Target &t) {
          return t.atomic.value_or(AtomicAccess::None) != AtomicAccess::None &&
                 connects(d, s.name, t.name);
        }))
      reject(at + ".axi5.atomic", "Atomic transactions");
  }
  for (std::size_t i = 0; i < d.targets.size(); ++i) {
    const auto &t = d.targets[i];
    const auto at = "targets[" + std::to_string(i) + "]";
    if (unsupported(t.protocol))
      reject(at + ".protocol", "A TileLink or Wishbone target");
    if (t.log_registers)
      reject("error_logging.registers", "An error log register window");
    if (t.pipes.arrival.slice != PipeSlice::None)
      reject(at + ".pipes.arrival", "An arrival pipe");
    if (t.pipes.dispatch)
      reject(at + ".pipes.dispatch", "A dispatch pipe");
    if (t.pipes.response.slice != PipeSlice::None)
      reject(at + ".pipes.response", "A response pipe");
  }
  if (!d.error_logging.logs.empty())
    reject("error_logging.logs", "An error log");
}
using PlanData = std::shared_ptr<const detail::NetworkPlan>;
// The definition checks, then the network plan with its capability rules. Diagnostics carry
// configuration paths; make_plan locates them.
Result<PlanData> plan_definition(const Definition &d, const ValidationOptions &limits) {
  if (d.schema_version >= 1 && d.schema_version <= 9)
    return Result<PlanData>::failure(detail::error("NCL_SCHEMA_REMOVED", "schema_version",
                                                   "Only schema version 10 is supported"));
  if (d.schema_version != 10)
    return Result<PlanData>::failure(detail::error("NCL_SCHEMA_VERSION", "schema_version",
                                                   "Only schema version 10 is supported"));
  Checks c(d);
  std::ranges::move(detail::check_tilelink(d), std::back_inserter(c.errors));
  if (!c.errors.empty())
    return Result<PlanData>::failure(std::move(c.errors));
  check_endpoint_shape(d, c);
  check_connectivity(d, c);
  if (!c.errors.empty())
    return Result<PlanData>::failure(std::move(c.errors));
  // The network data width and the source width default, both derived from the endpoints (or
  // transport.data_width).
  c.network_bits = network_data_width(d);
  c.source_bits = source_data_width(d, c.network_bits);
  c.clocked = detail::clocked_graph(d);
  if (auto fatal = check_network(c))
    return Result<PlanData>::failure(std::move(*fatal));
  if (!c.errors.empty())
    return Result<PlanData>::failure(std::move(c.errors));
  check_domains(c);
  check_link_parity(c);
  check_endpoint_gating(c);
  check_initiators(c);
  check_modes(c);
  check_targets(c);
  check_axi5_pairs(c);
  check_atomic_combinations(c);
  check_user_flags(c);
  check_link_timing(c);
  check_external_components(c);
  check_read_write(c);
  if (c.errors.empty())
    check_connected_mappings(d, c);
  // Explicit routes name connected pairs before their paths are planned.
  if (c.errors.empty() && d.topology)
    check_route_rows(d, c);
  if (c.errors.empty()) {
    check_graphs(d, limits, c);
    std::ranges::move(detail::check_capabilities(d, nullptr), std::back_inserter(c.errors));
  }
  if (!c.errors.empty())
    return Result<PlanData>::failure(std::move(c.errors));
  auto built = detail::build_network_plan(d, {}, limits);
  if (!built)
    return Result<PlanData>::failure(built.diagnostics());
  return Result<PlanData>::success(
      std::make_shared<const detail::NetworkPlan>(std::move(built.value())));
}
} // namespace
Result<Plan> make_plan(const Definition &input, const SourceMap *sources,
                       const ValidationOptions &validation) {
  if (validation.cycle_limit < 1 || validation.cycle_limit > 1024)
    return Result<Plan>::failure(detail::error("NCL_VALIDATION_OPTION", "validation.cycle_limit",
                                               "The cycle limit must be 1 to 1024"));
  auto planned = plan_definition(input, validation);
  if (planned)
    return Result<Plan>::success(Plan(std::move(planned.value()), input));
  auto diagnostics = planned.diagnostics();
  // A derived network width can cause a width error.
  // Name the field for errors that a different network width can resolve. Include a dedicated
  // target profile error only when the derived width is not the 32 bits it needs.
  static const std::set<std::string> width_codes = {
      "NCL_UNSUPPORTED_WIDTH", "NCL_ENDPOINT_DATA_WIDTH", "NCL_UNSUPPORTED_PROTOCOL"};
  static const std::set<std::string> profile_codes = {
      "NCL_AHB_OUTLET_PROFILE", "NCL_APB_BURST_OUTLET_PROFILE", "NCL_AXI_LITE_OUTLET_PROFILE"};
  const auto derived = network_data_width(input);
  // An APB2 initiator, an APB initiator outside 8/16/32 bits and an AXI4-Lite initiator wider than
  // 64 bits stay invalid at every network width.
  std::set<std::string> fixed;
  for (std::size_t i = 0; i < input.initiators.size(); ++i) {
    const auto &initiator = input.initiators[i];
    const auto at = "initiators[" + std::to_string(i) + "].";
    if (initiator.protocol == Protocol::Apb2)
      fixed.insert(at + "protocol");
    if (apb_initiator(initiator) && initiator.data_width.value_or(32) != 8 &&
        initiator.data_width.value_or(32) != 16 && initiator.data_width.value_or(32) != 32)
      fixed.insert(at + "data_width");
    if (initiator.protocol == Protocol::Axi4Lite && initiator.data_width.value_or(0) > 64)
      fixed.insert(at + "protocol");
  }
  if (input.schema_version == 10 && !(input.transport && input.transport->data_width) &&
      (derived == 32 || derived == 64) &&
      std::ranges::any_of(diagnostics, [&](const Diagnostic &d) {
        return !fixed.contains(d.field) &&
               (width_codes.contains(d.code) || (derived != 32 && profile_codes.contains(d.code)));
      }))
    diagnostics.push_back(detail::error("NCL_NETWORK_DATA_WIDTH", "transport.data_width",
                                        "The network data width defaulted to " +
                                            std::to_string(derived) +
                                            " bits (the narrowest endpoint container, at most 64; "
                                            "APB uses 32); set transport.data_width "
                                            "to 32 or 64 if another network width is intended"));
  return Result<Plan>::failure(detail::locate(std::move(diagnostics), sources, &input));
}

Status validate(const Definition &definition, const GenerationOptions &options,
                const SourceMap *sources) {
  if (auto status = detail::check_backend(options, sources); !status)
    return status;
  auto plan = make_plan(definition, sources, options.validation);
  if (!plan)
    return Status::failure(plan.diagnostics());
  auto checked = detail::check_axi4_network(*plan.value().data_, definition, options);
  if (!checked)
    return Status::failure(detail::locate(checked.diagnostics(), sources, &definition));
  if (auto results = detail::check_results(*plan.value().data_, options); !results)
    return Status::failure(detail::locate(results.diagnostics(), sources, &definition));
  if (options.path_report)
    if (auto report =
            detail::path_report(*plan.value().data_, definition,
                                options.timing_results ? &*options.timing_results : nullptr);
        !report)
      return Status::failure(detail::locate(report.diagnostics(), sources, &definition));
  return checked;
}
} // namespace nocloom
