#include "exchange_composition.hpp"
#include "ahb_outlet.hpp"
#include "axi4_initiator.hpp"
#include "axi4_outlet.hpp"
#include "axi5_check.hpp"
#include "axi_burst_charge.hpp"
#include "beat_stage.hpp"
#include "capability.hpp"
#include "clock_gating.hpp"
#include "diagnostic.hpp"
#include "exclusive_monitor.hpp"
#include "fifo_levels.hpp"
#include "ir_component.hpp"
#include "ir_cone.hpp"
#include "link_parity.hpp"
#include "link_pipeline.hpp"
#include "mapping_decode.hpp"
#include "network_plan_profiles.hpp"
#include "piece_count.hpp"
#include "qos_budget.hpp"
#include "qos_pipeline.hpp"
#include "related_clock.hpp"
#include "tilelink.hpp"
#include "tilelink_uh_outlet.hpp"
#include "treadle.hpp"
#include "width_adapter.hpp"
#include "wishbone.hpp"
#include <algorithm>
#include <bit>
#include <iterator>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <tuple>

namespace nocloom::detail {
namespace {
// The stages of one link in data flow order: the sender pipe, the 2:1 adapter chain to the
// crossing word (explicit, else edge_word) in the sender domain, the crossing FIFO between two
// domains, then the chain from the crossing word and the receiver pipe in the receiver domain.
// Equal widths derive no adapter; a word off the ladder is a capability violation and derives
// none either. Each side has a position at its start word and after each of its adapters; the
// first stage list of a side and word takes that position (capability.cpp rejects later ones).
void link_stages(LinkPlan &link) {
  auto &stages = link.stages;
  bool receiver = false;
  auto pipe = [&](LinkPipeline mode, const std::string &name, const std::string &domain,
                  unsigned bytes,
                  std::optional<std::pair<unsigned, unsigned>> listed = std::nullopt) {
    if (mode.slice != PipeSlice::None)
      stages.push_back({StageKind::Pipe,
                        name,
                        domain,
                        {},
                        link.response,
                        false,
                        bytes,
                        bytes,
                        mode,
                        receiver,
                        listed});
  };
  auto position = [&](const std::string &domain, unsigned word) {
    (receiver ? link.receiver_words : link.sender_words).push_back(word);
    const auto side = receiver ? LinkSide::Receiver : LinkSide::Sender;
    const auto end = receiver ? link.to_bytes : link.from_bytes;
    for (unsigned i = 0; i < link.lists.size(); ++i)
      if (const auto &list = link.lists[i];
          list.side == side && list.word_bytes.value_or(end) == word) {
        const auto stem = "pipeline/" + link.name + (receiver ? "/receiver/" : "/sender/") +
                          std::to_string(word) + "/";
        for (unsigned k = 0; k < list.pipes.size(); ++k)
          pipe(list.pipes[k], stem + std::to_string(k), domain, word, std::pair{i, k});
        return;
      }
  };
  auto adapter = [&](const std::string &name, const std::string &domain, const std::string &segment,
                     bool response, bool shrink, unsigned wide, unsigned narrow) {
    stages.push_back(
        {StageKind::Adapter, name, domain, segment, response, shrink, wide, narrow, {}, receiver});
    position(domain, shrink ? narrow : wide);
  };
  auto chain = [&](const std::string &segment, const std::string &domain, unsigned width,
                   unsigned to) {
    position(domain, width);
    // A response word widens in one step (response assembler, message.hpp point 18).
    if (link.response && width < to && std::has_single_bit(width) && std::has_single_bit(to)) {
      adapter("adapter/" + segment + "/0", domain, segment, true, false, to, width);
      return;
    }
    for (unsigned hop = 0; std::has_single_bit(width) && std::has_single_bit(to) && width != to;) {
      const bool shrink = width > to;
      const unsigned next = shrink ? width / 2 : width * 2;
      adapter("adapter/" + segment + "/" + std::to_string(hop++), domain, segment, link.response,
              shrink, std::max(width, next), std::min(width, next));
      width = next;
    }
  };
  stages.clear();
  link.sender_words.clear();
  link.receiver_words.clear();
  pipe(link.out_pipe, "pipeline/" + link.name + "/out", link.from_domain, link.from_bytes);
  chain(link.name + (link.word ? "/link-in" : ""), link.from_domain, link.from_bytes,
        link.crossing_bytes());
  receiver = true;
  if (link.from_domain != link.to_domain)
    stages.push_back({StageKind::Crossing,
                      "cut/" + link.name,
                      link.to_domain,
                      {},
                      false,
                      false,
                      0,
                      0,
                      {},
                      true});
  chain(link.name + "/link-out", link.to_domain, link.crossing_bytes(), link.to_bytes);
  pipe(link.in_pipe, "pipeline/" + link.name, link.to_domain, link.to_bytes);
}
// Every link of both directions in graph order (entry attachments, switch edges, exit
// attachments), each switch edge with the word and pipe of its configuration, and its stages.
void plan_links(NetworkPlan &plan) {
  auto edges = std::exchange(plan.links, {});
  // A placed object: its name, its word and its domain.
  auto object = [&](const std::string &kind, const std::string &name) {
    const bool node = graph_scoped(kind);
    return std::tuple{kind + name, node ? plan.node(name).word_bytes : endpoint_word(plan, name),
                      plan.placement ? plan.placement->objects.at(kind + name) : plan.domain.name};
  };
  // The period of a placed domain; the single domain of an unplaced network takes none.
  auto period = [&](const std::string &domain) {
    return plan.placement ? std::ranges::find(plan.placement->domains, domain, &DomainPlan::name)
                                ->effective_period_ps
                          : std::nullopt;
  };
  for (const auto *graph : plan.exchange.graphs()) {
    const auto &g = graph->graph;
    const bool response = g.response;
    const std::string prefix = graph->scope();
    const std::string entry = response ? "target/" : "source/";
    const std::string exit = response ? "source/" : "target/";
    auto add = [&](const std::string &from_kind, const std::string &from,
                   const std::string &to_kind, const std::string &to, bool split) {
      const auto name = prefix + from + ">" + to;
      const auto edge = std::ranges::find(edges, name, &LinkPlan::name);
      auto &link = edge == edges.end() ? plan.links.emplace_back() : plan.links.emplace_back(*edge);
      link.name = name;
      link.response = response;
      std::tie(link.from, link.from_bytes, link.from_domain) = object(from_kind, from);
      std::tie(link.to, link.to_bytes, link.to_domain) = object(to_kind, to);
      link.edge_bytes = edge_word(link.from_bytes, link.to_bytes, period(link.from_domain),
                                  period(link.to_domain));
      if (plan.exchange.mixed) {
        const auto endpoint_mode = [&](const std::string &kind, const std::string &id) {
          return kind == prefix ? g.separate_nodes.contains(id)
                                : plan.exchange.split_endpoint(id, kind == "source/");
        };
        link.from_split = endpoint_mode(from_kind, from);
        link.split = split;
        link.to_split = endpoint_mode(to_kind, to);
      }
      link_stages(link);
      if (split) {
        auto read = link;
        read.name = path_lane(name, true);
        read.read_lane = true;
        link_stages(read);
        plan.links.push_back(std::move(read));
      }
    };
    for (const auto &a : g.entries)
      add(entry, a.endpoint, prefix, a.node, g.separate_nodes.contains(a.node));
    for (const auto &e : g.edges)
      add(prefix, e.from, prefix, e.to, g.separate_links.contains({e.from, e.to}));
    for (const auto &a : g.exits)
      add(prefix, a.node, exit, a.endpoint, g.separate_nodes.contains(a.node));
  }
}
// A component the plan admits; a failed lowering is a composition fault.
NodeHardware admitted(Result<NodeHardware> lowered) {
  if (!lowered)
    throw std::logic_error(lowered.diagnostics().front().message);
  return std::move(lowered).value();
}
// The field ports of an AXI channel (aw, w, ar, r or b) of a component, in port order: every port
// of the channel but its own VALID and READY. AWMMUVALID and ARMMUVALID are fields, but not at a
// target where all requests have the same value: a constant belongs to every request.
std::vector<Port> channel_fields(const NodeHardware &component, std::string_view channel) {
  const std::string name(channel);
  const auto valid = name + "valid", ready = name + "ready", mmu_valid = name + "mmuvalid";
  const bool fixed = std::ranges::any_of(component.ir.drivers, [&](const auto &driver) {
    return component.ir.values[driver.value.index].op == Op::Constant &&
           component.ir.ports[driver.port.index].signal == mmu_valid;
  });
  std::vector<Port> fields;
  std::ranges::copy_if(component.ir.ports, std::back_inserter(fields), [&](const Port &port) {
    return port.endpoint == "axi" && port.signal.starts_with(channel) && port.signal != valid &&
           port.signal != ready && !(fixed && port.signal == mmu_valid);
  });
  return fields;
}
// The place of an endpoint pipe: the part of its name after /pipe/.
std::string_view pipe_place(const EndpointPipe &pipe) {
  return std::string_view(pipe.name).substr(pipe.name.rfind("/pipe/") + 6);
}
bool socket_channel(std::string_view place) {
  return place == "aw" || place == "w" || place == "ar" || place == "r" || place == "b";
}
bool axi_charge(const SourcePlan &sp) {
  return sp.qos.shaper && !sp.apb && sp.protocol == Protocol::Axi4 && !sp.ahb;
}
// The slot payload of every endpoint pipe: the fields of an AXI channel at the port (none when
// the lowering fails; the composition reports it), or a transport fragment at the endpoint word
// with the burst-final marker on a direction before the merge.
void plan_endpoint_pipes(NetworkPlan &plan) {
  const auto burst = transport_burst(plan);
  auto plan_pipes = [&](std::vector<EndpointPipe> &pipes, const std::string &endpoint, auto lower) {
    std::optional<Result<NodeHardware>> face;
    for (auto &pipe : pipes) {
      if (const auto place = pipe_place(pipe); socket_channel(place)) {
        if (!face)
          face.emplace(lower());
        for (const auto &port : *face ? channel_fields(face->value(), place) : std::vector<Port>{})
          pipe.bits += port.width;
      } else {
        for (const auto &[name, width] : fragment_fields(
                 place == "response", endpoint_word(plan, endpoint), plan.source_bits, burst))
          pipe.bits += width;
        pipe.bits += place.starts_with("packets/");
      }
    }
  };
  for (unsigned i = 0; i < plan.sources.size(); ++i) {
    auto &source = plan.sources[i];
    plan_pipes(source.pipes, source.name,
               [&] { return lower_axi4_initiator(initiator_profile(plan, i)); });
    if (axi_charge(source))
      for (auto &pipe : source.pipes)
        if (pipe_place(pipe).starts_with("packets"))
          pipe.bits += plan.packet_len_bits + std::countr_zero(source.engine_bits / 8);
  }
  for (unsigned i = 0; i < plan.targets.size(); ++i)
    plan_pipes(plan.targets[i].pipes, plan.targets[i].name,
               [&] { return lower_axi4_outlet(axi4_outlet_profile(plan, i)); });
}
struct Channel {
  ValueId valid, ready;
  std::vector<ValueId> data;
  // The inherited level sideband (message.hpp point 15) of a channel of a network with levels.
  std::optional<ValueId> inherited_level = std::nullopt;
  // The link parity fields (link_parity_fields) of a fragment between its generator and checker.
  std::vector<ValueId> parity = {};
};
// The outputs that routes toward one destination leave a switch input by, each with the entry and
// the route path (message.hpp point 14: a request's flow, a response's return path) of those
// routes.
using Leaving = std::map<std::string, std::set<std::pair<std::string, unsigned>>>;
class Compose {
public:
  Builder b;
  ExchangeHardware out;
  ValueId clock{}, reset{};
  std::set<std::size_t> driven_wires;
  // Per domain: its clock and the reset of its flip-flops.
  std::map<std::string, std::pair<ValueId, ValueId>> domains;
  std::map<std::string, ValueId> domain_edges;
  // Clock gating: the region of every switch and endpoint zone of a gated domain, each domain's
  // test input and the object whose region produces each channel valid.
  std::map<std::string, GateRegion> regions;
  std::map<std::string, ValueId> tests;
  std::map<std::string, ValueId> ungates;
  std::map<std::string, ValueId> bypasses;
  std::map<std::size_t, std::string> producers;

  // The region of an object of a gated domain: a switch (req/<id>, rsp/<id>), an endpoint's
  // transport zone (source/<name>, target/<name>) or its protocol zone (<endpoint>/protocol).
  GateRegion *region(const std::string &object) {
    const auto &p = out.plan;
    if (!p.clock_gating || object.empty())
      return nullptr;
    const auto owner = gate_owner(object);
    const auto domain =
        p.clocked() ? *std::ranges::find(p.domains, p.object_domains.at(owner), &DomainPlan::name)
                    : p.domain;
    const auto gates = p.endpoint_gating(owner).value_or(EndpointClockGates{});
    if (!domain.gated || !(object == owner ? gates.transport : gates.protocol))
      return nullptr;
    auto &r = regions[object];
    r.domain = domain.name;
    return &r;
  }
  // A region component reads a channel: a valid from outside the region wakes it.
  void consume(GateRegion *r, const std::string &object, ValueId valid) {
    const auto from = producers.find(valid.index);
    if (r && (from == producers.end() || from->second != object) &&
        std::ranges::none_of(r->wake, [&](ValueId w) { return w.index == valid.index; }))
      r->wake.push_back(valid);
  }
  // Each gated region's gate, once the network is complete.
  void gate_regions() {
    const Builder::Step step(b, "clock_gates");
    for (auto it = regions.begin(); it != regions.end();) {
      const auto owner = gate_owner(it->first);
      if (owner == it->first ||
          !out.plan.endpoint_gating(owner).value_or(EndpointClockGates{}).single_gate) {
        ++it;
        continue;
      }
      auto &combined = regions[owner];
      combined.domain = it->second.domain;
      combined.states.insert(combined.states.end(), it->second.states.begin(),
                             it->second.states.end());
      combined.idle.insert(combined.idle.end(), it->second.idle.begin(), it->second.idle.end());
      combined.wake.insert(combined.wake.end(), it->second.wake.begin(), it->second.wake.end());
      it = regions.erase(it);
    }
    for (const auto &[object, r] : regions) {
      if (r.states.empty())
        continue;
      const auto [clk, rst] = domains.at(r.domain);
      const auto ungate = ungates.find(r.domain);
      const auto g =
          lower_region_gate(b, clk, rst, tests.at(r.domain),
                            ungate != ungates.end() ? std::optional{ungate->second} : std::nullopt,
                            r, b.ir.synchronous_reset);
      const auto id = "gate/" + object;
      for (const auto &[key, value] : {std::pair{".clock", g.clock}, std::pair{".enable", g.enable},
                                       std::pair{".idle", g.idle}, std::pair{".wake", g.wake},
                                       std::pair{".remaining", g.remaining}})
        bind(id + key, value);
    }
  }

  void select_object(const std::string &object) {
    if (out.plan.clocked())
      std::tie(clock, reset) = domains.at(out.plan.object_domains.at(object));
  }
  std::vector<ValueId> sync_chain(const std::string &id, ValueId source, unsigned count,
                                  ValueId target_clock, std::optional<ValueId> with_reset = {}) {
    const auto cleared = with_reset.value_or(reset);
    std::vector<ValueId> chain;
    for (unsigned i = 0; i < count; ++i) {
      auto q = b.state(1, target_clock, cleared);
      b.update(q, source);
      b.ir.synchronizer_stages.push_back(q);
      bind(id + "/stage" + decimal(i), q);
      chain.push_back(q);
      source = q;
    }
    out.storage.push_back({id, target_clock, {}, chain, bit(0), chain.back()});
    return chain;
  }
  ValueId selected_edge(const std::string &domain) {
    auto [entry, fresh] = domain_edges.try_emplace(domain, ValueId{});
    if (fresh) {
      const auto gate = b.ir.values.at(domains.at(domain).first.index);
      entry->second = or_(gate.operands[1], gate.operands[2]);
    }
    return entry->second;
  }
  // The domain's clock port and its reset: the reset port itself, or the port released through
  // release_stages registers on the domain clock port that shift in one. Domains share a reset
  // port. Test and ungate ports no domain names follow as inputs without load.
  void add_domains(const std::vector<DomainPlan> &plans) {
    const Builder::Step step(b, "domains");
    std::map<std::string, ValueId> ports, root_inputs;
    auto input_of = [&](const std::string &name, const std::string &endpoint,
                        const std::string &signal) {
      auto [port, fresh] = ports.try_emplace(endpoint, ValueId{});
      if (fresh)
        port->second = b.input(name, 1, endpoint, signal);
      return port->second;
    };
    auto parent_of = [&](const DomainPlan &d) {
      return std::ranges::find(plans, d.edge_parent, &DomainPlan::name);
    };
    auto add = [&](const DomainPlan &d) {
      const auto id = "domain/" + d.name;
      auto input = ValueId{};
      if (d.clock_root.empty()) {
        input = b.input(d.clock_port, 1, "domain:" + d.name, "clock");
      } else {
        auto [root, fresh] = root_inputs.try_emplace(d.clock_root, ValueId{});
        if (fresh)
          root->second = b.input(d.clock_port, 1, "domain:" + d.name, "clock");
        input = root->second;
      }
      reset = input_of(d.reset_port, "reset:" + d.reset_port, "reset_n");
      // The test port drives the domain's clock gates, the ungate port holds them open.
      if (!d.test_port.empty())
        tests[d.name] = input_of(d.test_port, "test:" + d.test_port, "test");
      if (!d.ungate_port.empty())
        ungates[d.name] = input_of(d.ungate_port, "ungate:" + d.ungate_port, "ungate");
      bind(id + ".reset_port", reset);
      if (d.release_stages)
        reset = sync_chain(id + "/init", bit(1), d.release_stages, input).back();
      bind(id + ".reset", reset);
      // Every divider counts on the root clock, enabled only on its parent's edges.
      const auto parent = parent_of(d);
      std::optional<ValueId> parent_edge;
      if (parent != plans.end() &&
          (parent->type == DomainEdges::Divided || parent->type == DomainEdges::Enabled))
        parent_edge = selected_edge(parent->name);
      clock = input;
      if (d.type == DomainEdges::Divided || d.type == DomainEdges::Enabled) {
        auto test = d.test_port.empty() ? bit(0) : tests.at(d.name);
        ValueId open;
        if (d.type == DomainEdges::Divided) {
          const unsigned width = std::max<unsigned>(1, std::bit_width(d.ratio - 1));
          const auto count = b.state(width, input, reset, d.ratio - 1);
          open = eq(count, 0);
          const auto step = b.select(open, b.constant(width, d.ratio - 1),
                                     b.binary(Op::Subtract, count, b.constant(width, 1)));
          b.update(count, parent_edge ? b.select(*parent_edge, step, count) : step);
          bind(id + "/divider.count", count);
          bind(id + "/divider.enable", open);
          out.storage.push_back({id + "/divider", input, {}, {count}, bit(0), bit(0)});
        } else {
          open = input_of(d.enable_port, "enable:" + d.enable_port, "enable");
        }
        // With synchronous register reset the domain reset low also opens it (see
        // lower_region_gate).
        if (b.ir.synchronous_reset)
          open = or_(open, b.unary(Op::BitNot, reset, 1));
        const auto ungate = ungates.find(d.name);
        if (ungate != ungates.end())
          open = or_(open, ungate->second);
        if (parent_edge) {
          open = and_(*parent_edge, open);
          if (!d.test_port.empty())
            test = and_(*parent_edge, test);
        }
        clock = b.clock_gate(input, open, test);
      }
      bind(id + ".clock", clock);
      domains[d.name] = {clock, reset};
    };
    for (const auto &d : plans) {
      // Direct parents already share this domain's input. Lower selected parents
      // first, even if their names sort after their children.
      std::vector<const DomainPlan *> pending;
      auto next = &d;
      while (!domains.contains(next->name)) {
        pending.push_back(next);
        const auto parent = parent_of(*next);
        if (parent == plans.end() ||
            (parent->type != DomainEdges::Divided && parent->type != DomainEdges::Enabled))
          break;
        next = &*parent;
      }
      for (const auto *domain : pending | std::views::reverse)
        add(*domain);
    }
    for (const auto &t : out.plan.test_ports)
      input_of(t.name, "test:" + t.name, "test");
    for (const auto &t : out.plan.ungate_ports)
      input_of(t.name, "ungate:" + t.name, "ungate");
  }
  // The clock adapter cut/<link> from a channel of the given word, between the link's ends.
  Channel cross_fragment(const std::string &name, unsigned bytes, const Channel &input,
                         const std::array<std::string, 2> &ends) {
    const auto &placement = out.plan;
    const auto cut = std::ranges::find(placement.cuts, name, &ClockCut::name);
    if (cut == placement.cuts.end())
      throw std::logic_error("Missing planned crossing " + name);
    const auto output =
        std::holds_alternative<AsyncClockCut>(cut->options)
            ? cross_async(*cut, burst_fragment_widths(response_scope(cut->segment), bytes), input,
                          ends)
            : cross_related(*cut, bytes, input, ends);
    const auto transport = std::pair{response_scope(cut->segment), bytes};
    name_channel("crossing/" + name + "/in", input, transport, cut->from_domain);
    name_channel("crossing/" + name + "/out", output, transport, cut->to_domain);
    return output;
  }
  // The clock adapter of an asynchronous cut, its output of the given field widths.
  Channel cross_async(const ClockCut &planned, const std::vector<unsigned> &widths,
                      const Channel &input, const std::array<std::string, 2> &ends) {
    const Builder::Step step(b, "crossing/" + planned.name);
    const auto *cut = &planned;
    const auto &placement = out.plan;
    const auto &options = std::get<AsyncClockCut>(cut->options);
    const auto from = std::ranges::find(placement.domains, cut->from_domain, &DomainPlan::name);
    const auto to = std::ranges::find(placement.domains, cut->to_domain, &DomainPlan::name);
    auto built =
        lower_async_fifo(*from, *to, options.depth.depth, options.synchronizer_stages, cut->fields,
                         options.reset_handshake, placement.reset_coverage == ResetCoverage::All);
    if (!built)
      throw std::logic_error("Cannot lower planned crossing FIFO");
    const auto &f = built.value();
    IrComponent imported(b, f.ir);
    for (const auto &domain : f.domains) {
      imported.replace(domain.clock, domains.at(domain.plan.name).first);
      imported.replace(domain.reset, domains.at(domain.plan.name).second);
    }
    auto output = channel(widths);
    const auto inputs = with_parity(input);
    output.parity = parity_wires(input);
    const auto outputs = with_parity(output);
    imported.replace(f.valid, input.valid);
    imported.replace(f.out_ready, output.ready);
    for (std::size_t i = 0; i < f.fields.size(); ++i)
      imported.replace(f.fields[i].input, inputs.at(i));
    // Preserve the complete semantic import map so the verifier can compare
    // the actual lowered FIFO against the independently rebuilt component.
    for (std::size_t i = 0; i < f.ir.values.size(); ++i)
      bind(cut->name + "/ir/" + decimal(i), imported.get(ValueId{i}));
    imported.finish();
    drive(input.ready, imported.get(f.ready));
    drive(output.valid, imported.get(f.output_valid));
    std::vector<ValueId> slots, received;
    std::vector<ValueId> sender{imported.get(f.write_index), imported.get(f.write_count)};
    std::vector<ValueId> receiver{imported.get(f.read_index), imported.get(f.read_count),
                                  imported.get(f.out_valid)};
    for (std::size_t i = 0; i < f.fields.size(); ++i) {
      const auto &field = f.fields[i];
      drive(outputs.at(i), imported.get(field.output));
      std::ranges::transform(field.storage, std::back_inserter(slots),
                             [&](ValueId slot) { return imported.get(slot); });
      received.push_back(imported.get(field.received));
    }
    for (auto q : f.read_count_sync) {
      sender.push_back(imported.get(q));
      b.ir.synchronizer_stages.push_back(imported.get(q));
    }
    for (auto q : f.write_count_sync) {
      receiver.push_back(imported.get(q));
      b.ir.synchronizer_stages.push_back(imported.get(q));
    }
    // Handshake registers follow: announce, on, wait, then both chains.
    for (unsigned d = 0; f.reset_handshake && d < 2; ++d) {
      const auto &h = f.handshake[d];
      auto &side = d ? receiver : sender;
      for (auto q : {h.announce, h.on, h.wait})
        side.push_back(imported.get(q));
      for (const auto *chain : {&h.peer_sync, &h.ack_sync})
        for (auto q : *chain) {
          side.push_back(imported.get(q));
          b.ir.synchronizer_stages.push_back(imported.get(q));
        }
    }
    // Slots are acquired by a write and released by the receiving load; the
    // receive register is acquired by that load and released when drained.
    const auto read = imported.get(f.read);
    const auto drained = and_(imported.get(f.out_valid), output.ready);
    out.storage.push_back(
        {cut->name, domains.at(from->name).first, slots, sender, imported.get(f.write), read});
    out.storage.push_back(
        {cut->name + "/receive", domains.at(to->name).first, received, receiver, read, drained});
    for (const auto &[key, value] :
         {std::pair{"/write", f.write}, std::pair{"/read", f.read},
          std::pair{"/write_count", f.write_count}, std::pair{"/read_count", f.read_count}})
      bind(cut->name + key, imported.get(value));
    gate_crossing(f, imported, input.valid, ends);
    if (input.inherited_level)
      output.inherited_level = cross_inherited_level(*cut, f, imported, input, output, ends);
    producers[output.valid.index] = ends[1];
    bind(cut->name + "/input.valid", input.valid);
    bind(cut->name + "/input.ready", input.ready);
    bind(cut->name + "/output.valid", output.valid);
    bind(cut->name + "/output.ready", output.ready);
    for (std::size_t i = 0; i < inputs.size(); ++i) {
      bind(cut->name + "/input.field" + decimal(i), inputs[i]);
      bind(cut->name + "/output.field" + decimal(i), outputs[i]);
    }
    return output;
  }

  Channel cross_related(const ClockCut &cut, unsigned bytes, const Channel &input,
                        const std::array<std::string, 2> &ends) {
    const Builder::Step step(b, "crossing/" + cut.name);
    const auto from = std::ranges::find(out.plan.domains, cut.from_domain, &DomainPlan::name);
    const auto to = std::ranges::find(out.plan.domains, cut.to_domain, &DomainPlan::name);
    const bool edge_aligned = std::holds_alternative<EdgeAlignedCut>(cut.options);
    Result<RelatedAdapter> built =
        edge_aligned
            ? lower_edge_aligned(*from, *to, std::get<EdgeAlignedCut>(cut.options).slow_from_sender,
                                 std::get<EdgeAlignedCut>(cut.options).slow_pipeline, cut.fields,
                                 out.plan.reset_coverage == ResetCoverage::All)
            : lower_related_sync(*from, *to, std::get<RelatedClockCut>(cut.options).depth.depth,
                                 std::get<RelatedClockCut>(cut.options).fast, cut.fields,
                                 out.plan.reset_coverage == ResetCoverage::All);
    if (!built)
      throw std::logic_error("Cannot lower planned related-clock adapter");
    const auto &f = built.value();
    IrComponent imported(b, f.ir);
    for (const auto &domain : f.domains) {
      imported.replace(domain.clock, domains.at(domain.plan.name).first);
      imported.replace(domain.reset, domains.at(domain.plan.name).second);
    }
    if (edge_aligned)
      imported.replace(f.slow_enable, selected_edge(f.slow_from_sender ? from->name : to->name));
    auto output = channel(burst_fragment_widths(response_scope(cut.segment), bytes));
    output.parity = parity_wires(input);
    const auto outputs = with_parity(output);
    imported.replace(f.valid, input.valid);
    imported.replace(f.out_ready, output.ready);
    auto input_data = with_parity(input);
    if (f.fields.size() == input_data.size() + 1) {
      const auto head = head_inherited_level(input.valid, input.data, response_scope(cut.segment));
      input_data.push_back(input.inherited_level ? or_(*input.inherited_level, head) : head);
    }
    if (input_data.size() != f.fields.size())
      throw std::logic_error("Related-clock field bundle differs from its channel");
    for (std::size_t i = 0; i < f.fields.size(); ++i)
      imported.replace(f.fields[i].input, input_data[i]);
    for (std::size_t i = 0; i < f.ir.values.size(); ++i)
      bind(cut.name + "/ir/" + decimal(i), imported.get(ValueId{i}));
    imported.finish();
    drive(input.ready, imported.get(f.ready));
    drive(output.valid, imported.get(f.output_valid));
    for (std::size_t i = 0; i < outputs.size(); ++i)
      drive(outputs[i], imported.get(f.fields[i].output));
    if (input.inherited_level)
      output.inherited_level = imported.get(f.fields.back().output);
    std::vector<ValueId> slots, received;
    const auto append = [&](const std::vector<ValueId> &source, std::vector<ValueId> &destination) {
      std::ranges::transform(source, std::back_inserter(destination),
                             [&](ValueId id) { return imported.get(id); });
    };
    for (const auto &field : f.fields)
      append(field.storage, slots);
    std::vector<ValueId> sender, receiver;
    if (edge_aligned) {
      if (f.slow_from_sender)
        receiver.push_back(imported.get(f.admission_open));
      else if (!f.slow_pipeline)
        sender.push_back(imported.get(f.admission_open));
      if (f.slow_from_sender) {
        append(f.pipeline_payload, slots);
        append(f.pipeline_control, sender);
      } else {
        append(f.pipeline_payload, received);
        append(f.pipeline_control, receiver);
      }
      if (f.admission_open.index != 0)
        bind(cut.name + "/admission_open", imported.get(f.admission_open));
    } else {
      sender = {imported.get(f.write_index), imported.get(f.write_count)};
      receiver = {imported.get(f.read_index), imported.get(f.read_count)};
      append(f.read_count_sync, sender);
      append(f.write_count_sync, receiver);
      for (const auto &[key, value] :
           {std::pair{"/write_count", f.write_count}, std::pair{"/read_count", f.read_count},
            std::pair{"/read_count_return", f.returned_read_count()},
            std::pair{"/write_count_return", f.returned_write_count()}})
        bind(cut.name + key, imported.get(value));
    }
    const auto write = imported.get(f.write), read = imported.get(f.read);
    out.storage.push_back({cut.name, domains.at(from->name).first, slots, sender, write, read});
    out.storage.push_back(
        {cut.name + "/receive", domains.at(to->name).first, received, receiver, read, read});
    bind(cut.name + "/write", write);
    bind(cut.name + "/read", read);
    if (auto *r = region(ends[0]))
      consume(r, ends[0], input.valid);
    if (auto *r = region(ends[1]))
      r->wake.push_back(imported.get(f.output_valid));
    producers[output.valid.index] = ends[1];
    bind(cut.name + "/input.valid", input.valid);
    bind(cut.name + "/input.ready", input.ready);
    bind(cut.name + "/output.valid", output.valid);
    bind(cut.name + "/output.ready", output.ready);
    for (std::size_t i = 0; i < input_data.size(); ++i) {
      bind(cut.name + "/input.field" + decimal(i), input_data[i]);
      bind(cut.name + "/output.field" + decimal(i),
           i < outputs.size() ? outputs[i] : imported.get(f.fields[i].output));
    }
    return output;
  }

  // Slot levels are visible only inside the confirmed FIFO interval.
  ValueId cross_inherited_level(const ClockCut &cut, const AsyncFifo &f, IrComponent &imported,
                                const Channel &input, const Channel &output,
                                const std::array<std::string, 2> &ends) {
    const bool response = response_scope(cut.segment);
    const auto [sender, sender_reset] = domains.at(cut.from_domain);
    const auto [receiver, receiver_reset] = domains.at(cut.to_domain);
    const auto id = "inherited_level/" + cut.name + "/";
    const auto owned = [&](const std::string &name, unsigned width, ValueId clk, ValueId rst) {
      const auto q = b.state(width, clk, rst);
      bind(id + name, q);
      return q;
    };
    const auto word = fragment_word(input.data, response);
    const auto level = [&](const std::vector<ValueId> &data) {
      return data[burst_field_index(response, word, "level")];
    };
    const auto first = [&](const std::vector<ValueId> &data) {
      return data[burst_field_index(response, word, "first")];
    };
    const auto at = [&](ValueId x, unsigned i) { return eq(x, i); };
    // Sender: the inherited level register and the slot levels.
    const std::size_t sent_first = b.ir.states.size();
    const auto sent_inherited_level = owned("send", inherited_level_width(), sender, sender_reset);
    const InheritedLevelPath path{b, inherited_level_width()};
    b.update(sent_inherited_level,
             path.join({{*input.inherited_level, bit(1)},
                        {head_inherited_level(input.valid, input.data, response), bit(1)}}));
    const auto write = imported.get(f.write), write_index = imported.get(f.write_index);
    std::vector<ValueId> slots;
    for (unsigned i = 0; i < f.depth; ++i) {
      slots.push_back(owned("slot" + decimal(i), 3, sender, sender_reset));
      b.update(slots[i], b.select(and_(write, at(write_index, i)),
                                  b.select(first(input.data), level(input.data), b.constant(3, 0)),
                                  slots[i]));
    }
    const std::size_t sent_last = b.ir.states.size();
    // Receiver: the synchronized inherited level as a thermometer.
    auto synced = sent_inherited_level;
    for (unsigned k = 0; k < std::get<AsyncClockCut>(cut.options).synchronizer_stages; ++k) {
      const auto q = owned("sync" + decimal(k), inherited_level_width(), receiver, receiver_reset);
      b.update(q, synced);
      b.ir.synchronizer_stages.push_back(q);
      synced = q;
    }
    const auto thermometer = path.encode(path.rank(synced));
    const std::size_t received_first = b.ir.states.size();
    const auto enabled = f.reset_handshake ? imported.get(f.handshake[1].enable) : bit(1);
    const auto levels =
        lower_fifo_levels(b, imported.get(f.write_count_sync.back()), imported.get(f.read_count),
                          imported.get(f.read_index), enabled, slots);
    const auto interval = "fifo_levels/" + cut.name + "/";
    bind(interval + "count", levels.count);
    bind(interval + "queue_level", levels.level);
    for (unsigned i = 0; i < f.depth; ++i)
      bind(interval + "active" + decimal(i), levels.active[i]);
    const auto queue =
        path.join({{thermometer, imported.get(f.nonempty)}, {path.encode(levels.level), bit(1)}});
    // The forward register: a forward pipe stage behind the queue head.
    const auto out_valid = imported.get(f.out_valid);
    const auto loads = or_(not_(out_valid), output.ready);
    const auto stalled = owned("forward", inherited_level_width(), receiver, receiver_reset);
    b.update(stalled, path.mask(path.join({{stalled, bit(1)}, {queue, bit(1)}}), not_(loads)));
    const std::size_t received_last = b.ir.states.size();
    // Each side's registers but the synchronizer stages join its gate region.
    for (unsigned d = 0; d < 2; ++d)
      if (auto *r = region(ends[d]))
        for (auto i = d ? received_first : sent_first; i < (d ? received_last : sent_last); ++i)
          r->states.push_back(i);
    return path.mask(
        path.join({{queue, bit(1)},
                   {stalled, bit(1)},
                   {head_inherited_level(output.valid, output.data, response), bit(1)}}),
        output.valid);
  }
  // Each crossing side owns its index, count and word registers. The receiver holds a
  // forward word and wakes while the FIFO is nonempty or its reset handshake clears.
  void gate_crossing(const AsyncFifo &f, IrComponent &imported, ValueId valid,
                     const std::array<std::string, 2> &ends) {
    for (unsigned d = 0; d < 2; ++d) {
      auto *r = region(ends[d]);
      if (!r)
        continue;
      auto owned = d ? std::vector{f.read_index, f.read_count, f.out_valid}
                     : std::vector{f.write_index, f.write_count};
      for (const auto &field : f.fields)
        if (d)
          owned.push_back(field.received);
        else
          owned.insert(owned.end(), field.storage.begin(), field.storage.end());
      for (auto q : owned)
        r->states.push_back(b.ir.values.at(imported.get(q).index).state.index);
      if (d) {
        r->idle.push_back(not_(imported.get(f.out_valid)));
        r->wake.push_back(imported.get(f.nonempty));
      } else {
        consume(r, ends[0], valid);
      }
      if (f.reset_handshake)
        r->wake.push_back(not_(imported.get(f.handshake[d].enable)));
    }
  }
  ValueId bit(unsigned n) { return b.constant(1, n); }
  ValueId and_(ValueId a, ValueId c) { return b.binary(Op::BitAnd, a, c); }
  ValueId or_(ValueId a, ValueId c) { return b.binary(Op::BitOr, a, c); }
  ValueId not_(ValueId a) { return b.unary(Op::BitNot, a, 1); }
  ValueId eq(ValueId a, std::uint64_t v) {
    return b.binary(Op::Equal, a, b.constant(b.ir.values.at(a.index).width, v));
  }
  ValueId wire(unsigned width) { return b.constant(width, 0); }
  // Wires are single-drive placeholders; overwriting is a composition fault.
  void drive(ValueId to, ValueId from) {
    if (!driven_wires.insert(to.index).second)
      throw std::logic_error("A composition wire was driven twice");
    const auto width = b.ir.values.at(to.index).width;
    auto zero = b.constant(width, 0);
    b.ir.values.at(to.index) = {width, Op::BitOr, {from, zero, {}}};
  }
  // A driven wire and its zero belong to the step of the value that finally drives it, through
  // wires driven by wires. Runs once every wire is driven.
  void settle_wire_steps() {
    std::map<std::size_t, std::uint32_t> settled;
    std::set<std::size_t> visiting;
    const auto origin = [&](std::size_t driven, auto &&self) -> std::uint32_t {
      if (const auto it = settled.find(driven); it != settled.end())
        return it->second;
      if (!visiting.insert(driven).second)
        throw std::logic_error("Composition wires drive each other in a cycle");
      const auto from = b.ir.values[driven].operands[0].index;
      const auto step = driven_wires.contains(from) ? self(from, self) : b.ir.values[from].origin;
      b.ir.values[driven].origin = step;
      b.ir.values[b.ir.values[driven].operands[1].index].origin = step;
      return settled[driven] = step;
    };
    for (const auto driven : driven_wires)
      origin(driven, origin);
  }
  void bind(const std::string &id, ValueId v) { out.bindings.emplace(id, v); }
  void bind_pool_face(const std::string &id, const Channel &face) {
    bind(id + ".valid", face.valid);
    bind(id + ".ready", face.ready);
    for (std::size_t i = 0; i < face.data.size(); ++i)
      bind(id + ".data." + decimal(i), face.data[i]);
  }
  void bind_source_pool_face(const std::string &id, const Channel &face, ValueId final,
                             unsigned last, unsigned word, bool split_narrow) {
    bind_pool_face(id, face);
    bind(id + ".last", face.data[last]);
    bind(id + ".final", final);
    if (!split_narrow)
      return;
    for (const auto *field : {"burst", "size", "cache", "error", "length"})
      bind(id + "." + field, face.data[burst_field_index(false, word, field)]);
    if (out.plan.exclusive)
      bind(id + ".lock", face.data[burst_field_index(false, word, "lock")]);
  }
  // Records a channel at a step boundary. A channel that starts with the fragment fields of a
  // transport word names them; other fields are field<i>, then parity<i>.
  // The clock and reset of the channel are its domain's, or the current ones without a domain.
  void name_channel(const std::string &name, const Channel &c,
                    std::optional<std::pair<bool, unsigned>> transport = std::nullopt,
                    const std::string &domain = {}) {
    const auto it = domains.find(domain);
    const auto [at_clock, at_reset] = it == domains.end() ? std::pair{clock, reset} : it->second;
    NamedChannel named{name, c.valid, c.ready, with_parity(c), {}, {}, at_clock, at_reset};
    for (const auto q : named.data)
      named.widths.push_back(b.ir.values.at(q.index).width);
    if (transport) {
      const auto fields = fragment_fields(transport->first, transport->second, out.plan.source_bits,
                                          burst_profile());
      const auto fits = fields.size() <= c.data.size() &&
                        std::ranges::equal(fields, std::span(named.widths).first(fields.size()), {},
                                           &std::pair<std::string, unsigned>::second);
      for (std::size_t i = 0; fits && i < fields.size(); ++i)
        named.fields.push_back(fields[i].first);
    }
    for (auto i = named.fields.size(); i < c.data.size(); ++i)
      named.fields.push_back("field" + decimal(i));
    for (std::size_t i = 0; i < c.parity.size(); ++i)
      named.fields.push_back("parity" + decimal(i));
    out.channels.push_back(std::move(named));
  }
  Channel channel(const std::vector<unsigned> &widths) {
    Channel c{wire(1), wire(1), {}};
    for (auto width : widths)
      c.data.push_back(wire(width));
    return c;
  }
  ValueId transfer(const Channel &c) { return and_(c.valid, c.ready); }
  // A channel's fragment fields, then its parity fields.
  static std::vector<ValueId> with_parity(const Channel &c) {
    auto all = c.data;
    all.insert(all.end(), c.parity.begin(), c.parity.end());
    return all;
  }
  // Fresh wires shaped like a channel's parity fields.
  std::vector<ValueId> parity_wires(const Channel &c) {
    std::vector<ValueId> wires(c.parity.size());
    std::ranges::transform(c.parity, wires.begin(),
                           [&](ValueId bits) { return wire(b.ir.values.at(bits.index).width); });
    return wires;
  }
  // Thermometer inherited level: bit k means level > k (message.hpp point 15).
  unsigned inherited_level_width() const { return out.plan.inherited_level_bits(); }
  ValueId spread(ValueId on) {
    return b.select(
        on, b.constant(inherited_level_width(), (std::uint64_t{1} << inherited_level_width()) - 1),
        b.constant(inherited_level_width(), 0));
  }
  ValueId masked(ValueId inherited_level, ValueId on) { return and_(inherited_level, spread(on)); }
  ValueId inherited_level_of(ValueId level) {
    return InheritedLevelPath{b, inherited_level_width()}.encode(level);
  }
  unsigned fragment_word(const std::vector<ValueId> &data, bool response) {
    std::vector<unsigned> widths(data.size());
    std::ranges::transform(data, widths.begin(),
                           [&](const ValueId &x) { return b.ir.values.at(x.index).width; });
    for (unsigned word = 1; word <= 128; word *= 2)
      if (burst_fragment_widths(response, word) == widths)
        return word;
    throw std::logic_error("A channel with an inherited level has no burst fragment layout");
  }
  ValueId head_inherited_level(ValueId valid, const std::vector<ValueId> &data, bool response) {
    const auto word = fragment_word(data, response);
    return masked(inherited_level_of(data[burst_field_index(response, word, "level")]),
                  and_(valid, data[burst_field_index(response, word, "first")]));
  }
  ValueId inherited_level_owned(const std::string &id, unsigned width) {
    const auto q = b.state(width, clock, reset);
    bind("inherited_level/" + id, q);
    return q;
  }
  ValueId inherited_level_state(const std::string &id, ValueId next) {
    const auto q = inherited_level_owned(id, inherited_level_width());
    b.update(q, next);
    return q;
  }
  // A pipe on a transport channel of word bytes names its fields.
  Channel pipeline(const std::string &id, const Channel &input, LinkPipeline mode,
                   bool response = false, std::optional<unsigned> word = std::nullopt,
                   const std::optional<BackwardStoreOverride> &backward_store = std::nullopt) {
    const Builder::Step step(b, "pipe/" + id);
    const auto ready = wire(1);
    std::optional<ValueId> bypass;
    if (!mode.bypass_port.empty()) {
      auto [port, fresh] = bypasses.try_emplace(mode.bypass_port);
      if (fresh)
        port->second = b.input(mode.bypass_port, 1, "bypass:" + mode.bypass_port, "bypass");
      bypass = port->second;
    }
    // The slots hold the parity fields after the fragment fields.
    const auto fields = with_parity(input);
    const auto count = static_cast<std::ptrdiff_t>(input.data.size());
    const PipeDemand demand =
        input.inherited_level ? [this, response, count](const auto &data) {
          return head_inherited_level(bit(1), {data.begin(), data.begin() + count}, response);
        }
                         : PipeDemand{};
    const auto p = lower_link_pipeline(b, clock, reset, input.valid, fields, ready, mode,
                                       out.plan.reset_coverage == ResetCoverage::All, bypass,
                                       demand, backward_store);
    drive(input.ready, p.ready);
    if (mode.forward_stage())
      bind(id + ".full", p.control.front());
    if (mode.backward_stage() && mode.slice != PipeSlice::Half)
      bind(id + ".spare", p.control.back());
    bind(id + ".push", p.push);
    bind(id + ".pop", p.pop);
    bind(id + ".input.valid", input.valid);
    bind(id + ".input.ready", p.ready);
    bind(id + ".output.valid", p.valid);
    bind(id + ".output.ready", ready);
    for (std::size_t i = 0; i < p.data.size(); ++i) {
      bind(id + ".input.field" + decimal(i), fields[i]);
      bind(id + ".output.field" + decimal(i), p.data[i]);
      if (backward_store && i < backward_store->values.size() &&
          backward_store->values[i].index != 0)
        bind("pipe/" + id + "/shared_payload/" + decimal(i), backward_store->extra_load);
    }
    out.storage.push_back({id, clock, p.payload, p.control, p.push, p.pop});
    Channel piped{p.valid, ready, {p.data.begin(), p.data.begin() + count}};
    piped.parity.assign(p.data.begin() + count, p.data.end());
    const auto name = [&](const char *end, const Channel &named) {
      if (word)
        name_channel("pipe/" + id + end, named, std::pair{response, *word});
      else
        name_channel("pipe/" + id + end, named);
    };
    name("/in", input);
    name("/out", piped);
    if (input.inherited_level)
      piped.inherited_level = InheritedLevelPath{b, inherited_level_width()}.follow(
          *input.inherited_level, p.ready, p.positions,
          [&](ValueId next) { return inherited_level_state(id, next); });
    return piped;
  }
  // ---------------- Link parity (link_parity.hpp) ----------------
  // A balanced OR of a list (zero when empty).
  ValueId any_of(std::span<const ValueId> v) {
    if (v.size() < 2)
      return v.empty() ? bit(0) : v[0];
    return or_(any_of(v.first(v.size() / 2)), any_of(v.subspan(v.size() / 2)));
  }
  // The exclusive OR of every bit of a list of values, folded in halves, one level per halving.
  ValueId xor_fold(const std::vector<ValueId> &values) {
    auto all = std::accumulate(values.begin() + 1, values.end(), values.front(),
                               [&](ValueId low, ValueId high) { return b.concat(high, low); });
    for (auto w = b.ir.values.at(all.index).width; w > 1; w = b.ir.values.at(all.index).width) {
      auto folded = b.binary(Op::BitXor, b.slice(all, 0, w / 2), b.slice(all, w / 2, w / 2));
      all = w % 2 ? b.concat(b.slice(all, w - 1, 1), folded) : folded;
    }
    return all;
  }
  // The odd parity bit of a list of values: the bits and their parity bit hold an odd number of
  // ones, so a group that is all zero with its parity bit fails the check.
  ValueId parity_of(const std::vector<ValueId> &values) { return not_(xor_fold(values)); }
  // Whether a response fragment is a decode miss answer (decode_packet.hpp): one fragment whose
  // data holds the beat count of the answer.
  ValueId miss_answer(const std::vector<std::pair<std::string, unsigned>> &fields,
                      const std::vector<ValueId> &data) {
    const auto at = [&](const std::string &name) {
      const auto it = std::ranges::find(fields, name, &std::pair<std::string, unsigned>::first);
      if (it == fields.end())
        throw std::logic_error("A response fragment has no " + name + " field");
      return data.at(static_cast<std::size_t>(it - fields.begin()));
    };
    return burst_profile().decode_flag ? at("error") : eq(at("result"), 3);
  }
  // Whether the response fragments of this network can be decode miss answers.
  bool miss_answers(bool response) const { return response && burst_profile().decode_packets; }
  // The parity fields of a fragment of word bytes: the header bit over every control field, the
  // count bit over the low bits of every data lane where a decode miss answer holds its beat count,
  // then one bit per payload lane (lane 0 in bit 0).
  std::vector<ValueId> parity_bits(const std::vector<ValueId> &data, unsigned word, bool response) {
    const auto fields = fragment_fields(response, word, out.plan.source_bits, burst_profile());
    if (fields.size() != data.size())
      throw std::logic_error("A parity channel differs from its fragment layout");
    std::vector<ValueId> header, count;
    std::vector<std::vector<ValueId>> lanes(word / parity_lane_bytes);
    for (std::size_t i = 0; i < fields.size(); ++i)
      if (const auto lane = payload_lane(fields[i].first)) {
        lanes.at(*lane).push_back(data[i]);
        if (fields[i].first == "data" + std::to_string(*lane))
          count.push_back(b.slice(data[i], 0, burst_profile().packet_len_bits));
      } else
        header.push_back(data[i]);
    std::vector<ValueId> bits;
    for (const auto &[name, width] :
         link_parity_fields(out.plan.link_parity, word, miss_answers(response))) {
      if (name == "header_parity" || name == "count_parity") {
        bits.push_back(parity_of(name == "header_parity" ? header : count));
        continue;
      }
      bits.push_back(std::accumulate(
          lanes.begin() + 1, lanes.end(), parity_of(lanes.front()),
          [&](ValueId low, const auto &lane) { return b.concat(parity_of(lane), low); }));
    }
    return bits;
  }
  // Parity enters a link segment with its fragment. In a segment that has no slot between its
  // generator and its checker both would read the same nets, so the fragment and its parity pass
  // keep cells (Op::Keep) there and the checker reads their outputs.
  Channel launch_parity(const std::string &id, Channel c, unsigned word, bool response, bool kept) {
    c.parity = parity_bits(c.data, word, response);
    for (auto *list : {&c.data, &c.parity})
      for (auto &value : *list)
        if (kept)
          value = b.unary(Op::Keep, value, b.ir.values.at(value.index).width);
    const auto launched = with_parity(c);
    for (std::size_t i = 0; i < launched.size(); ++i)
      bind(id + ".launch.field" + decimal(i), launched[i]);
    bind(id + ".launch.valid", c.valid);
    bind(id + ".launch.ready", c.ready);
    return c;
  }
  // The checker at the end of a link segment, on its domain clock. A header error blocks the link
  // from that cycle on: nothing more passes or is taken until reset. A payload error passes its
  // fragment on. Each error event fires once, a header error when its fragment is offered and a
  // payload error when its fragment is taken.
  std::map<std::string, std::vector<ValueId>> parity_events;
  Channel check_parity(const std::string &id, const Channel &in, unsigned word, bool response,
                       const std::string &domain) {
    std::tie(clock, reset) = domains.at(domain);
    const auto expected = parity_bits(in.data, word, response);
    if (expected.size() != in.parity.size())
      throw std::logic_error("A parity checker lacks the fields of its generator");
    ValueId header_error = bit(0), payload_error = bit(0);
    std::optional<ValueId> lanes;
    const auto fields = link_parity_fields(out.plan.link_parity, word, miss_answers(response));
    for (std::size_t i = 0; i < fields.size(); ++i) {
      const auto differs = b.binary(Op::BitXor, expected[i], in.parity[i]);
      if (fields[i].first == "header_parity") {
        header_error = differs;
        continue;
      }
      // The count bit is a header bit of a decode miss answer. Other fragments hold data in its
      // bits, which the payload lanes cover.
      if (fields[i].first == "count_parity") {
        const auto layout = fragment_fields(response, word, out.plan.source_bits, burst_profile());
        header_error = or_(header_error, and_(miss_answer(layout, in.data), differs));
        continue;
      }
      lanes = differs;
      std::vector<ValueId> bits;
      for (unsigned k = 0; k < fields[i].second; ++k)
        bits.push_back(b.slice(differs, k, 1));
      payload_error = any_of(bits);
    }
    const auto blocked = b.state(1, clock, reset);
    const auto live = and_(in.valid, not_(blocked));
    const auto header_event = and_(live, header_error);
    Channel o{and_(live, not_(header_error)), wire(1), in.data};
    const auto taken = and_(o.ready, not_(blocked));
    drive(in.ready, taken);
    const auto payload_event = and_(transfer(o), payload_error);
    b.update(blocked, or_(blocked, header_event));
    if (in.inherited_level)
      o.inherited_level = masked(*in.inherited_level, not_(blocked));
    // A register per checker keeps the event logic apart from the domain's error tree.
    const auto reported = b.state(1, clock, reset);
    b.update(reported, or_(header_event, payload_event));
    parity_events[domain].push_back(reported);
    // The checked channel keeps the producer of its input for the gate regions.
    if (const auto from = producers.find(in.valid.index); from != producers.end()) {
      const auto producer = from->second;
      producers[o.valid.index] = producer;
    }
    const auto checked = with_parity(in);
    for (std::size_t i = 0; i < checked.size(); ++i)
      bind(id + ".check.field" + decimal(i), checked[i]);
    for (const auto &[key, value] :
         {std::pair{".valid", in.valid}, std::pair{".ready", o.ready},
          std::pair{".output_valid", o.valid}, std::pair{".input_ready", taken},
          std::pair{".blocked", blocked}, std::pair{".reported", reported},
          std::pair{".header_error", header_error}, std::pair{".header_event", header_event},
          std::pair{".payload_event", payload_event}})
      bind(id + key, value);
    if (lanes)
      bind(id + ".payload_errors", *lanes);
    return o;
  }
  // Each domain with checkers: a register set by any of their events until reset, on the
  // domain's parity error port.
  void parity_outputs() {
    const Builder::Step step(b, "parity_outputs");
    const auto &p = out.plan;
    const auto list = p.clocked() ? p.domains : std::vector<DomainPlan>{p.domain};
    for (const auto &domain : list) {
      const auto events = parity_events.find(domain.name);
      if (events == parity_events.end())
        continue;
      if (domain.parity_error_port.empty())
        throw std::logic_error("Domain " + domain.name + " has no parity error port");
      std::tie(clock, reset) = domains.at(domain.name);
      const auto flagged = b.state(1, clock, reset);
      b.update(flagged, or_(flagged, any_of(events->second)));
      bind("parity/" + domain.name + ".error", flagged);
      b.output(domain.parity_error_port, flagged, "parity:" + domain.name, "parity_error");
    }
  }
  // A gate region stays open while a slot of a pipe stored since record `from` is occupied.
  void hold_open(GateRegion *r, std::size_t from) {
    for (auto i = from; r && i < out.storage.size(); ++i)
      for (auto q : out.storage[i].control)
        r->idle.push_back(not_(q));
  }
  // Output multiplexer of one arbiter: forwards the selected candidate's
  // fields and returns readiness to that candidate only. At most one
  // candidate is selected, so each field is an AND-OR of the candidates'.
  treadle::Datapath multiplexer(std::vector<Channel> inputs, const Channel &sink) {
    auto terms = std::make_shared<std::vector<std::vector<ValueId>>>(sink.data.size());
    treadle::Datapath d;
    d.open = [] {};
    const auto at = (b.step().empty() ? "" : b.step() + ":") + "multiplexer";
    d.candidate = [this, terms, inputs = std::move(inputs), sink, at](unsigned i,
                                                                      ValueId selected) {
      const Builder::Step step(b, at, true);
      drive(inputs[i].ready, and_(selected, sink.ready));
      for (std::size_t f = 0; f < terms->size(); ++f) {
        const auto width = b.ir.values.at(sink.data[f].index).width;
        (*terms)[f].push_back(b.select(selected, inputs[i].data[f], b.constant(width, 0)));
      }
    };
    d.close = [this, terms, sink, at](ValueId valid) {
      const Builder::Step step(b, at, true);
      drive(sink.valid, valid);
      for (std::size_t f = 0; f < terms->size(); ++f)
        drive(sink.data[f], treadle::join(b, (*terms)[f]));
      return std::pair{sink.valid, sink.ready};
    };
    return d;
  }
  // One physical graph output arbitrates its actual candidate set. There is
  // no payload buffering: the owner survives stalls and inter-fragment gaps. With levels each
  // candidate's level is its inherited level (message.hpp point 15), and the sink drives an
  // inherited level of the OR of the candidates' while it is valid.
  void graph_merge(const std::string &id, const std::vector<Channel> &inputs, Channel &sink,
                   unsigned last, const treadle::Spec &spec, bool response) {
    if (inputs.empty())
      throw std::logic_error("Graph output has no candidates");
    if (inherited_level_width()) {
      std::vector<ValueId> input_inherited_levels;
      std::ranges::transform(inputs, std::back_inserter(input_inherited_levels),
                             [](const Channel &in) { return in.inherited_level.value(); });
      sink.inherited_level = masked(treadle::join(b, input_inherited_levels), sink.valid);
    }
    if (inputs.size() == 1) {
      drive(sink.valid, inputs[0].valid);
      drive(inputs[0].ready, sink.ready);
      for (std::size_t f = 0; f < sink.data.size(); ++f)
        drive(sink.data[f], inputs[0].data[f]);
      return;
    }
    std::vector<treadle::Candidate> candidates;
    // A response grant also ends at a segment's end (message.hpp point 17).
    const bool segmented = response && out.plan.response_segments;
    for (std::size_t i = 0; i < inputs.size(); ++i) {
      const auto tail =
          segmented ? or_(inputs[i].data[last], inputs[i].data[last + 1]) : inputs[i].data[last];
      candidates.push_back({inputs[i].valid, tail});
      bind(id + ".valid" + std::to_string(i), inputs[i].valid);
      bind(id + ".last" + std::to_string(i), tail);
      if (!inherited_level_width())
        continue;
      candidates.back().level = inputs[i].inherited_level;
      bind(id + ".level" + std::to_string(i), *inputs[i].inherited_level);
    }
    // A cascaded output names its group arbiters "<id>.group<g>" and the top one id; eligible
    // is each candidate's own arbiter filter.
    auto levelled = spec;
    levelled.thermometer = inherited_level_width() > 0;
    if (spec.policy == treadle::Policy::LevelRoundRobin)
      levelled.levels = out.plan.level_count();
    auto datapath = multiplexer(inputs, sink);
    const Builder::Step step(b, "arbiter");
    const auto arbiters = treadle::lower_output(b, clock, reset, levelled, candidates, datapath);
    for (std::size_t g = 0, i = 0; g + (arbiters.size() > 1) < arbiters.size(); ++g)
      for (const auto e : arbiters[g].eligible)
        bind(id + ".eligible" + std::to_string(i++), e);
    std::vector<ValueId> registers; // the output is one resource
    for (std::size_t g = 0; g < arbiters.size(); ++g) {
      const auto &a = arbiters[g];
      const auto at = g + 1 < arbiters.size() ? id + ".group" + std::to_string(g) : id;
      // Grant state, and observation points of the grant (benches replay the policy model).
      auto named = a.state;
      named.insert(named.end(), {{".owner", a.owner},
                                 {".held", a.held},
                                 {".winner", a.winner},
                                 {".release", a.release},
                                 {".acquire", a.engage},
                                 {".transfer", a.transfer},
                                 {".tail", *a.tail}});
      for (const auto &[suffix, q] : named)
        bind(at + suffix, q);
      registers.insert(registers.end(), a.registers.begin(), a.registers.end());
    }
    out.storage.push_back(
        {id, clock, {}, registers, arbiters.back().engage, arbiters.back().release});
    bind(id + ".ready", sink.ready);
  }
  Channel like(const Channel &c) {
    Channel copy{wire(1), wire(1), {}};
    for (const auto f : c.data)
      copy.data.push_back(wire(b.ir.values.at(f.index).width));
    return copy;
  }
  // Steers a channel to two by a bit (set: the second): a closed side sees no valid, the head's
  // side alone decides readiness. Each side's direction (the write bit, the flow's low bit) is
  // constant, and side unloaded carries header packets: one fragment, no data lanes.
  std::array<Channel, 2> steer(const Channel &in, ValueId second, std::array<ValueId, 2> open,
                               unsigned unloaded, bool response, unsigned word_bytes) {
    const auto fields =
        fragment_fields(response, word_bytes, out.plan.source_bits, burst_profile());
    std::array<Channel, 2> sides{like(in), like(in)};
    for (unsigned k = 0; k < 2; ++k) {
      const auto here = and_(k ? second : not_(second), open[k]);
      drive(sides[k].valid, and_(in.valid, here));
      for (std::size_t f = 0; f < in.data.size(); ++f) {
        const auto &[name, width] = fields[f];
        auto value = in.data[f];
        // A write response keeps its byte groups where they carry BTRACE (message.hpp point 20).
        const bool groups = response && name.starts_with("data_user") && out.plan.byte_groups.trace;
        const bool lane = (name.starts_with("data") && !groups) || name.starts_with("be") ||
                          name.starts_with("granules");
        if (k == unloaded && (lane || name == "first" || name == "last"))
          value = b.constant(width, lane ? 0 : 1);
        else if (name == "write")
          value = bit(1 - k);
        else if (name == "source")
          value = width == 1 ? bit(k) : b.concat(b.slice(value, 1, width - 1), bit(k));
        drive(sides[k].data[f], value);
      }
      open[k] = and_(here, sides[k].ready);
    }
    drive(in.ready, or_(open[0], open[1]));
    return sides;
  }
  // One side of steer for a channel that carries one direction (separate read and write paths):
  // side k with steer's constant fields, passed while open.
  Channel one_side(const Channel &in, unsigned k, ValueId open, unsigned unloaded, bool response,
                   unsigned word_bytes) {
    std::array<ValueId, 2> opens{bit(0), bit(0)};
    opens[k] = open;
    auto sides = steer(in, bit(k), opens, unloaded, response, word_bytes);
    drive(sides[1 - k].ready, bit(0));
    return sides[k];
  }
  // Request merger of one source: a grant holds from a burst's first packet to the tail of its
  // final one (final marks it), so neither direction is granted while the other holds. AXI4
  // serves [read, write] round robin, AXI4-Lite and APB [write, read] by turns.
  //
  // With `pool` (the source's capacity n), reads and writes share n units in flight: a burst
  // takes a unit as its first packet transfers; every piece of a narrow-split burst (a
  // splitting source's narrow non-modifiable INCR goes out as single-beat packets) takes one
  // as the piece transfers, its head waiting for a free unit. A unit frees as its answer
  // finishes at the source: every response packet tail of a narrow-split burst frees one, any
  // other burst's last unanswered response packet tail does. pool_answers drives that side.
  struct PoolUnit {
    ValueId packets;       // the burst's packets sent and not yet answered
    ValueId whole, narrow; // the burst's final packet was sent; the burst splits into pieces
    ValueId rq, bs, fs;    // a packet tail entered; the burst starts; that tail is its final one
    // Atomic write units returning read data expect both B (write tag) and R (pair_tag).
    std::optional<ValueId> atomic_r = std::nullopt, pair_tag = std::nullopt,
                           bs_atomic_r = std::nullopt, rq_two = std::nullopt;
  };
  struct Pool {
    ValueId count, incr;                  // units in flight; a unit entered this cycle
    ValueId narrow_held, piece_wait;      // the held burst splits; its next piece starts a unit
    std::optional<ValueId> head_held;     // a burst has passed the merger's stop and not yet ended
    std::optional<ValueId> admitted_head; // shared by sources with markers
    std::array<std::vector<PoolUnit>, 2> units; // by write bit, then tag
    // The ID table, when it can fill: per entry its units in flight (zero: free) and its key
    // {write bit, AXI ID}; the unit key of the starting unit.
    std::vector<ValueId> id_count, id_key;
    ValueId start_key{};
    std::optional<ValueId> pending;
    // Separate read and write paths: the read face's burst flags and the unit turn
    // (split_requests).
    std::vector<ValueId> more;
    unsigned id_bits = 0;
    // A request waits this cycle: the chosen head for its ID's destination or an ID table entry
    // (head_waits), or any request for a unit or a table entry (lacks_unit).
    ValueId head_waits{}, lacks_unit{};
  };
  struct Rejoined {
    Channel sink;
    std::optional<Pool> pool;
    std::optional<ValueId> source_level;
    std::vector<ValueId> qos_words;
    // The arbiter's winner, and whether the read face shows a waiting burst.
    ValueId winner{};
    std::optional<ValueId> read_waits;
  };
  ValueId marker_empty(const MarkerFront &front, ValueId valid) {
    auto used = front.used[0];
    for (std::size_t i = 1; i < front.used.size(); ++i)
      used = or_(used, front.used[i]);
    return not_(or_(valid, used));
  }
  // The merger's chosen request stops here while the requests past it reach the source's limit
  // (SourcePlan::request_limit): counted in as a burst's last fragment passes, out as its last
  // response arrives.
  Channel limit_requests(const Channel &chosen, unsigned last, const MarkerFront &front,
                         Rejoined &merged) {
    const auto bits = static_cast<unsigned>(std::bit_width(front.request_limit));
    const auto count = b.state(bits, clock, reset);
    const auto open_for = not_(eq(count, front.request_limit));
    Channel passed{and_(chosen.valid, open_for), wire(1), chosen.data};
    drive(chosen.ready, and_(passed.ready, open_for));
    const auto entered = and_(transfer(passed), passed.data[last]);
    const auto plus = b.binary(Op::Subtract, count, b.constant(bits, (1ULL << bits) - 1));
    const auto minus = b.binary(Op::Subtract, count, b.constant(bits, 1));
    b.update(count, b.select(and_(entered, not_(*front.answered)), plus,
                             b.select(and_(*front.answered, not_(entered)), minus, count)));
    merged.qos_words.push_back(count);
    return passed;
  }
  // Requests take their level as they enter the marker's packets pipe and wait behind it
  // for their context and ID binding. Bursts waiting in the engine for local completion stay
  // out of the pipe. The marker handles one packet per burst (qos.whole_bursts).
  Channel qos_packet_pipe(const std::string &id, Channel raw, ValueId head_waits, unsigned word,
                          const LinkPipeline &mode, const MarkerFront *front, Rejoined &merged) {
    drive(front->presented, raw.valid);
    const auto actual = and_(raw.valid, not_(head_waits));
    const auto command = and_(actual, raw.data[burst_field_index(false, word, "first")]);
    const auto request = masked(inherited_level_of(front->request_level), command);
    const auto inherited_level = inherited_level_of(front->now);
    Channel pipe_input{wire(1), wire(1), raw.data};
    pipe_input.data.resize(merged.sink.data.size());
    pipe_input.data[burst_field_index(false, word, "level")] = front->request_level;
    drive(pipe_input.valid, actual);
    auto head = pipeline(id.substr(0, id.rfind("/request")) + "/pipe/packets", pipe_input, mode,
                         false, word);
    drive(raw.ready, and_(pipe_input.ready, not_(head_waits)));
    drive(front->taken, and_(actual, raw.ready));
    const auto qp = lower_qos_inherited_level(b, clock, reset, raw.valid, request, inherited_level,
                                              head.ready, mode);
    const auto qh = lower_qos_level(b, clock, reset, mode.slot_count(), front->now,
                                    marker_empty(*front, or_(raw.valid, head.valid)), raw.valid,
                                    raw.ready, head.valid, head.ready);
    head.inherited_level = qp.value;
    merged.source_level = qh.value;
    merged.qos_words.insert(merged.qos_words.end(), qp.words.begin(), qp.words.end());
    merged.qos_words.insert(merged.qos_words.end(), qh.words.begin(), qh.words.end());
    return head;
  }
  ValueId rejoin_id_fits(const std::string &id, Pool &p, const Channel &head, unsigned word,
                         unsigned id_entries, unsigned id_bits, unsigned pool) {
    if (!id_entries)
      return bit(1);
    p.id_bits = id_bits;
    const unsigned key_bits = 1 + id_bits;
    const auto count_bits = static_cast<unsigned>(std::bit_width(pool));
    for (unsigned e = 0; e < id_entries; ++e) {
      p.id_count.push_back(b.state(count_bits, clock, reset));
      p.id_key.push_back(b.state(key_bits, clock, reset));
      bind(id + ".ids.e" + std::to_string(e) + ".count", p.id_count.back());
      bind(id + ".ids.e" + std::to_string(e) + ".key", p.id_key.back());
    }
    p.start_key = unit_key(head, word, id_bits);
    auto known = bit(0), vacant = bit(0);
    for (unsigned e = 0; e < id_entries; ++e) {
      const auto used = not_(eq(p.id_count[e], 0));
      known = or_(known, and_(used, b.binary(Op::Equal, p.id_key[e], p.start_key)));
      vacant = or_(vacant, not_(used));
    }
    return and_(bit(1), or_(known, vacant));
  }
  void rejoin_waits(const std::array<Channel, 2> &faces,
                    const std::optional<std::array<ValueId, 2>> &waiting, const MarkerFront *front,
                    bool qos_packets, const Channel &head, ValueId waits, ValueId blocked,
                    ValueId room, ValueId held, unsigned word, Pool &p, Rejoined &merged) {
    auto asking = or_(faces[0].valid, faces[1].valid);
    if (waiting)
      asking = or_(asking, or_((*waiting)[0], (*waiting)[1]));
    if (front)
      asking = head.valid;
    const auto reasons = InheritedLevelPath{b, 2}.join(
        {{b.constant(2, 1), and_(head.valid, waits)},
         {b.constant(2, 2), and_(asking, not_(or_(room, held)))},
         {b.select(head.valid, b.constant(2, 3), b.constant(2, 2)), blocked}});
    p.head_waits = b.slice(reasons, 0, 1);
    p.lacks_unit = b.slice(reasons, 1, 1);
    if (qos_packets) {
      const InheritedLevelPath path{b, inherited_level_width()};
      merged.sink.inherited_level =
          path.join({{*head.inherited_level, bit(1)},
                     {path.encode(head.data[burst_field_index(false, word, "level")]),
                      and_(head.valid, or_(p.head_waits, p.lacks_unit))}});
    }
  }
  void rejoin_pool_units(Pool &p, unsigned pool, unsigned width, ValueId dir, ValueId tag,
                         ValueId sent, ValueId starting, ValueId final_w, ValueId narrow,
                         std::optional<ValueId> atomic_r = std::nullopt,
                         std::optional<ValueId> pair_tag = std::nullopt) {
    for (unsigned d = 0; d < 2; ++d)
      for (unsigned t = 0; t < pool; ++t) {
        const auto here = and_(eq(dir, d), eq(tag, t));
        auto &u = p.units[d].emplace_back(
            PoolUnit{b.state(std::max(piece_count::kBits, width), clock, reset),
                     b.state(1, clock, reset), b.state(1, clock, reset), and_(sent, here),
                     and_(starting, here), and_(sent, and_(here, final_w))});
        b.update(u.narrow, b.select(u.bs, narrow, u.narrow));
        if (d == 1 && atomic_r) {
          u.atomic_r = b.state(1, clock, reset);
          u.bs_atomic_r = *atomic_r;
          if (pair_tag) {
            u.pair_tag = b.state(out.plan.burst_pair_tag_bits, clock, reset);
            b.update(*u.pair_tag, b.select(u.bs, *pair_tag, *u.pair_tag));
          }
          const auto ar_now = b.select(u.bs, *atomic_r, *u.atomic_r);
          u.rq_two = and_(u.rq, ar_now);
        }
      }
  }
  // A face whose engine holds a burst waiting for its ID competes as if it had a packet (the extra
  // data bit marks such a candidate); chosen, it keeps the merger until it comes.
  void rejoin_offers(const std::array<Channel, 2> &faces,
                     const std::optional<std::array<ValueId, 2>> &waiting, unsigned first,
                     bool gate, bool stops, std::array<Channel, 2> &offered,
                     std::array<ValueId, 2> &open) {
    if (!gate && !waiting)
      return;
    for (unsigned i = 0; i < 2; ++i) {
      const auto &face = faces[i == 0 ? first : 1 - first];
      open[i] = gate && !stops ? wire(1) : bit(1);
      Channel ch = like(face);
      auto shown = face.valid;
      if (waiting) {
        const auto wait = and_((*waiting)[i == 0 ? first : 1 - first], not_(face.valid));
        shown = or_(shown, wait);
        ch.data.push_back(wire(1));
        drive(ch.data.back(), wait);
      }
      drive(ch.valid, stops ? shown : and_(shown, open[i]));
      for (std::size_t f = 0; f < face.data.size(); ++f)
        drive(ch.data[f], face.data[f]);
      drive(face.ready, stops ? ch.ready : and_(ch.ready, open[i]));
      offered[i] = ch;
    }
  }
  //
  // With id_entries (the source's ID table size, smaller than the keys it can have in flight), a
  // unit also needs an entry of the ID table, shared by reads and writes: a unit whose
  // {direction, AXI ID} has an entry joins it, one with a new key takes a free entry, and its head
  // waits while every entry is taken. An entry frees as its last unit frees.
  Rejoined rejoin_requests(const std::string &id, const std::array<Channel, 2> &faces,
                           const std::array<ValueId, 2> &final, bool lite, unsigned last,
                           std::optional<unsigned> pool, bool split_narrow, unsigned word,
                           unsigned narrow_below, unsigned id_entries = 0, unsigned id_bits = 0,
                           std::optional<std::array<ValueId, 2>> waiting = std::nullopt,
                           const MarkerFront *front = nullptr, const LinkPipeline &qos_mode = {},
                           unsigned slots = 0, bool no_split = false) {
    if (!slots)
      slots = pool.value_or(0);
    if (!pool)
      waiting.reset();
    Rejoined merged{like(faces[0]), {}, {}, {}};
    // Lite checks resource eligibility before rotating write then read offers.
    // Full AXI selects read then write offers and holds its choice through resource waits.
    const unsigned write_first = 0, read_first = 1;
    const unsigned first = lite ? write_first : read_first;
    std::array<Channel, 2> offered{faces[first], faces[1 - first]};
    std::array<ValueId, 2> open{};
    const bool gate = pool.has_value();
    const bool qos_packets = front && qos_mode.slice != PipeSlice::None;
    // A source's pool stops the chosen head, not the merger's arbitration: the head stays chosen
    // while a unit is lacking.
    const bool stops = pool && !lite;
    const bool qos_stops = front && pool;
    rejoin_offers(faces, waiting, first, gate, stops, offered, open);
    // With an ID table or waiting faces the arbiter's choice (head) passes on only once it may: a
    // chosen head whose unit does not fit, or that waits for its ID, keeps the merger, so the
    // other direction waits behind it.
    const bool holds = pool && (id_entries || waiting);
    Channel head = holds || qos_packets || stops ? like(faces[0]) : merged.sink;
    ValueId head_waits = bit(0);
    if (waiting) {
      head.data.push_back(wire(1));
      head_waits = head.data.back();
    }
    std::vector<treadle::Candidate> candidates;
    for (unsigned i = 0; i < 2; ++i)
      candidates.push_back(
          {offered[i].valid, and_(offered[i].data[last], final[i == 0 ? first : 1 - first])});
    const auto merge_policy =
        lite ? treadle::Policy::RotatingPriority : treadle::Policy::RoundRobin;
    auto datapath = multiplexer({offered[0], offered[1]}, head);
    const auto a = [&] {
      const Builder::Step step(b, "arbiter");
      return treadle::lower_arbiter(b, clock, reset, {merge_policy, {}, 1, false, true}, candidates,
                                    datapath);
    }();
    for (const auto &[suffix, q] : a.state)
      bind(id + suffix, q);
    bind(id + ".owner", a.owner);
    bind(id + ".held", a.held);
    merged.winner = a.winner;
    if (waiting)
      merged.read_waits = offered[lite ? 1 : 0].data.back();
    if (qos_stops && front->answered)
      head = limit_requests(head, last, *front, merged);
    if (qos_packets) {
      head = qos_packet_pipe(id, head, head_waits, word, qos_mode, front, merged);
      head_waits = bit(0);
    }
    if (pool) {
      auto &p = merged.pool.emplace(Pool{});
      for (unsigned d = 0; d < faces.size(); ++d) {
        const auto face = id + ".pool_in" + decimal(d);
        bind_source_pool_face(face, faces[d], final[d], last, word, split_narrow);
        if (lite)
          bind(face + ".write", faces[d].data[burst_field_index(false, word, "write")]);
        if (waiting)
          bind(face + ".waiting", (*waiting)[d]);
      }
      bind(id + ".pool_ready0", merged.sink.ready);
      const auto width = static_cast<unsigned>(std::bit_width(*pool));
      p.count = b.state(width, clock, reset);
      const auto room = b.binary(Op::UnsignedLess, p.count, b.constant(width, *pool));
      const auto field = [&](const char *name) {
        return head.data[burst_field_index(false, word, name)];
      };
      p.narrow_held = no_split ? bit(0) : b.state(1, clock, reset);
      p.piece_wait = no_split ? bit(0) : b.state(1, clock, reset);
      const auto blocked = holds ? wire(1) : bit(0);
      const auto stop = stops ? wire(1) : or_(blocked, head_waits);
      if (holds || stops) {
        drive(merged.sink.valid, and_(head.valid, not_(stop)));
        for (std::size_t f = 0; f < merged.sink.data.size(); ++f)
          drive(merged.sink.data[f], head.data[f]);
        drive(head.ready, and_(merged.sink.ready, not_(stop)));
      }
      const auto sent = and_(transfer(merged.sink), merged.sink.data[last]);
      const auto final_w =
          qos_stops ? bit(1) : b.select(eq(a.winner, 0), final[first], final[1 - first]);
      if (qos_stops)
        bind(id + ".pool_packet_units", final_w);
      if (qos_packets)
        bind_source_pool_face(id + ".pool_buffered", head, final_w, last, word, split_narrow);
      if (lite) {
        bind(id + ".pool_owner", a.winner);
        bind(id + ".pool_offer.valid", merged.sink.valid);
        bind(id + ".pool_offer.write", merged.sink.data[burst_field_index(false, word, "write")]);
      }
      // The merger's hold covers a head still stopped: the head's own covers what has passed.
      const auto held = stops ? b.state(1, clock, reset) : a.held;
      if (stops) {
        p.admitted_head = held;
        b.update(held, b.select(transfer(merged.sink), not_(and_(merged.sink.data[last], final_w)),
                                held));
        if (qos_stops)
          merged.qos_words.push_back(held);
        else
          p.head_held = held;
      }
      // A burst starts as its first fragment passes on with no burst held, or held while it waits
      // for its unit (pending). The winner reads combinationally.
      const bool checks = id_entries != 0;
      const auto pending = checks ? b.state(1, clock, reset) : bit(0);
      const auto need = or_(not_(held), pending);
      const auto waits = qos_packets && front->conflict
                             ? or_(head_waits, and_(need, *front->conflict))
                             : head_waits;
      if (stops)
        drive(stop,
              or_(or_(blocked, waits), and_(or_(need, and_(held, p.piece_wait)), not_(room))));
      // Admission counts a transferred head when stops is set, otherwise the eligible choice.
      // A one-fragment burst can start and release in the same cycle.
      const auto starting = stops   ? and_(transfer(merged.sink), need)
                            : holds ? and_(head.valid, and_(need, not_(checks ? stop : blocked)))
                                    : and_(or_(a.engage, a.release), not_(a.held));
      ValueId narrow = bit(0);
      if (split_narrow) {
        narrow = and_(eq(field("burst"), 1),
                      and_(b.binary(Op::UnsignedLess, field("size"), b.constant(3, narrow_below)),
                           and_(not_(b.slice(field("cache"), 1, 1)), not_(field("error")))));
        narrow = and_(narrow, and_(eq(field("length"), 0), not_(final_w)));
        if (out.plan.exclusive)
          narrow = and_(narrow, not_(field("lock")));
        if (out.plan.atomic)
          narrow = and_(narrow, eq(field("atomic"), 0));
      }
      // piece_wait: the held burst is narrow and a piece of it has left, so its next packet
      // head starts a unit and waits for room. The starting burst's own narrow marks it (a
      // single-fragment first piece transfers in its starting cycle, before narrow_held loads).
      if (!no_split) {
        b.update(p.narrow_held, b.select(starting, narrow, p.narrow_held));
        const auto narrow_now = b.select(starting, narrow, p.narrow_held);
        b.update(p.piece_wait, b.select(sent, and_(narrow_now, not_(final_w)), p.piece_wait));
      }
      // The head needs its key's ID table entry or a free entry.
      const auto fits = rejoin_id_fits(id, p, head, word, id_entries, id_bits, *pool);
      const auto piece = and_(held, and_(p.piece_wait, not_(pending)));
      if (holds)
        drive(blocked, checks ? and_(head.valid, and_(or_(need, piece), not_(fits))) : bit(0));
      rejoin_waits(faces, waiting, front, qos_packets, head, waits, blocked, room, held, word, p,
                   merged);
      if (checks)
        b.update(pending, and_(head.valid, and_(need, stop)));
      if (gate && !stops)
        for (unsigned i = 0; i < 2; ++i) {
          drive(open[i], or_(room, and_(a.held, and_(eq(a.owner, i), not_(p.piece_wait)))));
          bind(id + ".open" + std::to_string(i), open[i]);
        }
      p.incr = or_(starting, and_(sent, and_(held, and_(p.narrow_held, p.piece_wait))));
      // Formal-observation anchor: a unit enters the pool.
      bind(id + ".pool_admit", p.incr);
      const auto dir = field("write");
      const auto tag = out.plan.burst_tag_bits ? field("tag") : bit(0);
      const auto atomic_r =
          out.plan.atomic ? std::optional{b.slice(field("atomic"), 0, 1)} : std::nullopt;
      const auto pair_tag = out.plan.atomic && out.plan.burst_pair_tag_bits
                                ? std::optional{field("pair_tag")}
                                : std::nullopt;
      if (!no_split)
        rejoin_pool_units(p, slots, width, dir, tag, sent, starting, final_w, narrow, atomic_r,
                          pair_tag);
      if (checks)
        p.pending = pending;
      bind(id + ".pool", p.count);
    }
    return merged;
  }
  // The ID table key of a request packet: its write bit above the low id_bits of its AXI ID.
  ValueId unit_key(const Channel &ch, unsigned word, unsigned id_bits) {
    const auto write = ch.data[burst_field_index(false, word, "write")];
    if (!id_bits)
      return write;
    const auto axi_id = ch.data[burst_field_index(false, word, "id")];
    return b.concat(write, b.slice(axi_id, 0, id_bits));
  }
  // Count `up` minus `down` on a state word, never below zero (a reset of this side can leave a
  // tail with nothing in flight).
  void step_counter(ValueId count, ValueId up, ValueId down) {
    const auto width = b.ir.values.at(count.index).width;
    down = and_(down, not_(eq(count, 0)));
    b.update(count, b.select(and_(up, not_(down)),
                             b.binary(Op::Subtract, count, b.constant(width, (1U << width) - 1)),
                             b.select(and_(down, not_(up)),
                                      b.binary(Op::Subtract, count, b.constant(width, 1)), count)));
  }
  // The response side of one source's pool (rejoin_requests): a response packet tail arriving
  // at the source frees its burst's unit when the burst splits into pieces (every piece's
  // tail), or when it is the burst's last unanswered packet after its final packet was sent.
  void pool_answers(const std::string &id, const Pool &p, const Channel &arriving, unsigned word) {
    const auto tail =
        and_(transfer(arriving), arriving.data[burst_field_index(true, word, "last")]);
    const auto source = arriving.data[burst_field_index(true, word, "source")];
    const auto dir = out.plan.source_bits > 1 ? b.slice(source, 0, 1) : source;
    const auto tag =
        out.plan.burst_tag_bits ? arriving.data[burst_field_index(true, word, "tag")] : bit(0);
    ValueId decr = bit(0);
    // The AXI ID of the unit freed, carried by its response tail.
    ValueId freed_id = bit(0);
    if (p.id_bits) {
      freed_id = arriving.data[burst_field_index(true, word, "id")];
      if (b.ir.values.at(freed_id.index).width > p.id_bits)
        freed_id = b.slice(freed_id, 0, p.id_bits);
    }
    std::vector<ValueId> atomic_r_hits;
    ValueId any_atomic_r_hit{}, any_atomic_r_done{};
    if (out.plan.atomic) {
      any_atomic_r_hit = bit(0);
      any_atomic_r_done = bit(0);
      for (const auto &u : p.units[1]) {
        const auto tag_hit = u.pair_tag ? b.binary(Op::Equal, *u.pair_tag, tag) : bit(1);
        const auto hit = and_(tail, and_(eq(dir, 1), and_(*u.atomic_r, tag_hit)));
        atomic_r_hits.push_back(hit);
        any_atomic_r_hit = or_(any_atomic_r_hit, hit);
      }
    }
    if (p.units[0].empty() && p.units[1].empty()) {
      decr = tail;
    } else {
      for (unsigned d = 0; d < 2; ++d)
        for (const auto &u : p.units[d]) {
          const auto t = static_cast<unsigned>(&u - p.units[d].data());
          ValueId rs{};
          if (out.plan.atomic && d == 1) {
            const auto rs_b = and_(tail, and_(eq(dir, 0), eq(tag, t)));
            const auto rs_r = atomic_r_hits[t];
            rs = or_(rs_b, rs_r);
            const auto done = and_(rs, and_(u.whole, eq(u.packets, 1)));
            any_atomic_r_done = or_(any_atomic_r_done, and_(rs_r, done));
            decr = or_(decr, and_(rs, or_(u.narrow, done)));
            const auto pw = b.ir.values.at(u.packets.index).width;
            const auto down = and_(rs, not_(eq(u.packets, 0)));
            b.update(
                u.packets,
                b.select(*u.rq_two, b.constant(pw, 2),
                         b.select(and_(u.rq, not_(down)),
                                  b.binary(Op::Subtract, u.packets, b.constant(pw, (1U << pw) - 1)),
                                  b.select(and_(down, not_(u.rq)),
                                           b.binary(Op::Subtract, u.packets, b.constant(pw, 1)),
                                           u.packets))));
            b.update(*u.atomic_r, b.select(u.bs, *u.bs_atomic_r,
                                           b.select(or_(rs_r, done), bit(0), *u.atomic_r)));
            b.update(u.whole, b.select(done, bit(0), or_(u.whole, u.fs)));
            continue;
          }
          rs = out.plan.atomic
                   ? and_(tail, and_(eq(dir, d ^ 1), and_(eq(tag, t), not_(any_atomic_r_hit))))
                   : and_(tail, and_(eq(dir, d ^ 1), eq(tag, t)));
          const auto done = and_(rs, and_(u.whole, eq(u.packets, 1)));
          decr = or_(decr, and_(rs, or_(u.narrow, done)));
          step_counter(u.packets, u.rq, rs);
          b.update(u.whole, b.select(done, bit(0), or_(u.whole, u.fs)));
        }
    }
    step_counter(p.count, p.incr, decr);
    // Formal-observation anchor: a unit leaves the pool, before the counter's floor at zero.
    bind(id + ".pool_release", decr);
    bind("dep/" + id.substr(0, id.rfind("/request")) + "/return.release", decr);
    if (p.id_count.empty())
      return;
    // The ID table: the starting unit joins its key's entry or takes the lowest free one; the
    // freed unit leaves its key's entry.
    const auto write = out.plan.atomic ? or_(not_(dir), any_atomic_r_done) : not_(dir);
    const auto freed_key = p.id_bits ? b.concat(write, freed_id) : write;
    auto known = bit(0);
    for (std::size_t e = 0; e < p.id_count.size(); ++e)
      known = or_(known,
                  and_(not_(eq(p.id_count[e], 0)), b.binary(Op::Equal, p.id_key[e], p.start_key)));
    auto earlier = bit(0);
    for (std::size_t e = 0; e < p.id_count.size(); ++e) {
      const auto used = not_(eq(p.id_count[e], 0));
      const auto take = and_(not_(known), and_(not_(used), not_(earlier)));
      earlier = or_(earlier, not_(used));
      const auto up =
          and_(p.incr, or_(and_(used, b.binary(Op::Equal, p.id_key[e], p.start_key)), take));
      const auto down = and_(decr, and_(used, b.binary(Op::Equal, p.id_key[e], freed_key)));
      step_counter(p.id_count[e], up, down);
      b.update(p.id_key[e], b.select(and_(p.incr, take), p.start_key, p.id_key[e]));
    }
  }
  // Separate read and write paths: the source's two request faces leave on their own paths, the
  // write face on sinks[0], the read face on sinks[1]. With `pool` (the source's capacity n) reads
  // and writes still share n units in flight as in rejoin_requests: a head that takes a unit (a
  // burst's first packet, or a later piece of a narrow-split burst) passes only with a free unit
  // and, with an ID table, its key's entry or a free one. Such heads of the two directions take at
  // most one unit per cycle: when both may, the direction that did not take the last unit goes
  // first (a read after reset), and a head once offered keeps its turn until it transfers, so the
  // count and the ID table take one burst per cycle and an offered head stays offered. Every other
  // fragment passes without waiting for the other direction. split.held marks a burst of a
  // direction that has taken its unit and not yet sent its final packet.
  struct Split {
    std::array<Channel, 2> sinks;
    std::optional<Pool> pool;
    std::array<ValueId, 2> held{};
  };
  Split split_requests(const std::string &id, const std::array<Channel, 2> &faces,
                       const std::array<ValueId, 2> &final, unsigned last,
                       std::optional<unsigned> pool, bool split_narrow, unsigned word,
                       unsigned narrow_below, unsigned id_entries, unsigned id_bits, unsigned slots,
                       bool no_split = false) {
    Split result{{like(faces[0]), like(faces[1])}, std::nullopt, {bit(0), bit(0)}};
    if (!pool) {
      for (unsigned d = 0; d < 2; ++d) {
        drive(result.sinks[d].valid, faces[d].valid);
        drive(faces[d].ready, result.sinks[d].ready);
        for (std::size_t f = 0; f < faces[d].data.size(); ++f)
          drive(result.sinks[d].data[f], faces[d].data[f]);
      }
      return result;
    }
    auto &p = result.pool.emplace(Pool{});
    for (unsigned d = 0; d < faces.size(); ++d) {
      const auto face = id + ".pool_in" + decimal(d);
      bind_source_pool_face(face, faces[d], final[d], last, word, split_narrow);
      bind(id + ".pool_ready" + decimal(d), result.sinks[d].ready);
      bind(id + ".pool_out" + decimal(d) + ".valid", result.sinks[d].valid);
    }
    const auto width = static_cast<unsigned>(std::bit_width(*pool));
    p.count = b.state(width, clock, reset);
    p.head_waits = p.lacks_unit = bit(0);
    const auto room = b.binary(Op::UnsignedLess, p.count, b.constant(width, *pool));
    // The ID table, shared by both directions, as rejoin_id_fits builds it.
    if (id_entries) {
      p.id_bits = id_bits;
      const auto count_bits = static_cast<unsigned>(std::bit_width(*pool));
      for (unsigned e = 0; e < id_entries; ++e) {
        p.id_count.push_back(b.state(count_bits, clock, reset));
        p.id_key.push_back(b.state(1 + id_bits, clock, reset));
        bind(id + ".ids.e" + std::to_string(e) + ".count", p.id_count.back());
        bind(id + ".ids.e" + std::to_string(e) + ".key", p.id_key.back());
      }
    }
    const auto field = [&](unsigned d, const char *name) {
      return faces[d].data[burst_field_index(false, word, name)];
    };
    std::array<ValueId, 2> held{}, narrow_held{}, piece_wait{}, takes{}, candidate{}, key{};
    for (unsigned d = 0; d < 2; ++d) {
      held[d] = b.state(1, clock, reset);
      narrow_held[d] = b.state(1, clock, reset);
      piece_wait[d] = b.state(1, clock, reset);
      // A head takes a unit as it passes: no burst of its direction held, or the burst's next
      // piece (single-fragment packets) after one has left.
      takes[d] = or_(not_(held[d]), piece_wait[d]);
      auto fits = bit(1);
      if (id_entries) {
        key[d] = unit_key(faces[d], word, id_bits);
        auto known = bit(0), vacant = bit(0);
        for (unsigned e = 0; e < id_entries; ++e) {
          const auto used = not_(eq(p.id_count[e], 0));
          known = or_(known, and_(used, b.binary(Op::Equal, p.id_key[e], key[d])));
          vacant = or_(vacant, not_(used));
        }
        fits = or_(known, vacant);
      }
      candidate[d] = and_(faces[d].valid, and_(takes[d], and_(room, fits)));
    }
    // The unit turn: hold keeps an offered head's turn. When both ask, the direction that did not
    // take the last unit goes first, a read after reset (last_read: a read took the last unit).
    const auto hold = b.state(1, clock, reset), owner = b.state(1, clock, reset),
               last_read = b.state(1, clock, reset);
    const std::array<ValueId, 2> first{last_read, not_(last_read)};
    std::array<ValueId, 2> grant{};
    for (unsigned d = 0; d < 2; ++d) {
      const auto free_turn = and_(candidate[d], or_(not_(candidate[1 - d]), first[d]));
      grant[d] = b.select(hold, and_(eq(owner, d), faces[d].valid), free_turn);
      const auto stop = and_(takes[d], not_(grant[d]));
      drive(result.sinks[d].valid, and_(faces[d].valid, not_(stop)));
      drive(faces[d].ready, and_(result.sinks[d].ready, not_(stop)));
      for (std::size_t f = 0; f < faces[d].data.size(); ++f)
        drive(result.sinks[d].data[f], faces[d].data[f]);
    }
    std::array<ValueId, 2> taken{}, sent{}, starting{}, narrow{};
    auto incr = bit(0);
    for (unsigned d = 0; d < 2; ++d) {
      const auto moves = transfer(result.sinks[d]);
      sent[d] = and_(moves, result.sinks[d].data[last]);
      starting[d] = and_(moves, not_(held[d]));
      taken[d] = and_(moves, takes[d]);
      incr =
          or_(incr, split_narrow
                        ? taken[d]
                        : or_(starting[d],
                              and_(sent[d], and_(held[d], and_(narrow_held[d], piece_wait[d])))));
      b.update(held[d], b.select(moves, not_(and_(result.sinks[d].data[last], final[d])), held[d]));
      narrow[d] = bit(0);
      if (split_narrow) {
        narrow[d] =
            and_(eq(field(d, "burst"), 1),
                 and_(b.binary(Op::UnsignedLess, field(d, "size"), b.constant(3, narrow_below)),
                      and_(not_(b.slice(field(d, "cache"), 1, 1)), not_(field(d, "error")))));
        narrow[d] = and_(narrow[d], and_(eq(field(d, "length"), 0), not_(final[d])));
        if (out.plan.exclusive)
          narrow[d] = and_(narrow[d], not_(field(d, "lock")));
      }
      b.update(narrow_held[d], b.select(starting[d], narrow[d], narrow_held[d]));
      const auto narrow_now = b.select(starting[d], narrow[d], narrow_held[d]);
      // The piece after the start word of a WRAP has several fragments. Only its first takes a
      // unit. Without split_narrow no piece waits, and the circuit keeps its form.
      const auto more_pieces = [&] { return and_(narrow_now, not_(final[d])); };
      b.update(piece_wait[d], split_narrow
                                  ? b.select(moves, and_(sent[d], more_pieces()), piece_wait[d])
                                  : b.select(sent[d], more_pieces(), piece_wait[d]));
    }
    const auto granted = or_(grant[0], grant[1]);
    b.update(hold, and_(granted, not_(or_(taken[0], taken[1]))));
    b.update(owner, b.select(granted, grant[1], owner));
    b.update(last_read, b.select(taken[1], bit(1), b.select(taken[0], bit(0), last_read)));
    p.incr = incr;
    bind(id + ".pool_admit", p.incr);
    if (id_entries)
      p.start_key = b.select(taken[1], key[1], key[0]);
    // The units by write bit (units[1] the write face's), then tag.
    if (!no_split) {
      for (unsigned u = 0; u < 2; ++u) {
        const unsigned d = 1 - u;
        const auto tag = out.plan.burst_tag_bits ? field(d, "tag") : bit(0);
        for (unsigned t = 0; t < slots; ++t) {
          const auto here = eq(tag, t);
          const auto &unit = p.units[u].emplace_back(
              PoolUnit{b.state(std::max(piece_count::kBits, width), clock, reset),
                       b.state(1, clock, reset), b.state(1, clock, reset), and_(sent[d], here),
                       and_(starting[d], here), and_(sent[d], and_(here, final[d]))});
          b.update(unit.narrow, b.select(unit.bs, narrow[d], unit.narrow));
        }
      }
    }
    p.narrow_held = narrow_held[0];
    p.piece_wait = piece_wait[0];
    p.head_held = held[0];
    p.more = {held[1], narrow_held[1], piece_wait[1], hold, owner, last_read};
    result.held = held;
    bind("dep/" + id + "/write.takes", takes[0]);
    bind("dep/" + id + "/read.takes", takes[1]);
    bind(id + ".pool", p.count);
    bind(id + ".hold", hold);
    bind(id + ".owner", owner);
    bind(id + ".last_read", last_read);
    return result;
  }
  // The count after up and the downs of one cycle, never below zero.
  ValueId stepped(ValueId count, ValueId up, ValueId down) {
    const auto width = b.ir.values.at(count.index).width;
    down = and_(down, not_(eq(count, 0)));
    return b.select(
        and_(up, not_(down)), b.binary(Op::Subtract, count, b.constant(width, (1U << width) - 1)),
        b.select(and_(down, not_(up)), b.binary(Op::Subtract, count, b.constant(width, 1)), count));
  }
  // pool_answers with separate read and write paths: arriving[0] carries the write responses,
  // arriving[1] the reads; each may free a unit in one cycle, of different ID table keys.
  void pool_answers_split(const std::string &id, const Pool &p,
                          const std::array<Channel, 2> &arriving, unsigned word) {
    std::array<ValueId, 2> decr{bit(0), bit(0)}, freed_key{};
    for (unsigned f = 0; f < 2; ++f) {
      const auto &a = arriving[f];
      const auto tail = and_(transfer(a), a.data[burst_field_index(true, word, "last")]);
      const auto tag =
          out.plan.burst_tag_bits ? a.data[burst_field_index(true, word, "tag")] : bit(0);
      // The write face's units are units[1].
      const unsigned u = 1 - f;
      if (p.units[u].empty()) {
        decr[f] = tail;
      } else {
        for (const auto &unit : p.units[u]) {
          const auto t = static_cast<unsigned>(&unit - p.units[u].data());
          const auto rs = and_(tail, eq(tag, t));
          const auto done = and_(rs, and_(unit.whole, eq(unit.packets, 1)));
          decr[f] = or_(decr[f], and_(rs, or_(unit.narrow, done)));
          step_counter(unit.packets, unit.rq, rs);
          b.update(unit.whole, b.select(done, bit(0), or_(unit.whole, unit.fs)));
        }
      }
      if (p.id_bits) {
        auto freed_id = a.data[burst_field_index(true, word, "id")];
        if (b.ir.values.at(freed_id.index).width > p.id_bits)
          freed_id = b.slice(freed_id, 0, p.id_bits);
        freed_key[f] = b.concat(bit(1 - f), freed_id);
      } else {
        freed_key[f] = bit(1 - f);
      }
    }
    b.update(p.count, stepped(stepped(p.count, p.incr, decr[0]), bit(0), decr[1]));
    bind("dep/" + id + "/return.release_write", decr[0]);
    bind("dep/" + id + "/return.release_read", decr[1]);
    for (unsigned d = 0; d < decr.size(); ++d)
      bind(id + "/request.pool_release" + decimal(d), decr[d]);
    if (p.id_count.empty())
      return;
    auto known = bit(0);
    for (std::size_t e = 0; e < p.id_count.size(); ++e)
      known = or_(known,
                  and_(not_(eq(p.id_count[e], 0)), b.binary(Op::Equal, p.id_key[e], p.start_key)));
    auto earlier = bit(0);
    for (std::size_t e = 0; e < p.id_count.size(); ++e) {
      const auto used = not_(eq(p.id_count[e], 0));
      const auto take = and_(not_(known), and_(not_(used), not_(earlier)));
      earlier = or_(earlier, not_(used));
      const auto up =
          and_(p.incr, or_(and_(used, b.binary(Op::Equal, p.id_key[e], p.start_key)), take));
      auto down = bit(0);
      for (unsigned f = 0; f < 2; ++f)
        down = or_(down, and_(decr[f], and_(used, b.binary(Op::Equal, p.id_key[e], freed_key[f]))));
      step_counter(p.id_count[e], up, down);
      b.update(p.id_key[e], b.select(and_(p.incr, take), p.start_key, p.id_key[e]));
    }
  }
  Channel rejoin_responses(const std::array<Channel, 2> &faces, unsigned first, unsigned last,
                           std::vector<ValueId> &states, std::array<ValueId, 2> *picked) {
    using enum beat_stage::ResponsePhase;
    const auto &[w, r] = faces;
    const auto sink = like(w);
    const auto phase = b.state(3, clock, reset);
    states.push_back(phase);
    const auto free_read =
        and_(r.valid, not_(and_(eq(phase, ReadBoundary), and_(w.valid, r.data[first]))));
    const auto read = b.select(eq(phase, WriteResponse), bit(0),
                               or_(beat_stage::read_owned(b, phase), free_read));
    drive(sink.valid, b.select(read, r.valid, w.valid));
    for (std::size_t f = 0; f < sink.data.size(); ++f)
      drive(sink.data[f], b.select(read, r.data[f], w.data[f]));
    drive(r.ready, and_(read, sink.ready));
    drive(w.ready, and_(not_(read), sink.ready));
    if (picked)
      *picked = {and_(not_(read), w.valid), and_(read, r.valid)};
    const auto r_moves = transfer(r);
    const auto code = [&](beat_stage::ResponsePhase p) { return b.constant(3, p); };
    const auto reading = b.select(
        r_moves, b.select(r.data[last], code(ReadBoundary), code(ReadTransfer)), code(ReadPacket));
    const auto writing =
        b.select(w.valid, b.select(sink.ready, code(Available), code(WriteResponse)),
                 b.select(eq(phase, WriteResponse), phase, code(Available)));
    b.update(phase, b.select(read, reading, writing));
    return sink;
  }
  // Joined outlets can share ready when only one face is offered.
  Channel joined_responses(const std::array<Channel, 2> &faces, bool read_first,
                           std::optional<ValueId> read_owner = std::nullopt,
                           std::optional<ValueId> cut = std::nullopt) {
    const auto &[w, r] = faces;
    const auto sink = like(w);
    // With two pending faces, B goes first at a packet boundary. A selected read keeps
    // the path through stalls and gaps until its last fragment or segment end transfers.
    const auto write = read_owner ? and_(w.valid, not_(*read_owner)) : w.valid;
    const auto read = read_owner ? not_(write) : r.valid;
    drive(sink.valid, or_(write, r.valid));
    for (std::size_t f = 0; f < sink.data.size(); ++f)
      drive(sink.data[f], b.select(read, r.data[f], w.data[f]));
    drive(r.ready, read_owner ? and_(read, sink.ready) : sink.ready);
    // Behind a merge with several reads a stored word's beats may leave while the outlet shows a B.
    drive(w.ready, read_owner   ? and_(write, sink.ready)
                   : read_first ? and_(sink.ready, not_(read))
                                : sink.ready);
    if (read_owner) {
      auto end = r.data[endpoint_field_index(true, "last")];
      if (cut)
        end = or_(end, *cut);
      const auto pending = and_(read, or_(*read_owner, r.valid));
      b.update(*read_owner, and_(pending, not_(and_(transfer(r), end))));
    }
    return sink;
  }
  struct ImportedEndpoint {
    std::map<std::string, ValueId> states; // component binding key -> imported state
    std::map<std::string, ValueId> axi;    // axi signal -> composition port value
    std::map<std::string, ValueId> bound;  // component binding key -> imported value
  };
  // Imports one component: its clock and reset inputs take the current domain's, every other
  // input reads input(port), output(port, value) places every driver, and the component bindings
  // surface under prefix.
  template <typename Input, typename Output>
  void import_component(const NodeHardware &component, const std::string &prefix,
                        ImportedEndpoint &result, Input input, Output output) {
    const Builder::Step step(b, "component/" + prefix.substr(0, prefix.find_last_not_of('/') + 1));
    IrComponent imported(b, component.ir);
    for (std::size_t i = 0; i < component.ir.values.size(); ++i) {
      const auto &v = component.ir.values[i];
      if (v.op != Op::Input)
        continue;
      const auto &port = component.ir.ports[v.input_port.index];
      imported.replace(ValueId{i}, port.signal == "clock"     ? component_clock(port)
                                   : port.signal == "reset_n" ? reset
                                                              : input(port));
    }
    for (const auto &driver : component.ir.drivers)
      output(component.ir.ports[driver.port.index], imported.get(driver.value));
    for (const auto &[key, id] : component.bindings) {
      if (key.starts_with("sva/"))
        continue;
      const auto value = imported.get(id);
      bind(prefix + key, value);
      result.bound[key] = value;
      if (component.ir.values.at(id.index).op == Op::State)
        result.states[key] = value;
    }
    imported.finish();
    // Verification aliases of existing logic do not define new storage or affect import order.
    for (auto it = component.bindings.lower_bound("sva/");
         it != component.bindings.end() && it->first.starts_with("sva/"); ++it)
      bind(prefix + it->first.substr(4), imported.get(it->second));
  }
  ValueId component_clock(const Port &port) const {
    return port.endpoint == "domain:root" ? root_clock(b.ir, clock) : clock;
  }
  // Import one planned adapter instance and splice its wide/narrow fragment
  // channels. The upstream channel is the wide side of a serializer and the
  // narrow side of a deserializer.
  // Whether a request run of whole beats may join at a deserializer (width_adapter.hpp): its
  // destination takes runs of several beats, a Lite INCR write fills its word, or the beats are
  // as wide as the destination's word. None when every destination takes them.
  std::optional<ValueId> merge_gate(const Channel &narrow, unsigned word) {
    const auto merged = upsize_targets(out.plan);
    std::vector<std::tuple<unsigned, unsigned, bool>> limited; // index, word bytes, Lite
    unsigned index = 0;
    for (const auto &t : out.plan.targets)
      for (unsigned f = 0; f < t.flows; ++f, ++index)
        if (const auto bytes = endpoint_word(out.plan, t.name);
            bytes > 4 && !merged.contains(t.name))
          limited.emplace_back(index, bytes, t.protocol == Protocol::Axi4Lite);
    if (limited.empty())
      return std::nullopt;
    const auto size = narrow.data.at(burst_field_index(false, word, "size"));
    const bool routed = out.plan.target_bits > 0;
    auto gate = bit(1);
    for (const auto &[d, bytes, lite] : limited) {
      // Beats as wide as the word: size >= log2(bytes).
      auto wide = not_(b.binary(Op::UnsignedLess, size,
                                b.constant(3, static_cast<unsigned>(std::countr_zero(bytes)))));
      if (lite)
        wide = or_(wide, and_(narrow.data.at(burst_field_index(false, word, "write")),
                              eq(narrow.data.at(burst_field_index(false, word, "burst")), 1)));
      auto here = routed ? eq(narrow.data.at(burst_field_index(false, word, "target")), d) : bit(1);
      gate = and_(gate, or_(not_(here), wide));
    }
    return gate;
  }
  void import_adapter(const StagePlan &spec, const Channel &up, const Channel &down) {
    const Builder::Step step(b, "adapter/" + spec.name);
    const bool response = spec.response;
    const auto narrow = spec.serializer ? down : up, wide = spec.serializer ? up : down;
    name_channel("adapter/" + spec.name + "/" + (spec.serializer ? "in" : "out"), wide,
                 std::pair{response, spec.wide_bytes});
    name_channel("adapter/" + spec.name + "/" + (spec.serializer ? "out" : "in"), narrow,
                 std::pair{response, spec.narrow_bytes});
    WidthAdapterParameters parameters{spec.wide_bytes, spec.narrow_bytes, response,
                                      out.plan.source_bits, burst_profile()};
    std::optional<ValueId> gate;
    if (!response && !spec.serializer)
      gate = merge_gate(up, spec.narrow_bytes);
    parameters.merge_gate = gate.has_value();
    // A wide or narrow face signal: valid, ready or a fragment field at that side's word.
    auto face = [&](const Port &port) -> const ValueId & {
      const bool wide = port.endpoint == "wide";
      const Channel &ch = wide == spec.serializer ? up : down;
      if (port.signal == "merge")
        return gate.value();
      if (port.signal == "valid")
        return ch.valid;
      if (port.signal == "ready")
        return ch.ready;
      return ch.data.at(
          burst_field_index(response, wide ? spec.wide_bytes : spec.narrow_bytes, port.signal));
    };
    ImportedEndpoint imported;
    import_component(
        admitted(spec.serializer ? lower_width_serializer(parameters)
                                 : lower_width_deserializer(parameters)),
        spec.name + "/", imported,
        [&](const Port &port) {
          if (port.endpoint != "wide" && port.endpoint != "narrow")
            throw std::logic_error("Unconnected adapter input " + port.name);
          return face(port);
        },
        [&](const Port &port, ValueId value) { drive(face(port), value); });
    CrossStorageBinding record{spec.name, clock, {}, {}, {}, {}};
    for (const auto &[key, id] : imported.states)
      (key.find(".control.") != std::string::npos || key.find(".lane_") != std::string::npos
           ? record.payload
           : record.control)
          .push_back(id);
    record.acquire =
        out.bindings.at(spec.name + (spec.serializer ? "/ser.accept" : "/des.low_accept"));
    record.release =
        out.bindings.at(spec.name + (spec.serializer ? "/ser.wide_accept" : "/des.wide_accept"));
    bind("dep/" + spec.name + ".input.ready", up.ready);
    bind("dep/" + spec.name + ".output.ready", down.ready);
    bind("dep/" + spec.name + ".input.valid", up.valid);
    bind("dep/" + spec.name + ".output.valid", down.valid);
    out.storage.push_back(std::move(record));
  }
  // One link: its stages in data flow order, each on its own domain's clock; a link without
  // stages passes the channel through unchanged. A stage is in the sender's gate region, or the
  // receiver's from the crossing on and for the receiver chain and pipe; a pipe holds a word
  // while a slot is full. An ungated pipe stays outside that region and wakes it at its output.
  // With link parity, a generator at the link start and after each adapter, and a checker before
  // each adapter and at the link end, bound under parity/<link>/<segment>.
  Channel lower_link(const LinkPlan &link, Channel current) {
    bind("view/link/" + link.name + ".in.valid", current.valid);
    bind("view/link/" + link.name + ".in.ready", current.ready);
    const bool parity = out.plan.link_parity.enabled();
    unsigned segment = 0;
    const auto segment_id = [&] { return "parity/" + link.name + "/" + decimal(segment); };
    // Whether every path of the segment from stage `from` passes a slot: an unbypassed forward
    // slot or an asynchronous crossing FIFO.
    const auto registered = [&](std::size_t from) {
      for (auto i = from; i < link.stages.size(); ++i) {
        const auto &s = link.stages[i];
        if (s.kind == StageKind::Adapter)
          return false;
        if (s.kind == StageKind::Pipe && s.pipe.forward_stage() && s.pipe.bypass_port.empty())
          return true;
        const auto cut = std::ranges::find(out.plan.cuts, s.name, &ClockCut::name);
        if (s.kind == StageKind::Crossing && cut != out.plan.cuts.end() &&
            std::holds_alternative<AsyncClockCut>(cut->options))
          return true;
      }
      return false;
    };
    bool kept = !registered(0);
    // The word of the channel between stages.
    unsigned at_word = link.from_bytes;
    if (parity)
      current = launch_parity(segment_id(), current, link.from_bytes, link.response, kept);
    for (std::size_t at = 0; at < link.stages.size(); ++at) {
      const auto &stage = link.stages[at];
      if (stage.kind == StageKind::Crossing) {
        current = cross_fragment(stage.name, link.crossing_bytes(), current, {link.from, link.to});
        at_word = link.crossing_bytes();
        continue;
      }
      const auto &owner = stage.receiver ? link.to : link.from;
      auto *r = region(owner);
      if (parity && stage.kind == StageKind::Adapter) {
        const auto word = stage.serializer ? stage.wide_bytes : stage.narrow_bytes;
        current = check_parity(segment_id(), current, word, stage.response, stage.domain);
        out.parity_checks.push_back({segment_id(), link.name, stage.domain, true, word, kept});
        ++segment;
      }
      const auto first = b.ir.states.size();
      const bool ungated = stage.kind == StageKind::Pipe && stage.pipe.ungated;
      if (!ungated)
        consume(r, owner, current.valid);
      std::tie(clock, reset) = domains.at(stage.domain);
      if (stage.kind == StageKind::Pipe) {
        current = pipeline(stage.name, current, stage.pipe, stage.response, at_word);
        if (ungated)
          consume(r, owner, current.valid);
        else
          for (auto q : r ? out.storage.back().control : std::vector<ValueId>{})
            r->idle.push_back(not_(q));
      } else {
        Channel next = channel(burst_fragment_widths(
            stage.response, stage.serializer ? stage.narrow_bytes : stage.wide_bytes));
        import_adapter(stage, current, next);
        // A serializer passes its input's inherited level on; a deserializer drives an inherited
        // level while its output is valid, from its input's inherited level and output head.
        if (current.inherited_level)
          next.inherited_level =
              stage.serializer ? *current.inherited_level
                               : or_(masked(*current.inherited_level, next.valid),
                                     head_inherited_level(next.valid, next.data, stage.response));
        current = next;
        at_word = stage.serializer ? stage.narrow_bytes : stage.wide_bytes;
        kept = !registered(at + 1);
        if (parity)
          current = launch_parity(segment_id(), current,
                                  stage.serializer ? stage.narrow_bytes : stage.wide_bytes,
                                  stage.response, kept);
      }
      if (r && !ungated)
        r->claim(b, first);
      producers[current.valid.index] = owner;
    }
    if (parity) {
      current = check_parity(segment_id(), current, link.to_bytes, link.response, link.to_domain);
      out.parity_checks.push_back(
          {segment_id(), link.name, link.to_domain, false, link.to_bytes, kept});
    }
    bind("view/link/" + link.name + ".out.valid", current.valid);
    bind("view/link/" + link.name + ".out.ready", current.ready);
    return current;
  }

  // ---------------- AXI4 burst attachment ----------------
  // The burst profile's transport fragment layout (the burst control bundle
  // rides the adapter replication discipline; packet transport keys occupation
  // on the last marker, found by name).
  BurstProfile burst_profile() const { return transport_burst(out.plan); }
  std::vector<unsigned> burst_fragment_widths(bool response, unsigned word_bytes) {
    std::vector<unsigned> widths;
    for (const auto &[name, width] :
         fragment_fields(response, word_bytes, out.plan.source_bits, burst_profile()))
      widths.push_back(width);
    return widths;
  }
  unsigned burst_field_index(bool response, unsigned word_bytes, const std::string &name) {
    const auto fields =
        fragment_fields(response, word_bytes, out.plan.source_bits, burst_profile());
    const auto it = std::ranges::find(fields, name, &std::pair<std::string, unsigned>::first);
    if (it == fields.end())
      throw std::logic_error("A burst fragment layout lacks the field " + name);
    return static_cast<unsigned>(it - fields.begin());
  }
  // Import one initiator/target endpoint component. The AXI face becomes composition
  // ports named <port_prefix><signal>; the Weft faces splice into the given
  // endpoint-layout channels (valid/data driven by the request-producing side,
  // ready by the consuming side). Component bindings surface under
  // <prefix><key> and imported state words are collected for the caller's
  // storage records.
  struct BackwardPipeHook {
    std::string place;
    ValueId extra_load{}, select_override{};
    std::map<std::string, ValueId> values;
  };
  ImportedEndpoint import_endpoint(
      const NodeHardware &component, const std::string &prefix, const std::string &port_prefix,
      const std::string &port_endpoint, std::map<std::string, Channel *> faces,
      const std::map<std::string, unsigned> &port_widths = {},
      const std::map<std::string, ValueId> &hints = {}, const std::vector<EndpointPipe> &pipes = {},
      const std::optional<BackwardPipeHook> &pipe_hook = std::nullopt) {
    // External protocol ports may be narrower than the component's: inputs
    // zero-extend, outputs truncate, and width zero removes the port (inputs
    // then read zero).
    const auto narrowed = [&](const Port &port) -> std::optional<unsigned> {
      const auto it = port_widths.find(port.signal);
      if (it == port_widths.end() || it->second >= port.width)
        return std::nullopt;
      return it->second;
    };
    auto field_of = [&](const std::string &endpoint, const std::string &signal) -> ValueId & {
      Channel *ch = faces.at(endpoint);
      if (signal == "valid")
        return ch->valid;
      if (signal == "ready")
        return ch->ready;
      return ch->data.at(
          endpoint_field_index(!endpoint.ends_with("wreq") && !endpoint.ends_with("rreq"), signal));
    };
    const auto external = [](const Port &port) {
      return port.endpoint == "axi" || port.endpoint == "ahb" || port.endpoint == "apb" ||
             port.endpoint == "axil" || port.endpoint == "wb" || port.endpoint == "tl";
    };
    ImportedEndpoint result;
    // Pipes on the AXI channels aw, w, ar, r and b between the ports and the component (into
    // an initiator, out of an outlet), fields in the component's port order. Per piped signal:
    // the pipe side its source (the port of a component input, else the component) drives, and
    // the side its sink reads.
    std::map<std::string, std::pair<ValueId, ValueId>> through;
    for (const auto &pipe : pipes)
      if (const auto place = pipe_place(pipe); socket_channel(place)) {
        const auto fields = channel_fields(component, place);
        std::vector<unsigned> widths;
        std::ranges::transform(fields, std::back_inserter(widths), &Port::width);
        const auto up = channel(widths);
        std::optional<BackwardStoreOverride> override_spec;
        if (pipe_hook && pipe_hook->place == place) {
          BackwardStoreOverride spec{pipe_hook->extra_load, std::vector<ValueId>(fields.size())};
          for (std::size_t k = 0; k < fields.size(); ++k)
            if (const auto it = pipe_hook->values.find(fields[k].signal);
                it != pipe_hook->values.end())
              spec.values[k] = b.select(pipe_hook->select_override, it->second, up.data[k]);
          override_spec = std::move(spec);
        }
        const auto down = pipeline(pipe.name, up, pipe.mode, false, std::nullopt, override_spec);
        if (override_spec) {
          const auto &saved = out.storage.back().payload;
          for (std::size_t k = 0; k < fields.size() && k < saved.size(); ++k)
            if (pipe_hook->values.contains(fields[k].signal))
              result.bound["pipe_" + std::string(place) + "_" + fields[k].signal] = saved[k];
        }
        for (std::size_t k = 0; k < fields.size(); ++k)
          through[fields[k].signal] = {up.data[k], down.data[k]};
        through[std::string(place) + "valid"] = {up.valid, down.valid};
        through[std::string(place) + "ready"] = {down.ready, up.ready};
      }
    auto input = [&](const Port &port) {
      if (external(port)) {
        ValueId value;
        if (const auto width = narrowed(port)) {
          value = b.constant(port.width, 0);
          if (*width)
            value = b.unary(Op::ZeroExtend,
                            b.input(port_prefix + port.signal, *width, port_endpoint, port.signal),
                            port.width);
        } else
          value = b.input(port_prefix + port.signal, port.width, port_endpoint, port.signal);
        result.axi[port.signal] = value;
        if (const auto it = through.find(port.signal); it != through.end()) {
          drive(it->second.first, value);
          return it->second.second;
        }
        return value;
      }
      // Sideband signals of a neighbouring component (the bounded packet
      // splitter reads the initiator's descriptor AxLOCK).
      if (port.endpoint == "hint")
        return hints.at(port.signal);
      if (faces.contains(port.endpoint))
        return field_of(port.endpoint, port.signal);
      throw std::logic_error("Unconnected endpoint input " + port.name);
    };
    auto output = [&](const Port &port, ValueId value) {
      if (external(port)) {
        if (const auto it = through.find(port.signal); it != through.end()) {
          drive(it->second.first, value);
          value = it->second.second;
        }
        // A removed output stays available internally for bindings.
        result.axi[port.signal] = value;
        if (const auto width = narrowed(port); !width)
          b.output(port_prefix + port.signal, value, port_endpoint, port.signal);
        else if (*width)
          b.output(port_prefix + port.signal, b.slice(value, 0, *width), port_endpoint,
                   port.signal);
      } else if (port.endpoint == "hint") {
        // A producer-owned request sideband is consumed only by its neighbour.
        result.bound[port.signal] = value;
        bind(prefix + "hint." + port.signal, value);
      } else if (port.endpoint == "status") {
        // Status outputs leave the composition as target ports.
        b.output(port_prefix + port.signal, value, port_endpoint, port.signal);
      } else if (faces.contains(port.endpoint)) {
        drive(field_of(port.endpoint, port.signal), value);
      } else
        throw std::logic_error("Unconnected endpoint output " + port.name);
    };
    import_component(component, prefix, result, input, output);
    return result;
  }
  // Endpoint-layout field tables for the initiator/target components' Weft faces.
  std::vector<std::pair<std::string, unsigned>> endpoint_request_fields;
  std::vector<std::pair<std::string, unsigned>> endpoint_response_fields;
  unsigned endpoint_field_index(bool response, const std::string &name) {
    const auto &fields = response ? endpoint_response_fields : endpoint_request_fields;
    const auto it = std::ranges::find(fields, name, &std::pair<std::string, unsigned>::first);
    if (it == fields.end())
      throw std::logic_error("Unknown endpoint field " + name);
    return static_cast<unsigned>(it - fields.begin());
  }
  // A request run's start in its word of `word_bytes` (width_adapter.hpp request runs), `bits`
  // wide: the address modulo the word.
  ValueId run_start(ValueId address, unsigned word_bytes, unsigned bits) {
    const auto low = b.slice(address, 0, static_cast<unsigned>(std::countr_zero(word_bytes)));
    return bits == b.ir.values.at(low.index).width ? low : b.unary(Op::ZeroExtend, low, bits);
  }
  // Bitwise difference (exclusive or) of two equal-width values.
  ValueId differ(ValueId a, ValueId c) {
    const auto w = b.ir.values.at(a.index).width;
    return and_(or_(a, c), b.unary(Op::BitNot, and_(a, c), w));
  }
  // The last byte of a run's first beat in a word of 2^bits bytes: address | 2^size - 1.
  ValueId first_beat_last(ValueId address, ValueId size, unsigned bits) {
    // Bit i: the address bit, or set below the beat size; bit 0 first, each next one above.
    auto last = or_(b.slice(address, 0, 1), b.binary(Op::UnsignedLess, b.constant(3, 0), size));
    for (unsigned i = 1; i < bits; ++i)
      last = b.concat(
          or_(b.slice(address, i, 1), b.binary(Op::UnsignedLess, b.constant(3, i), size)), last);
    return last;
  }
  // A run's wrap_end (width_adapter.hpp request runs): the source's mark (message.hpp point 4),
  // whose address bits reach bit 14, while the joins read the transport's `address_bits` (at least
  // 12): a set length bit j whose address bit size + j lies above them clears it.
  ValueId wrap_end(const Channel &ep, unsigned address_bits) {
    auto mark = ep.data[endpoint_field_index(false, "wrap_end")];
    const auto length = ep.data[endpoint_field_index(false, "length")];
    const auto size = ep.data[endpoint_field_index(false, "size")];
    for (unsigned j = address_bits - 7; j < b.ir.values.at(length.index).width; ++j) {
      const auto above =
          j >= address_bits
              ? bit(1)
              : not_(b.binary(Op::UnsignedLess, size, b.constant(3, address_bits - j)));
      mark = and_(mark, not_(and_(b.slice(length, j, 1), above)));
    }
    return mark;
  }
  // Frame one endpoint-layout channel into the transport layout at the
  // endpoint word: field-for-field aliases, the source identity stamped with
  // the flow constant on requests, the wide payload split into 32-bit lanes.
  // The address keeps its low transport bits, the raw start its page offset, and a request
  // takes the target index `target` (message.hpp point 16).
  Channel frame_burst(bool response, const Channel &ep, std::optional<ValueId> flow,
                      std::optional<unsigned> word_bytes = std::nullopt,
                      std::optional<ValueId> path = std::nullopt,
                      std::optional<ValueId> target = std::nullopt, unsigned beat_floor = 0,
                      std::optional<ValueId> level = std::nullopt,
                      std::optional<ValueId> cut = std::nullopt,
                      std::optional<ValueId> run_end_mark = std::nullopt) {
    const auto word = word_bytes.value_or(out.plan.burst_data_bits / 8);
    Channel tr = channel(burst_fragment_widths(response, word));
    drive(tr.valid, ep.valid);
    drive(ep.ready, tr.ready);
    const auto fields = fragment_fields(response, word, out.plan.source_bits, burst_profile());
    ValueId run_end{};
    for (std::size_t i = 0; i < fields.size(); ++i) {
      const auto &[name, width] = fields[i];
      if (name == "source" && flow) {
        drive(tr.data[i], *flow);
        continue;
      }
      // The route path is stamped at the network entry (message.hpp point 14).
      if (name == "path") {
        if (!path)
          throw std::logic_error("A route path field without its stamp");
        drive(tr.data[i], *path);
        continue;
      }
      if (name == "target") {
        drive(tr.data[i], target.value());
        continue;
      }
      // A response segment's end (message.hpp point 17): an interleaving target's, else none.
      if (name == "cut") {
        drive(tr.data[i], cut.value_or(bit(0)));
        continue;
      }
      if (name == "reach") {
        // The run's last byte in the word (message.hpp point 18): one beat of 2^size bytes.
        const auto ep_count = ep.data[endpoint_field_index(response, "count")];
        const auto wide = b.ir.values.at(ep_count.index).width <= width
                              ? b.unary(Op::ZeroExtend, ep_count, width + 1)
                              : b.slice(ep_count, 0, width + 1);
        const auto low = b.slice(ep.data[endpoint_field_index(response, "address")], 0, width);
        drive(tr.data[i],
              or_(low, b.slice(b.binary(Op::Subtract, wide, b.constant(width + 1, 1)), 0, width)));
        continue;
      }
      if (name == "wrap_end" && response) {
        drive(tr.data[i], run_end_mark.value_or(bit(1)));
        continue;
      }
      // The transport level (message.hpp point 15): the stamp, else the endpoint's (a mapped
      // source's), else zero; a packet leaves its source unmarked as an upgrade packet.
      const auto &ep_fields = response ? endpoint_response_fields : endpoint_request_fields;
      const auto on_ep = [&] {
        return std::ranges::find(ep_fields, name, &std::pair<std::string, unsigned>::first) !=
               ep_fields.end();
      };
      if ((name == "level" && (level || !on_ep())) || name == "upgrade") {
        drive(tr.data[i], name == "level" && level ? *level : b.constant(width, 0));
        continue;
      }
      if (name == "address" || name == "start_offset") {
        const auto whole =
            ep.data[endpoint_field_index(response, name == "address" ? name : "start_address")];
        drive(tr.data[i],
              b.ir.values.at(whole.index).width == width ? whole : b.slice(whole, 0, width));
        continue;
      }
      // A payload or strobe lane, sliced at the same lane index in each field.
      if (const bool data = name.starts_with("data"); data || name.starts_with("be")) {
        const bool user = name.starts_with("data_user");
        const unsigned lane = std::stoul(name.substr(user ? 9 : data ? 4 : 2));
        auto whole = ep.data[endpoint_field_index(response, user   ? "data_user"
                                                            : data ? "data"
                                                                   : "be")];
        drive(tr.data[i], width == b.ir.values.at(whole.index).width
                              ? whole
                              : b.slice(whole, lane * width, width));
        continue;
      }
      if (name.starts_with("granules")) {
        const unsigned group = std::stoul(name.substr(8));
        auto whole = ep.data[endpoint_field_index(response, "granules")];
        drive(tr.data[i], width == b.ir.values.at(whole.index).width
                              ? whole
                              : b.slice(whole, group * width, width));
        continue;
      }
      if (name == "count") {
        // A narrower endpoint occupancy widens to the composition's.
        auto ep_count = ep.data[endpoint_field_index(response, "count")];
        drive(tr.data[i], b.ir.values.at(ep_count.index).width == width
                              ? ep_count
                              : b.unary(Op::ZeroExtend, ep_count, width));
        continue;
      }
      if (name == "extent") {
        // A request run's last byte in the word (width_adapter.hpp request runs): the last byte of
        // its first beat for single beats (message.hpp points 3 and 4: an aligned beat of 2^size
        // bytes; extent zero), else its start plus its bytes less one, modulo the word (a run
        // never leaves its word). Its extent has no bit below `beat_floor`: every run is a single
        // beat or whole beats of at least 2^beat_floor bytes.
        const auto first = first_beat_last(ep.data[endpoint_field_index(response, "address")],
                                           ep.data[endpoint_field_index(response, "size")], width);
        run_end = first;
        if (beat_floor >= width) {
          drive(tr.data[i], b.constant(width, 0));
          continue;
        }
        const auto count = b.slice(ep.data[endpoint_field_index(response, "count")], 0, width);
        const auto start =
            run_start(ep.data[endpoint_field_index(response, "address")], word, width);
        const auto less_one = b.binary(Op::Subtract, count, b.constant(width, 1));
        run_end = b.unary(
            Op::BitNot, b.binary(Op::Subtract, b.unary(Op::BitNot, start, width), less_one), width);
        const auto extent = differ(first, run_end);
        drive(tr.data[i], beat_floor ? b.concat(b.slice(extent, beat_floor, width - beat_floor),
                                                b.constant(beat_floor, 0))
                                     : extent);
        continue;
      }
      if (name == "ends") {
        // Whether the run ends at the word's last byte ("extent" precedes it).
        drive(tr.data[i], eq(run_end, static_cast<unsigned>(word - 1)));
        continue;
      }
      if (name == "wrap_end") {
        drive(tr.data[i], wrap_end(ep, b.ir.values.at(tr.data[0].index).width));
        continue;
      }
      drive(tr.data[i], ep.data[endpoint_field_index(response, name)]);
    }
    return tr;
  }
  // Deframe one transport channel into an existing endpoint-layout channel:
  // the lanes join into the wide payload, the remaining fields alias. Deframing
  // happens only at the endpoint word boundary (after the adapter chain). The
  // address takes the global bits above the transport's from `span` (zero
  // without), and the raw start joins its low offset to the address above it.
  void deframe_burst_into(bool response, const Channel &tr, const Channel &ep, unsigned word_bytes,
                          std::uint64_t span = 0) {
    if (word_bytes * 8 !=
        b.ir.values.at(ep.data[endpoint_field_index(response, "data")].index).width)
      throw std::logic_error("Burst deframing happens at the endpoint word");
    drive(ep.valid, tr.valid);
    drive(tr.ready, ep.ready);
    auto tr_field = [&](const std::string &name) {
      return tr.data.at(burst_field_index(response, word_bytes, name));
    };
    const unsigned lanes = word_bytes / 4;
    const auto &ep_fields = response ? endpoint_response_fields : endpoint_request_fields;
    const auto address = tr_field("address");
    const auto low = b.ir.values.at(address.index).width;
    const auto global =
        b.ir.values.at(ep.data[endpoint_field_index(response, "address")].index).width;
    const auto whole =
        low == global ? address : b.concat(b.constant(global - low, span >> low), address);
    for (std::size_t i = 0; i < ep_fields.size(); ++i) {
      const auto &name = ep_fields[i].first;
      if (name == "address") {
        drive(ep.data[i], whole);
        continue;
      }
      if (name == "start_address") {
        const auto offset = tr_field("start_offset");
        const auto bits = b.ir.values.at(offset.index).width;
        drive(ep.data[i], b.concat(b.slice(whole, bits, global - bits), offset));
        continue;
      }
      if (name == "data" || name == "data_user" || name == "be") {
        ValueId joined = tr_field(name + "0");
        for (unsigned lane = 1; lane < lanes; ++lane)
          joined = b.concat(tr_field(name + decimal(lane)), joined);
        drive(ep.data[i], joined);
        continue;
      }
      if (name == "granules") {
        const unsigned count = tag_granule_count(word_bytes);
        ValueId joined = tr_field("granules0");
        for (unsigned g = 1; g < count; ++g)
          joined = b.concat(tr_field("granules" + decimal(g)), joined);
        drive(ep.data[i], joined);
        continue;
      }
      if (name == "count") {
        // The endpoint word bounds the occupancy, so the dropped upper bits
        // are zero: a burst reaching a target is never wider than its word
        // (the source width clamp narrows AxSIZE to every narrower target
        // first; dedicated outlets see beats no wider than their word), and a
        // response reaching a source carries that source's own AxSIZE (the
        // target upsize answers merged bursts in the source's terms). The
        // wide benches check the delivered AxSIZE, strobes and data per beat.
        // A request run's bytes are its reach (its first beat's last byte and its extent) less its
        // start, plus one.
        // A response's count field holds its reach (message.hpp point 18).
        auto count = response ? tr_field("reach") : tr_field("extent");
        if (!response) {
          const auto width = b.ir.values.at(count.index).width + 1;
          const auto reach = differ(first_beat_last(address, tr_field("size"), width - 1), count);
          const auto end = b.unary(Op::ZeroExtend, reach, width);
          const auto all = b.constant(width, (std::uint64_t{1} << width) - 1); // minus one
          count = b.binary(Op::Subtract, b.binary(Op::Subtract, end, all),
                           run_start(address, word_bytes, width));
        }
        const auto bits = b.ir.values.at(ep.data[i].index).width,
                   have = b.ir.values.at(count.index).width;
        drive(ep.data[i], have == bits  ? count
                          : have > bits ? b.slice(count, 0, bits)
                                        : b.unary(Op::ZeroExtend, count, bits));
        continue;
      }
      drive(ep.data[i], tr_field(name));
    }
  }
};
// Resolve composition wires into the canonical order (see canonicalize): the
// numbering follows the structure, not the order the composition ran in. The
// storage records are hardware: the plan accounts their words as resource
// capacity. The bindings (in key order) only keep their
// logic for verification, witnesses and benches, except the crossing faces
// and admission anchors the artifact map publishes, which are hardware too.
Status order_exchange_ir(ExchangeHardware &h) {
  std::vector<ValueId> kept, observed;
  std::vector<std::pair<std::string, const CrossStorageBinding *>> stores;
  stores.reserve(h.storage.size());
  auto canonical_key = [](std::string order) {
    if (order.starts_with("source/")) {
      const auto slash = order.find('/', std::string_view("source/").size());
      if (slash != std::string::npos) {
        const auto tail = std::string_view(order).substr(slash + 1);
        // Fixed ordering convention for per-source storage and bindings: shaper
        // first, pipes and read state next, marker state after read state, then
        // remaining source state.
        const bool is_marker = tail == "marker" || tail.starts_with("marker.");
        const char *bucket = tail == "shaper"                        ? "0/"
                             : is_marker                             ? "2/"
                             : (!tail.empty() && tail.front() < 's') ? "1/"
                                                                     : "3/";
        order.insert(slash + 1, bucket);
      }
    }
    return order;
  };
  std::ranges::transform(h.storage, std::back_inserter(stores), [&](const auto &store) {
    return std::pair<std::string, const CrossStorageBinding *>{canonical_key(store.resource),
                                                               &store};
  });
  std::ranges::stable_sort(stores, {}, &decltype(stores)::value_type::first);
  for (const auto &[order, s] : stores) {
    kept.push_back(s->clock);
    kept.insert(kept.end(), s->payload.begin(), s->payload.end());
    kept.insert(kept.end(), s->control.begin(), s->control.end());
    kept.push_back(s->acquire);
    kept.push_back(s->release);
  }
  for (const auto &cut : h.plan.cuts)
    for (const auto *face : {"/input.", "/output."})
      for (auto it = h.bindings.lower_bound(cut.name + face);
           it != h.bindings.end() && it->first.starts_with(cut.name + face); ++it)
        kept.push_back(it->second);
  for (const auto &source : names(h.plan.sources))
    for (const auto *anchor :
         {"/wr.route_mapped", "/rr.route_mapped", "/write.route_target", "/read.route_target"})
      if (const auto it = h.bindings.find("source/" + source + anchor); it != h.bindings.end())
        kept.push_back(it->second);
  std::vector<std::pair<std::string, ValueId>> obs;
  obs.reserve(h.bindings.size());
  for (const auto &[key, id] : h.bindings)
    obs.emplace_back(canonical_key(key), id);
  std::ranges::stable_sort(obs, {}, &decltype(obs)::value_type::first);
  for (const auto &[key, id] : obs)
    observed.push_back(id);
  const auto mapped = canonicalize(h.ir, kept, observed);
  if (mapped.empty())
    return Status::failure(error("NCL_EXCHANGE_COMBINATIONAL_CYCLE", "exchange.hardware",
                                 "Composition has a combinational cycle"));
  auto remap = [&](ValueId &id) { id.index = mapped[id.index]; };
  for (auto &[key, id] : h.bindings)
    remap(id);
  for (auto &channel : h.channels) {
    remap(channel.valid);
    remap(channel.ready);
    remap(channel.clock);
    remap(channel.reset);
    for (auto &q : channel.data)
      remap(q);
  }
  for (auto &s : h.storage) {
    remap(s.clock);
    remap(s.acquire);
    remap(s.release);
    for (auto &q : s.payload)
      remap(q);
    for (auto &q : s.control)
      remap(q);
  }
  return Status::success({});
}
} // namespace

namespace {
// Resolves the arbiter of every physical switch output with two or more candidates: a per-output
// override, else the common default policy. Candidates take
// hardware indices, here and in the graph outputs, in the order of the configured names of the
// endpoints and nodes they come from, a node before an endpoint of the same name. The capability
// rules judge the overrides.
void plan_arbiters(NetworkPlan &plan) {
  for (auto *graph : plan.exchange.graphs())
    for (auto &o : graph->outputs) {
      const bool response = graph->graph.response;
      std::ranges::sort(o.inputs, {}, [&](const std::string &key) {
        const auto name = plan.label(key);
        return std::pair{name.substr(name.find('/') + 1), key.starts_with("endpoint/")};
      });
      if (o.inputs.size() < 2)
        continue;
      const auto output = (o.endpoint ? "endpoint/" : "node/") + o.output;
      const auto key = graph->scope() + o.node + ">" + output;
      const auto request = plan.output_arbitration.find(key);
      ArbiterPlan a{response, o.node, output,
                    o.inputs, {},     request != plan.output_arbitration.end()};
      a.spec.policy = a.overridden
                          ? request->second.policy
                          : plan.arbitration.choose(static_cast<unsigned>(o.inputs.size()));
      if (a.overridden && a.spec.policy == treadle::Policy::FixedPriority)
        for (const auto &order = request->second.priority; const auto &candidate : o.inputs)
          a.spec.rank.push_back(
              static_cast<unsigned>(std::ranges::find(order, candidate) - order.begin()));
      if (graph->graph.separate_nodes.contains(o.node))
        plan.arbiters.emplace(path_lane(key, true), a);
      plan.arbiters.emplace(key, std::move(a));
    }
}
} // namespace

// The definition checks and the capability rules judge the input; planning only derives and
// asserts its invariants.
Status plan_composition(NetworkPlan &plan) {
  // One row per routing window (MappingPlan).
  for (unsigned i = 0; i < plan.targets.size(); ++i)
    for (unsigned m = 0; m < plan.targets[i].mappings.size(); ++m)
      for (const auto &route : plan.targets[i].mappings[m].routes)
        plan.decode.push_back({route, i, m});
  std::ranges::sort(plan.decode, {},
                    [](const DecodeEntry &e) { return std::pair{e.route.base, e.target}; });
  auto exchange = plan_exchange(plan.exchange.request.graph, plan.exchange.response.graph);
  if (!exchange)
    return Status::failure(exchange.diagnostics());
  // Separate read and write paths: the read graphs share the topology of the write graphs.
  if (plan.exchange.separate()) {
    auto reads =
        plan_exchange(plan.exchange.read_request->graph, plan.exchange.read_response->graph);
    if (!reads)
      return Status::failure(reads.diagnostics());
    exchange.value().read_request = std::move(reads.value().request);
    exchange.value().read_response = std::move(reads.value().response);
  }
  exchange.value().mixed = plan.exchange.mixed;
  plan.exchange = std::move(exchange.value());
  build_route_index(plan);
  plan_arbiters(plan);
  // The route path (message.hpp point 14): request flows and response return paths, where some
  // switch input needs them.
  if (exit_split(plan.exchange.response) || flow_split(plan.exchange.request)) {
    auto widest = std::accumulate(
        plan.sources.begin(), plan.sources.end(), std::size_t{2},
        [](std::size_t most, const SourcePlan &s) { return std::max(most, s.flows.size()); });
    widest = std::accumulate(
        plan.exchange.response.routes.begin(), plan.exchange.response.routes.end(), widest,
        [&](std::size_t most, const SwitchRoute &route) {
          return std::max<std::size_t>(most, return_path(plan.exchange.response, route) + 1);
        });
    plan.burst_path_bits = static_cast<unsigned>(std::bit_width(widest - 1));
  }
  // The request scheduling level (message.hpp point 15) of sources that map their AxQOS, and of
  // targets that drive AxQOS from it.
  plan.burst_level_bits = plan.mapped() || plan.level_targets() ? 3 : 0;
  plan.source_bits = std::max(1U, static_cast<unsigned>(std::bit_width(
                                      static_cast<unsigned>(2 * plan.sources.size() - 1))));
  // The network ID field takes the widest source ID.
  for (const auto &source : plan.sources)
    plan.burst_id_bits = std::max(plan.burst_id_bits, source.id_bits.value_or(0));
  unsigned translation_address_bits = 0;
  for (const auto &source : plan.sources)
    if (source.translation_target)
      translation_address_bits = std::max(translation_address_bits, source.address_bits);
  plan.burst_address_bits =
      std::max({32U, plan.address_bits + plan.plane_bits, translation_address_bits});
  // The transport layout (message.hpp point 14): the widest target span and the target index.
  for (const auto &s : plan.sources)
    if (const auto d = default_target(plan, s.name))
      plan.targets[*d].fallback = true;
  plan.transport_address_bits = 12;
  for (const auto &t : plan.targets) {
    const auto span = transport_span(plan, t);
    plan.transport_address_bits =
        std::max(plan.transport_address_bits, span.keep ? span.keep : plan.burst_address_bits);
  }
  plan.transport_address_bits = std::min(plan.transport_address_bits, plan.burst_address_bits);
  if (plan.observes_miss_address)
    plan.transport_address_bits = plan.burst_address_bits;
  // The request destination index: each target, each flow of a target of several.
  const auto destinations =
      std::accumulate(plan.targets.begin(), plan.targets.end(), 0U,
                      [](unsigned n, const TargetPlan &t) { return n + t.flows; });
  plan.target_bits = static_cast<unsigned>(std::bit_width(destinations - 1));
  plan.exclusive = std::ranges::any_of(
      plan.targets, [](const auto &t) { return t.exclusive.mode != ExclusiveAccess::None; });
  // The response steering tag numbers the bursts in flight of the source with
  // the largest capacity; every capacity one omits it (message.hpp point 12).
  // Known before the width converters, whose merge state holds it.
  const auto widest_capacity = std::accumulate(
      plan.sources.begin(), plan.sources.end(), 1U,
      [](unsigned widest, const SourcePlan &s) { return std::max(widest, s.engine_slots); });
  plan.burst_tag_bits =
      widest_capacity > 1 ? static_cast<unsigned>(std::bit_width(widest_capacity - 1)) : 0U;
  // Atomic transactions add the Weft atomic and pair_tag request fields only when some atomic
  // initiator reaches a target with atomic support (message.hpp point 22).
  plan.atomic = std::ranges::any_of(plan.pairs, [&](const PairPlan &pair) {
    const auto &s = plan.sources[pair.source];
    const auto &t = plan.targets[pair.target];
    return s.atomics() && t.atomic != AtomicAccess::None;
  });
  plan.burst_pair_tag_bits = plan.atomic ? plan.burst_tag_bits : 0U;
  if (plan.per_endpoint) {
    // Per-endpoint widths: every endpoint attaches at its own width and the
    // adapter ladder places each beat by address. A source wider than a
    // window it reaches clamps its bursts to that target's width, including a
    // single-beat AXI4-Lite source.
    for (unsigned si = 0; si < plan.sources.size(); ++si)
      if (reaches_narrower(plan, si))
        plan.sources[si].clamp.emplace();
    // 64- and 128-byte endpoint words widen the ladder-global occupancy.
    for (const auto &source : plan.sources)
      plan.occupancy_bits = std::max(plan.occupancy_bits, burst_count_bits(source.engine_bits));
    for (const auto &target : plan.targets)
      plan.occupancy_bits = std::max(plan.occupancy_bits, burst_count_bits(target.data_bits));
    plan.laddered = true;
  }
  // 64- and 128-byte switch or link words widen the ladder-global occupancy even when all
  // endpoints are narrower than 512 bits.
  for (const auto &node : plan.nodes)
    if (node.word_bytes >= 4 && node.word_bytes <= 128 && std::has_single_bit(node.word_bytes))
      plan.occupancy_bits =
          std::max(plan.occupancy_bits, static_cast<unsigned>(std::bit_width(node.word_bytes)));
  for (const auto &link : plan.links)
    if (link.word && *link.word >= 4 && *link.word <= 128 && std::has_single_bit(*link.word))
      plan.occupancy_bits =
          std::max(plan.occupancy_bits, static_cast<unsigned>(std::bit_width(*link.word)));
  plan.packet_len_bits = network_len_bits(plan);
  require(plan.packet_len_bits, "A target AxLEN carries one beat of every source it serves");
  // The default width of a target ID at a target with several bursts in flight or its own exclusive
  // monitor: the widest source ID, the bits to count the sources, at least the flow and owner bits.
  // Ahead of what reads interleaved_target: a target may interleave through the ID given here.
  for (unsigned ti = 0; ti < plan.targets.size(); ++ti) {
    auto &target = plan.targets[ti];
    if (target.axi_len_bits && !target.id_bits) {
      unsigned width = std::max(whole_target_id_bits(plan, target), least_target_id_bits(target));
      if (target.atomic == AtomicAccess::Target)
        width = std::max(width, plan.route_index.target_id_layouts[ti].bits());
      target.id_bits = width;
    }
  }
  const unsigned ep_word = plan.burst_data_bits / 8;
  plan.laddered =
      plan.laddered ||
      std::ranges::any_of(plan.nodes, [&](const NodePlan &n) { return n.word_bytes != ep_word; }) ||
      std::ranges::any_of(plan.links,
                          [&](const LinkPlan &l) { return l.word.value_or(ep_word) != ep_word; });
  plan_links(plan);
  // A slot-table target keeps its merger when a reaching route changes word width.
  for (const auto &target : upsize_targets(plan)) {
    const auto index = plan.target_index(target);
    if (compact_axi_target(plan.targets[index])) {
      plan.targets[index].fused_merge = true;
      continue;
    }
    // Record the selected merge before sizing its shared WRAP stores.
    auto &bits = plan.targets[index].upsize.emplace();
    bits = axi4_upsize_state_bits(upsize_profile(plan, index));
    require(bits.first && bits.second, "Every upsize merge has state");
  }
  plan.response_runs = std::ranges::any_of(plan.links, [](const LinkPlan &link) {
    return link.response && std::ranges::any_of(link.stages, [](const StagePlan &s) {
             return s.kind == StageKind::Adapter && !s.serializer;
           });
  });
  // A run ends at a segment's end, so an interleaving target needs the marker on them too.
  plan.response_segments =
      std::ranges::any_of(
          plan.targets,
          [](const TargetPlan &t) { return t.tilelink_packet_outlet() && t.outstanding > 1; }) ||
      (std::ranges::any_of(plan.targets,
                           [&](const TargetPlan &t) { return interleaved_target(plan, t); }) &&
       (plan.response_runs ||
        std::ranges::any_of(
            plan.links,
            [](const LinkPlan &l) { return l.response && (l.joins(false) || l.joins(true)); }) ||
        std::ranges::any_of(plan.arbiters, [](const auto &a) { return a.second.response; })));
  for (unsigned si = 0; si < plan.sources.size(); ++si) {
    // AXI4-Lite sources issue single beats: nothing to cut. A packet table below its alignment
    // word is a capability violation and has no splitter.
    const auto profile = packet_profile(plan, si);
    if (plan.sources[si].protocol != Protocol::Axi4Lite &&
        std::ranges::none_of(profile.windows,
                             [](const auto &w) { return w.boundary_bytes < w.align_bytes; }))
      plan.sources[si].packets = axi4_packetizer_state_bits(profile);
  }
  // Outstanding and packet tables are known only once source capacities and packets resolve.
  for (unsigned si = 0; si < plan.sources.size(); ++si)
    if (plan.sources[si].clamp) {
      const auto bits = axi4_width_clamp_state_bits(clamp_profile(plan, si));
      require(bits.first && bits.second, "Every width clamp has state");
      plan.sources[si].clamp = bits;
    }
  plan_endpoint_pipes(plan);
  plan.graph = build_axi4_exchange_obligations(plan);
  return Status::success({});
}

namespace {
using Imported = Compose::ImportedEndpoint;
// Storage word names of one engine: payload, then control.
using Names = std::pair<std::vector<std::string>, std::vector<std::string>>;
// The mode plane a source engine direction holds for its burst in service, with its hold flag.
void plane_words(const std::map<std::string, ValueId> &states, const std::string &dir,
                 Names &words) {
  if (states.contains(dir + ".plane")) {
    words.first.push_back(dir + ".plane");
    words.second.push_back(dir + ".plane_held");
  }
}
// Register one endpoint engine's storage records and event aliases; every
// imported state word lands in exactly one record (checked by exhaustion).
void consume_states(const Imported &ep, const Names &words, std::set<std::string> &assigned,
                    std::vector<ValueId> &payload_ids, std::vector<ValueId> &control_ids) {
  auto take = [&](const std::vector<std::string> &list, std::vector<ValueId> &ids) {
    for (const auto &name : list) {
      if (!assigned.insert(name).second || !ep.states.contains(name))
        throw std::logic_error("Endpoint state assignment fault for " + name);
      ids.push_back(ep.states.at(name));
    }
  };
  take(words.first, payload_ids);
  take(words.second, control_ids);
}
// A read-only endpoint exposes only AR/R, a write-only one only AW/W/B; the engine of the other
// direction answers locally.
void remove_one_way_ports(const NodeHardware &component, std::map<std::string, unsigned> &ports,
                          bool read_only, bool write_only) {
  for (const auto &port : component.ir.ports) {
    const auto &s = port.signal;
    if (port.endpoint == "axi" &&
        ((read_only && (s.starts_with("aw") || s.starts_with("w") || s.starts_with("b"))) ||
         (write_only && (s.starts_with("ar") || s.starts_with("r")))))
      ports[s] = 0;
  }
}
// The descriptor words under a stem: address, length, size, burst, lock, cache, protection and
// the ID, the user flags, the AxQOS map's level and the audit flags when there are some.
void add_descriptor(std::vector<std::string> &words, const std::string &stem, bool id, bool user,
                    bool level = false, bool audit = false, bool coherent = false) {
  for (const auto *field : {"addr", "len", "size", "burst", "lock", "cache", "prot"})
    words.push_back(stem + field);
  if (id)
    words.push_back(stem + "id");
  if (user)
    words.push_back(stem + "user");
  if (level)
    words.push_back(stem + "level");
  if (audit)
    words.push_back(stem + "audit");
  if (coherent)
    words.push_back(stem + "coherent");
}
// A source engine's words besides its descriptor. An APB face holds the transfer: the engine keeps
// its progress and no payload.
void add_source_progress(Names &words, const Imported &ep, const SourcePlan &sp, bool read) {
  auto &[fields, controls] = words;
  if (sp.apb) {
    controls =
        read ? Names::second_type{"rr.state"} : Names::second_type{"wr.state", "wr.beat_full"};
  } else if (!read) {
    fields.push_back("wr.beat_addr");
    controls = {"wr.state", "wr.remaining", "wr.poisoned"};
    // A Lite engine's beat buffer; a full AXI4 engine passes W beats through.
    if (sp.protocol == Protocol::Axi4Lite) {
      fields.insert(fields.end(), {"wr.beat_data", "wr.beat_be"});
      controls.push_back("wr.beat_full");
    }
  } else if (sp.engine_slots > 1)
    controls = {"rr.state", "rr.beat", "rr.tag", "rr.local_burst", "rr.offered"};
  else
    controls = {"rr.state", "rr.remaining"};
  const auto *miss = read ? "rr.miss_response" : "wr.miss_response";
  if (ep.states.contains(miss))
    controls.push_back(miss);
  if (read && ep.states.contains("rr.miss_tail"))
    controls.push_back("rr.miss_tail");
  if (read && ep.states.contains("rr.tf_first"))
    controls.push_back("rr.tf_first");
  if (!read) {
    for (const auto *name : {"wr.pair_held", "wr.pair_tag", "wr.desc.dataless",
                             "wr.local_ok_response", "wr.local_unsup_response"})
      if (ep.states.contains(name))
        controls.push_back(name);
  } else {
    for (const auto *name : {"wr.local_r_active", "wr.local_r_left", "wr.local_r_id",
                             "wr.local_r_decerr", "wr.local_r_echo", "rr.local_atomic",
                             "rr.atomic_active", "rr.atomic_id", "rr.atomic_echo", "rr.chosen"})
      if (ep.states.contains(name))
        controls.push_back(name);
  }
}
// The ID and source words of a stem, where the network carries them.
void add_id_source(std::vector<std::string> &words, const std::string &stem, unsigned id_bits,
                   unsigned source_bits) {
  if (id_bits)
    words.push_back(stem + "id");
  if (source_bits)
    words.push_back(stem + "source");
}
// The AXI4 outlet tables: flags, counts and pointers are control; descriptors, staging and slot
// fields are payload.
bool axi4_outlet_control(const std::string &name) {
  static const std::set<std::string> controls{
      "w.busy",           "w.full",          "w.done",          "w.aw_pending",
      "w.reject",         "w.bad",           "w.remaining",     "w.response_full",
      "w.miss",           "r.count",         "r.unissued",      "r.head",
      "r.tail",           "r.issue",         "r.full",          "r.beat",
      "r.response_first", "r.response_last", "pool.count",      "w.head_pending",
      "w.head_beat_in",   "pool.read_first", "pool.write_turn", "w.exclusive_held",
      "r.exclusive_ok"};
  // The W, B and R stage flags, the turn of B against local answers and the read receive pointer.
  static const std::set<std::string> stage_controls{
      "w.spare",           "w.beat_last",      "w.beat_drop", "w.spare_last",  "w.spare_drop",
      "r.spare",           "r.receive",        "r.received",  "r.spare_first", "r.spare_last",
      "r.spare_exclusive", "w.response_spare", "w.b_parked",  "r.data_head",   "w.b_turn"};
  // The read entries' receive state and the delayed pool releases.
  static const std::set<std::string> entry_controls{
      "r.current",     "r.response_index", "r.held_id",         "r.held_source",     "r.held_tag",
      "r.held_length", "r.spare_index",    "pool.read_release", "pool.write_release"};
  // The joined response stage of an interleaving outlet: its flags and the merge state.
  static const std::set<std::string> join_controls{"r.out_write",     "r.join_mid",
                                                   "r.join_index",    "r.merge_phase",
                                                   "r.segment_phase", "r.join_block"};
  // Compact row-table outlet control registers (disjoint from legacy K<=16 names).
  static const std::set<std::string> compact_controls{"pool.full",
                                                      "pool.nearly_full",
                                                      "pool.read_count",
                                                      "pool.write_count",
                                                      "pool.read_full",
                                                      "pool.write_full",
                                                      "pool.read_release_row",
                                                      "pool.write_release_row",
                                                      "pool.write_release_has_row",
                                                      "w.aw_row",
                                                      "w.admit_row",
                                                      "w.tail_pending",
                                                      "w.tail_slot",
                                                      "w.compact_owner_gone",
                                                      "w.merge.active",
                                                      "w.merge.mode",
                                                      "w.merge.shift",
                                                      "w.merge.fresh_word",
                                                      "w.merge.sent",
                                                      "w.merge.error",
                                                      "w.bhold.has_row",
                                                      "w.b_loc.row",
                                                      "w.b_loc.pos",
                                                      "w.b_loc.key",
                                                      "w.b_loc.is_nat",
                                                      "w.ord_cnt",
                                                      "w.tail_pos",
                                                      "r.live_count",
                                                      "r.ar_pending",
                                                      "r.ar_blocked",
                                                      "r.ar_row",
                                                      "r.ar_ord_pos",
                                                      "r.owed",
                                                      "r.lock_active",
                                                      "r.lock_pos",
                                                      "r.lock_row",
                                                      "r.buf.used",
                                                      "r.buf.enq",
                                                      "r.buf.deq",
                                                      "r.buf.tail_pending0",
                                                      "r.buf.tail_pending1",
                                                      "r.local.load_req",
                                                      "r.local.turn",
                                                      "r.local.miss_desc",
                                                      "r.out_stalled",
                                                      "r.out_stall_owner",
                                                      "r.out_stall_cut",
                                                      "r.out_b_turn",
                                                      "r.seg_mid",
                                                      "r.burst_held"};
  const bool compact_ord_ctrl =
      (name.starts_with("r.ord") || name.starts_with("w.ord")) && !name.ends_with(".key");
  const bool compact_prefix = name.starts_with("r.row") || name.starts_with("w.row") ||
                              name.starts_with("r.buf") || name.starts_with("r.local.") ||
                              name.starts_with("w.bhold.") || name.starts_with("r.key") ||
                              name.starts_with("w.key");
  const bool compact_suffix =
      compact_ord_ctrl ||
      (compact_prefix &&
       (name.ends_with(".state") || name.ends_with(".occupied") || name.ends_with(".is_read") ||
        name.ends_with(".is_miss") || name.ends_with(".w_armed") || name.ends_with(".w_nat") ||
        name.ends_with(".first") || name.ends_with(".tail") || name.ends_with(".row") ||
        name.ends_with(".pos") || name.ends_with(".excl") || name.ends_with(".merge") ||
        name.ends_with(".dataless") || name.ends_with(".in_start_word") ||
        name.ends_with(".count") || name.ends_with(".in_prog") || name.ends_with(".has")));
  return controls.contains(name) || stage_controls.contains(name) ||
         entry_controls.contains(name) || join_controls.contains(name) ||
         compact_controls.contains(name) || compact_suffix || name.ends_with(".beat") ||
         name.ends_with(".decode") || name.starts_with("r.age") || name.ends_with(".valid") ||
         name.ends_with(".local") || name.ends_with(".bad") || name.ends_with(".ahead") ||
         name.ends_with(".reject") || name.ends_with(".miss") || name.ends_with(".lock") ||
         name.ends_with(".response_exclusive") || name.ends_with(".tag") ||
         name.ends_with(".exclusive_fail") || name.ends_with(".issued") ||
         name.ends_with(".received") || name == "r.local_error" || name == "r.spare_local_error" ||
         name == "w.fixed_shown" || name.starts_with("r.data_head") ||
         name.ends_with(".saved_valid") || name.ends_with(".b_excl") ||
         name.ends_with(".b_ready") || name.ends_with(".expect_match") || name == "w.b_comp_excl" ||
         name.ends_with(".no_clear") || name.ends_with(".line_clear") ||
         name.ends_with(".expect_persist") ||
         (name.find(".id_pool") != std::string::npos && !name.ends_with(".key")) ||
         name.ends_with(".id_return.full") || name.ends_with(".id_return.spare") ||
         name.ends_with(".atomic_r") || name.ends_with(".atomic_b") ||
         name.ends_with(".atomic_ret") || name.ends_with(".atomic_r_slot") ||
         name == "r.atomic_issued" ||
         (name.starts_with("w.atomic_") && !name.starts_with("w.atomic_buf_"));
}

// A full AXI4 or AXI3 source with one burst in flight and no width conversion holds a request at
// its engine while the request merger cannot take it.
bool adapted_source(const SourcePlan &sp) {
  return sp.apb.has_value() || sp.ahb || sp.external_protocol == Protocol::TlUl ||
         sp.external_protocol == Protocol::TlUh;
}
bool holds_requests(const SourcePlan &sp, bool convert) {
  return sp.outstanding == 1 && !sp.ahb && !convert &&
         (sp.protocol == Protocol::Axi4 || sp.protocol == Protocol::Axi3);
}

// Lowers one planned network in stages: each source with its splitter and converter, the request
// transport, each target with its outlet, then the response transport back to the sources.
class Lowering {
public:
  Lowering(const NetworkPlan &network, RegisterReset register_reset, bool observe_refinement)
      : plan(network), b(c.b), refinement(observe_refinement) {
    b.ir.name = "nocloom_" + plan.name;
    b.ir.synchronous_reset = register_reset == RegisterReset::Synchronous;
    c.out.plan = plan;
    c.add_domains(plan.clocked() ? plan.domains : std::vector<DomainPlan>{plan.domain});
    add_address_selectors();
    c.endpoint_request_fields = burst_request_fields(plan.burst_data_bits, burst, plan.source_bits);
    c.endpoint_response_fields =
        burst_response_fields(plan.burst_data_bits, burst, plan.source_bits);
  }
  Result<ExchangeHardware> run() {
    for (unsigned si = 0; si < plan.sources.size(); ++si)
      attach_source(si);
    if (plan.exchange.mixed)
      transport_mixed();
    else
      transport_uniform();
    c.parity_outputs();
    c.gate_regions();
    {
      const Builder::Step step(b, "interface_checks");
      add_axi5_interface_checks(b, c.out);
    }
    c.settle_wire_steps();
    c.out.ir = std::move(b.ir);
    if (auto status = order_exchange_ir(c.out); !status)
      return Result<ExchangeHardware>::failure(status.diagnostics());
    if (auto status = verify_network_decode(c.out); !status)
      return Result<ExchangeHardware>::failure(status.diagnostics());
    if (auto status = verify_axi4_exchange_composition(c.out); !status)
      return Result<ExchangeHardware>::failure(status.diagnostics());
    return Result<ExchangeHardware>::success(std::move(c.out));
  }

private:
  void transport_uniform() {
    Channels entries, responses;
    for (unsigned si = 0; si < plan.sources.size(); ++si)
      entries.emplace(plan.sources[si].name, sides[si].req_tr);
    const auto &x = plan.exchange;
    const auto arrivals = compose_transport(x.request, entries);
    if (x.separate()) {
      // Separate read and write paths: the write graphs carry req_tr, the read graphs read_tr.
      Channels reads, read_responses;
      for (unsigned si = 0; si < plan.sources.size(); ++si)
        reads.emplace(plan.sources[si].name, *sides[si].read_tr);
      const auto read_arrivals = compose_transport(*x.read_request, reads);
      for (unsigned o = 0; o < plan.targets.size(); ++o) {
        const auto &name = plan.targets[o].name;
        const auto sent = attach_target_paths(o, arrivals.at(name), read_arrivals.at(name));
        responses.emplace(name, sent[0]);
        read_responses.emplace(name, sent[1]);
      }
      const auto returns = compose_transport(x.response, responses);
      return_responses(returns, compose_transport(*x.read_response, read_responses));
    } else {
      // Per target: split the request lane by the write field, attach the
      // burst service engine behind the window shim, and merge its responses.
      for (unsigned o = 0; o < plan.targets.size(); ++o)
        responses.emplace(plan.targets[o].name,
                          attach_target(o, arrivals.at(plan.targets[o].name)));
      attach_error_logs(false);
      return_responses(compose_transport(x.response, responses));
      attach_error_logs(true);
    }
  }

  using Channels = std::map<std::string, Channel>;

  void bind_refinement_face(const std::string &name, const Channel &ch, unsigned word,
                            bool response) {
    const auto id = "refinement/" + name + ".";
    c.bind(id + "valid", ch.valid);
    c.bind(id + "ready", ch.ready);
    for (const auto *field : {"last", response ? "source" : "write"})
      c.bind(id + field, ch.data[c.burst_field_index(response, word, field)]);
    const auto fields = fragment_fields(response, word, plan.source_bits, c.burst_profile());
    for (std::size_t i = 0; i < fields.size(); ++i) {
      const auto &field = fields[i].first;
      if ((field.starts_with("data") && !field.starts_with("data_user")) || field.starts_with("be"))
        c.bind(id + field, ch.data[i]);
    }
  }

  struct PathChannels {
    Channel first;
    std::optional<Channel> read;
    const Channel &lane(bool reads) const { return reads ? read.value() : first; }
  };
  using Paths = std::map<std::string, PathChannels>;
  void transport_mixed() {
    Paths entries, responses;
    for (unsigned si = 0; si < plan.sources.size(); ++si)
      entries.emplace(plan.sources[si].name, PathChannels{sides[si].req_tr, sides[si].read_tr});
    const auto arrivals = compose_transport_paths(plan.exchange.request, entries);
    for (unsigned o = 0; o < plan.targets.size(); ++o) {
      const auto &name = plan.targets[o].name;
      const auto &arrival = arrivals.at(name);
      if (arrival.read) {
        const auto sent = attach_target_paths(o, arrival.first, *arrival.read);
        responses.emplace(name, PathChannels{sent[0], sent[1]});
      } else {
        responses.emplace(name, PathChannels{attach_target(o, arrival.first), std::nullopt});
      }
    }
    const auto returned = compose_transport_paths(plan.exchange.response, responses);
    Channels writes, reads;
    for (const auto &[name, path] : returned) {
      writes.emplace(name, path.first);
      if (path.read)
        reads.emplace(name, *path.read);
    }
    return_responses(writes, reads);
  }

  struct SourceSide {
    Imported ep;
    Channel req_tr; // both directions, transport layout at the endpoint word; the writes alone
                    // with separate read and write paths, whose reads take read_tr
    std::optional<Channel> read_tr;
    Channel wrsp_ep, rrsp_ep;                      // endpoint layout, driven by the response split
    std::optional<std::array<ValueId, 2>> charges; // original write and read burst charges
    // The shared pool of units in flight (rejoin_requests); pool_answers drives its response
    // side from the returning response stream.
    std::optional<Compose::Pool> pool;
    // For a source with conditional mappings, whether the request merger holds the other
    // direction's burst (write, read), keeping this direction's next request in its engine.
    std::optional<std::array<ValueId, 2>> merge_held;
    // A source with AXI port pipes: its read request's final packet enters the request merger,
    // which lets the AR leave the port pipe (axi4_initiator.hpp port_pipes).
    std::optional<ValueId> read_taken;
    // The merger holds its grant for a read waiting in its engine (axi4_initiator.hpp read_choice).
    std::optional<ValueId> read_chosen;
    // The network entry drops a write decode miss packet's fragments after its head (join_source).
    std::optional<ValueId> miss_dropping, miss_entered, miss_drop_state;
    // The request merger holds a packet into another target than its burst's previous one
    // (Axi4PacketizerProfile::merger_holds); the target of the last packet head it passed.
    bool merger_holds = false;
    std::vector<ValueId> last_target;
    // A local miss descriptor's one word being answered (expand_read).
    std::vector<ValueId> read_expand;
  };
  // One target between the network and its outlet: the endpoint-layout faces, the response
  // merger's registers, the packet records and, on a shared bus, the arrival order.
  struct TargetSide {
    std::string key;
    unsigned word = 0, bits_ep = 0, count_bits = 3;
    bool shared_bus = false, upsize = false;
    // No packet head is let in while a packet is under way (bus_open).
    bool one_packet = false;
    ValueId count{}, turn{};
    // A default target's decode miss head seen and a miss being answered (attach_target), with
    // count and turn as bus control.
    std::optional<ValueId> miss_seen, miss_answer, miss_replied, empty;
    // Separate paths: the AXI4 outlet holds part of the head word on its write face (its AW or
    // its first beat entered, miss_gate_split), the path that has the turn (set: the read path)
    // and whether its head has waited since the last cycle.
    std::optional<ValueId> write_held, read_turn, miss_owed;
    // An AXI4-Lite target of several flows: the flow of the packets in flight (attach_target).
    std::optional<ValueId> flow;
    Channel wreq{}, rreq{}, wrsp{}, rrsp{};
    std::vector<ValueId> merger;
    // An interleaving outlet's segment end (hint output cut), where the transport carries it.
    std::optional<ValueId> cut;
    // Where the target's responses end a run (hint output wrap_end, message.hpp point 18).
    std::optional<ValueId> wrap_end;
    // Compact target with multiple flows: response flow hint(s) replacing address-based flow_at.
    std::optional<ValueId> response_flow, w_response_flow, r_response_flow;
    // The response merger's output carries the (write, read) face
    // (Axi4OutletProfile::merger_hints).
    std::optional<std::array<ValueId, 2>> picked;
    Imported merge;
    std::array<ValueId, 2> acquired{}, released{};
    // An AXI4 outlet admitting heads ahead of it: whether a (write, read) head may enter its
    // dispatch stage, and the heads entering it.
    std::optional<std::array<ValueId, 2>> admit_ok, admits;
  };
  const NetworkPlan &plan;
  Compose c;
  Builder &b;
  bool refinement;
  const BurstProfile burst = endpoint_burst(plan);
  std::vector<SourceSide> sides;
  // Error loggers: the bank's fields and controls, the events and context of observed targets.
  std::map<std::string, ValueId> logger_fields, logger_controls;
  std::map<std::string, std::map<std::string, ValueId>> observed_events;
  // An observed AXI4 target's RVALID and RREADY, for its events.
  std::map<unsigned, std::pair<ValueId, ValueId>> observed_reads;
  // The targets that answer some source's decode misses, found once for all targets.
  std::optional<std::set<unsigned>> fallbacks;

  // Endpoint-layout field widths at one endpoint's data width; field order
  // does not depend on the width.
  std::vector<unsigned> ep_widths(bool response, unsigned bits = 0) const {
    std::vector<unsigned> widths;
    for (const auto &[name, width] :
         bits ? (response ? burst_response_fields(bits, burst, plan.source_bits)
                          : burst_request_fields(bits, burst, plan.source_bits))
              : (response ? c.endpoint_response_fields : c.endpoint_request_fields))
      widths.push_back(width);
    return widths;
  }
  // The four endpoint-layout faces of an attachment at its word: the write and
  // read request faces, then the write and read response faces.
  std::tuple<Channel, Channel, Channel, Channel> ep_faces(unsigned bits_ep) {
    return {c.channel(ep_widths(false, bits_ep)), c.channel(ep_widths(false, bits_ep)),
            c.channel(ep_widths(true, bits_ep)), c.channel(ep_widths(true, bits_ep))};
  }
  unsigned word_at(const std::string &endpoint) const { return endpoint_word(plan, endpoint); }
  unsigned word_of(const std::string &node) const { return plan.node(node).word_bytes; }
  const LinkPlan &link(const std::string &name) const {
    const auto it = std::ranges::find(plan.links, name, &LinkPlan::name);
    if (it == plan.links.end())
      throw std::logic_error("Unplanned link " + name);
    return *it;
  }

  // The planned pipe of an endpoint at place on a channel, in the gate region object. A channel
  // in the transport layout gives its word.
  Channel endpoint_pipe(const std::vector<EndpointPipe> &pipes, std::string_view place,
                        const std::string &object, const Channel &in, bool response = false,
                        std::optional<unsigned> word = std::nullopt) {
    const auto it = std::ranges::find(pipes, place, pipe_place);
    if (it == pipes.end())
      return in;
    auto piped = c.pipeline(it->name, in, it->mode, response, word);
    c.hold_open(c.region(object), c.out.storage.size() - 1);
    return piped;
  }

  // Selector k is bit k in plan order, set when all listed address inputs match.
  std::optional<ValueId> address_selectors;
  void add_address_selectors() {
    const Builder::Step step(b, "address_selectors");
    std::vector<ValueId> ports;
    std::ranges::transform(plan.address_inputs, std::back_inserter(ports), [&](const auto &port) {
      return b.input(port.name, port.width, "address_input:" + port.name, "address_input");
    });
    for (const auto &flag : plan.address_selectors) {
      auto all = c.bit(1);
      for (std::size_t i = 0; i < plan.address_inputs.size(); ++i) {
        const auto &port = plan.address_inputs[i];
        if (const auto term = flag.equals.find(port.name); term != flag.equals.end())
          all = c.and_(all, b.binary(Op::Equal, ports[i], b.constant(port.width, term->second)));
      }
      c.bind("selector/" + flag.name, all);
      address_selectors = address_selectors ? b.concat(all, *address_selectors) : all;
    }
  }

  // A source's network entry passes a write decode miss packet's head as a whole packet and takes
  // the fragments after it without passing them (dropping, from the head to the packet's tail), as
  // the default target takes the head and answers it while the beats are still coming.
  Channel drop_miss_beats(const std::string &id, const Channel &in, SourceSide &side,
                          unsigned word) {
    const auto field = [&](const char *name) {
      return in.data[c.burst_field_index(false, word, name)];
    };
    const auto state = *(side.miss_drop_state = b.state(1, c.clock, c.reset));
    c.drive(*side.miss_dropping, state);
    Channel out{c.wire(1), c.wire(1), in.data};
    const auto last = field("last");
    // A write into a target that refuses writes (its packet one AxLEN 0 head) drops likewise.
    auto refused = field("error");
    unsigned index = 0;
    for (const auto &t : plan.targets)
      for (unsigned f = 0; f < t.flows; ++f, ++index)
        if (t.read_only)
          refused = c.or_(refused, plan.target_bits ? c.eq(field("target"), index) : c.bit(1));
    const auto head = c.and_(c.and_(field("first"), refused), c.and_(field("write"), c.not_(last)));
    c.drive(out.valid, c.and_(in.valid, c.not_(state)));
    out.data[c.burst_field_index(false, word, "last")] = c.or_(last, head);
    c.drive(in.ready, c.or_(state, out.ready));
    const auto start = c.and_(c.transfer(out), head), end = c.and_(state, c.and_(in.valid, last));
    b.update(state, b.select(state, c.not_(end), start));
    if (side.miss_entered)
      c.drive(*side.miss_entered, start);
    if (auto *zone = c.region(id.substr(0, id.rfind('/'))))
      zone->idle.push_back(c.not_(state));
    return out;
  }

  // The producer side of a channel that passes it only while blocked is low.
  Channel gate(const Channel &down, ValueId blocked) {
    auto up = c.like(down);
    c.drive(down.valid, c.and_(up.valid, c.not_(blocked)));
    for (std::size_t f = 0; f < down.data.size(); ++f)
      c.drive(down.data[f], up.data[f]);
    c.drive(up.ready, c.and_(down.ready, c.not_(blocked)));
    return up;
  }
  // A request waiting at its port competes for the merger: its zones stay open for it.
  static void add_waiting_wakes(const SourceSide &side, GateRegion &zone) {
    for (const auto *hint : {"write_port", "read_port"})
      if (const auto it = side.ep.bound.find(hint); it != side.ep.bound.end())
        zone.wake.push_back(it->second);
  }
  // The protocol zone of a source idles when its face holds no request or response.
  void rest_source_face(const SourcePlan &sp, const Imported &ep, GateRegion &zone) {
    zone.idle.push_back(ep.states.contains("rr.offered")
                            ? at_rest(b, ep.states, initiator_multi_rest)
                            : at_rest(b, ep.states, initiator_rest));
    if (sp.external_protocol == Protocol::TlUl)
      zone.idle.push_back(at_rest(b, ep.states, "tl.pending tl.full tl.local tl.drain"));
    if (sp.external_protocol == Protocol::TlUh)
      zone.idle.push_back(c.not_(ep.bound.at("tl.busy")));
    if (sp.wishbone_pipelined)
      zone.idle.push_back(c.eq(ep.states.at("wb.count"), 0));
    if (sp.external_protocol == Protocol::Wishbone)
      zone.idle.push_back(
          at_rest(b, ep.states, sp.wishbone_pipelined ? "wb.ack wb.err" : "wb.busy wb.ack wb.err"));
  }
  void wake_source_face(const SourcePlan &sp, const Imported &ep, GateRegion &zone) {
    for (const auto *signal : {"awvalid", "wvalid", "arvalid", "psel", "a_valid"})
      if (ep.axi.contains(signal))
        zone.wake.push_back(ep.axi.at(signal));
    if (sp.external_protocol == Protocol::Wishbone)
      zone.wake.push_back(c.and_(ep.axi.at("cyc"), ep.axi.at("stb")));
    if (sp.ahb)
      zone.wake.push_back(c.and_(ep.axi.at("hsel"), c.not_(c.eq(ep.axi.at("htrans"), 0))));
  }
  void ahb_address_reset(const SourcePlan &sp, const Imported &ep) {
    if (!sp.ahb)
      return;
    const auto &domain =
        plan.clocked()
            ? *std::ranges::find(plan.domains, plan.object_domains.at("source/" + sp.name),
                                 &DomainPlan::name)
            : plan.domain;
    if (!domain.release_stages)
      return;
    // AHB accepts an address on HREADY even while the engine's reset release is pending.
    // Only the address phase capture follows the bus reset, so its data phase can wait.
    const auto port = c.out.bindings.at("domain/" + domain.name + ".reset_port");
    for (const auto *field :
         {"ahb.phase", "ahb.addr", "ahb.write", "ahb.size", "ahb.burst", "ahb.prot", "ahb.lock",
          "ahb.first", "ahb.nonsecure", "ahb.master", "ahb.exclusive", "ahb.user"})
      if (const auto it = ep.states.find(field); it != ep.states.end())
        b.ir.states.at(b.ir.values.at(it->second.index).state.index).reset->signal = port;
    // The engine must be able to retain the second ERROR cycle before HRESP can start.
    for (auto &driver : b.ir.drivers) {
      const auto &pin = b.ir.ports.at(driver.port.index);
      if (pin.endpoint == "initiator:" + sp.name && pin.signal == "hresp")
        driver.value = c.and_(c.reset, driver.value);
    }
  }
  void bind_source_charges(const SourcePlan &sp, SourceSide &side, const Imported &splitter,
                           const Channel &write, const Channel &read) {
    if (!axi_charge(sp))
      return;
    const bool packetized = sp.packets.has_value();
    side.charges = std::array{packetized && !sp.read_only ? splitter.bound.at("w.charge")
                                                          : source_charge(write, sp),
                              packetized ? splitter.bound.at("r.charge") : source_charge(read, sp)};
  }
  // One source: the initiator, its packet splitter and its width converter, from the AXI face to
  // the endpoint-layout request and response faces at the source's attachment word.
  void attach_source(unsigned si) {
    const Builder::Step step(b, "source/" + plan.sources[si].name);
    const auto &sp = plan.sources[si];
    const auto &source = sp.name;
    c.select_object("source/" + source);
    const auto source_data = sp.engine_bits;
    const auto key = "source/" + source;
    SourceSide side;
    // Per-endpoint widths attach the source at its own width, no converter.
    const unsigned source_bits_ep = plan.per_endpoint ? word_at(source) * 8 : 0;
    Channel wreq_ep{}, rreq_ep{};
    std::tie(wreq_ep, rreq_ep, side.wrsp_ep, side.rrsp_ep) = ep_faces(source_bits_ep);
    auto wide_widths = [&](bool response) { return ep_widths(response, source_data); };
    // A clamped source keeps its own layout on both converter faces.
    const bool convert = sp.clamp.has_value();
    auto [front_wreq, front_rreq, front_wrsp, front_rrsp] =
        convert ? ep_faces(source_data) : std::tuple{wreq_ep, rreq_ep, side.wrsp_ep, side.rrsp_ep};
    // Bounded packets: the splitter sits between the initiator and the
    // width conversion, on the source layout.
    const bool packetize = sp.packets.has_value();
    const bool reads_by_granule = reads_granule_target(plan, si);
    // A read-only source's write faces bypass the splitter.
    const bool packetize_write = packetize && !sp.read_only;
    Channel taken_wrsp = held_response(side, packetize_write);
    if (!convert)
      front_wrsp = taken_wrsp;
    Channel init_wreq = packetize_write ? c.channel(wide_widths(false)) : front_wreq;
    Channel init_rreq = packetize ? c.channel(wide_widths(false)) : front_rreq;
    Channel init_wrsp = packetize_write ? c.channel(wide_widths(true)) : front_wrsp;
    // A source with several beats answers a local miss descriptor's one word (decode_packet.hpp)
    // here.
    Channel answered_rrsp = answered_channel(sp, front_rrsp);
    Channel init_rrsp = packetize ? c.channel(wide_widths(true)) : answered_rrsp;
    Imported converter, splitter;
    // Behind a clamp a decode packet's word decides late whether it ends a beat: the protocol zone
    // wakes on the clamp's fragment in front instead (r.up_wake, a splitter's held word).
    const auto read_wake = convert && expands_reads(sp) ? c.wire(1) : init_rrsp.valid;
    const auto profile = initiator_profile(plan, si);
    const auto initiator =
        admitted(sp.external_protocol == Protocol::Wishbone
                     ? lower_wishbone_initiator(profile, sp.wishbone_word, sp.wishbone_pipelined,
                                                sp.wishbone_burst_tags)
                     : lower_axi4_initiator(profile));
    // Narrower ID/length ports and one-direction sources change only the
    // external face; the endpoint keeps the network-wide widths.
    std::map<std::string, unsigned> source_ports;
    if (sp.id_bits)
      for (const auto *signal : {"awid", "arid", "bid", "rid"})
        source_ports[signal] = *sp.id_bits;
    if (sp.id_bits && sp.axi3)
      source_ports["wid"] = *sp.id_bits;
    if (sp.axi_len_bits)
      for (const auto *signal : {"awlen", "arlen"})
        source_ports[signal] = *sp.axi_len_bits;
    remove_one_way_ports(initiator, source_ports, sp.read_only, sp.write_only);
    auto first = b.ir.states.size();
    const auto stores = c.out.storage.size();
    std::map<std::string, ValueId> modes;
    if (address_selectors)
      modes["address_selectors"] = *address_selectors;
    if (profile.port_pipes)
      modes["read_taken"] = *(side.read_taken = c.wire(1));
    if (profile.read_choice)
      modes["read_chosen"] = *(side.read_chosen = c.wire(1));
    // Requests using conditional mappings wait before packetization for capacity and the other
    // direction. A full AXI4 or AXI3 source with one burst also holds its AW or AR in the port
    // pipe.
    auto engine_wreq = init_wreq, engine_rreq = init_rreq;
    if (plan.decodes_modes(si) || holds_requests(sp, convert)) {
      side.merge_held = {c.wire(1), c.wire(1)};
      engine_wreq = gate(init_wreq, (*side.merge_held)[0]);
      engine_rreq = gate(init_rreq, (*side.merge_held)[1]);
    }
    std::optional<Axi4PacketizerProfile> packets_plan;
    if (packetize) {
      packets_plan = packet_profile(plan, si);
      packets_plan->account_bytes = axi_charge(sp);
    }
    std::optional<Compose::BackwardPipeHook> w_pipe_hook;
    if (packets_plan && packets_plan->reuse_w_pipe) {
      w_pipe_hook = Compose::BackwardPipeHook{
          "w",
          c.wire(1),
          c.wire(1),
          {{"wdata", c.wire(source_data)}, {"wstrb", c.wire(source_data / 8)}}};
    }
    side.ep = c.import_endpoint(initiator, key + "/", "nl_i_" + source + "_", "initiator:" + source,
                                {{"wreq", &engine_wreq},
                                 {"wrsp", &init_wrsp},
                                 {"rreq", &engine_rreq},
                                 {"rrsp", &init_rrsp}},
                                source_ports, modes, sp.pipes, w_pipe_hook);
    ahb_address_reset(sp, side.ep);
    // The protocol zone wakes on a valid of the source face (an APB PSEL) or a response.
    if (auto *zone = c.region(key + "/protocol")) {
      zone->claim(b, first);
      c.hold_open(zone, stores);
      rest_source_face(sp, side.ep, *zone);
      wake_source_face(sp, side.ep, *zone);
      zone->wake.insert(zone->wake.end(), {init_wrsp.valid, read_wake});
      add_waiting_wakes(side, *zone);
    }
    first = b.ir.states.size();
    expand_read(sp, side, front_rrsp, answered_rrsp);
    if (packetize) {
      std::map<std::string, Channel *> faces{{"up_rreq", &init_rreq},
                                             {"up_rrsp", &init_rrsp},
                                             {"down_rreq", &front_rreq},
                                             {"down_rrsp", &answered_rrsp}};
      if (packetize_write)
        faces.insert({{"up_wreq", &init_wreq},
                      {"up_wrsp", &init_wrsp},
                      {"down_wreq", &front_wreq},
                      {"down_wrsp", &front_wrsp}});
      // AxLOCK follows the producer's current request, independently of
      // the Weft lock (which admission clears for ordinary targets); the producer's own addresses
      // feed the splitter's window decode.
      const auto &packets = *packets_plan;
      side.merger_holds = packets.merger_holds;
      std::map<std::string, ValueId> hints;
      if (sp.split_narrow || exact_packets(plan, si))
        hints = {{"write_lock", side.ep.bound.at("write_lock")},
                 {"read_lock", side.ep.bound.at("read_lock")}};
      if (packets.source_miss)
        for (const auto *signal : {"write_start", "write_address", "write_length", "read_start"})
          if (packets.write || std::string_view(signal) == "read_start")
            hints[signal] = side.ep.bound.at(signal);
      if (packets.miss_drop)
        hints["write_dropping"] = *(side.miss_dropping = c.wire(1));
      if (packets.miss_lag)
        hints["write_miss_entered"] = *(side.miss_entered = c.wire(1));
      if (packets.reuse_r_data) {
        hints["r_data_fb"] = side.ep.states.at("rr.rsp_data");
        hints["r_result_fb"] = side.ep.states.at("rr.rsp_result");
        hints["r_error_fb"] = side.ep.states.at("rr.rsp_error");
        if (packets.id_bits)
          hints["r_id_fb"] = side.ep.states.at("rr.rsp_id");
        if (packets.exclusive)
          hints["r_exclusive_fb"] = side.ep.states.at("rr.rsp_exclusive_okay");
        if (packets.response_user_bits)
          hints["r_user_fb"] = side.ep.states.at("rr.rsp_user");
      }
      if (packets.reuse_w_pipe) {
        hints["w_data_fb"] = side.ep.bound.at("pipe_w_wdata");
        hints["w_be_fb"] = side.ep.bound.at("pipe_w_wstrb");
      }
      splitter = c.import_endpoint(admitted(lower_axi4_packetizer(packets)), key + "/packets/", "",
                                   "", faces, {}, hints);
      if (w_pipe_hook) {
        const auto keep = splitter.bound.at("w_pack_keep");
        const auto open = splitter.bound.at("w_pack_open");
        c.drive(w_pipe_hook->extra_load, keep);
        c.drive(w_pipe_hook->select_override, c.or_(open, keep));
        c.drive(w_pipe_hook->values.at("wdata"), splitter.bound.at("w_pack_data"));
        c.drive(w_pipe_hook->values.at("wstrb"), splitter.bound.at("w_pack_be"));
      }
      if (packetize_write)
        check_passed_fields(sp, "packet splitter", init_wreq, front_wreq);
      check_passed_fields(sp, "packet splitter", init_rreq, front_rreq);
    }
    if (convert) {
      auto lowered_converter = admitted(lower_axi4_width_clamp(clamp_profile(plan, si, true)));
      // Behind the splitter the converter takes each packet's burst-final marker.
      std::map<std::string, ValueId> finals;
      if (packetize)
        finals = {
            {"write_final", packetize_write ? splitter.bound.at("w.burst_final_packet") : c.bit(1)},
            {"read_final", splitter.bound.at("r.burst_final_packet")}};
      if (packetize && reads_by_granule)
        finals["read_taken_packet"] = splitter.bound.at("r.burst_taken_packet");
      // The clamp plans each packet from the splitter's handed start and run end.
      for (const std::string direction : {"write", "read"})
        if (packetize && (packetize_write || direction == "read"))
          for (const std::string field :
               {"start", "end", "size", "beat", "length", "key", "moved", "address"})
            if (direction == "write" || field != "address")
              finals[direction + "_packet_" + field] =
                  splitter.bound.at(direction + "_packet_" + field);
      converter = c.import_endpoint(lowered_converter, key + "/conversion/", "", "",
                                    {{"up_wreq", &front_wreq},
                                     {"up_wrsp", &front_wrsp},
                                     {"up_rreq", &front_rreq},
                                     {"up_rrsp", &front_rrsp},
                                     {"down_wreq", &wreq_ep},
                                     {"down_wrsp", &taken_wrsp},
                                     {"down_rreq", &rreq_ep},
                                     {"down_rrsp", &side.rrsp_ep}},
                                    {}, finals);
      check_passed_fields(sp, "width clamp", front_wreq, wreq_ep);
      check_passed_fields(sp, "width clamp", front_rreq, rreq_ep);
      drive_read_wake(sp, read_wake, converter, splitter);
    }
    if (packetize_write)
      release_response(side, taken_wrsp, splitter);
    if (plan.exchange.split_endpoint(sp.name, true)) {
      c.bind("dep/" + key + "/staging/write.ready", front_wrsp.ready);
      c.bind("dep/" + key + "/staging/read.ready", front_rrsp.ready);
      if (convert) {
        c.bind("dep/" + key + "/gather/write.in.ready", taken_wrsp.ready);
        c.bind("dep/" + key + "/gather/write.out.ready", front_wrsp.ready);
        c.bind("dep/" + key + "/gather/read.in.ready", side.rrsp_ep.ready);
        c.bind("dep/" + key + "/gather/read.out.ready", front_rrsp.ready);
      }
    } else {
      c.bind("dep/" + key + "/staging.write.ready", front_wrsp.ready);
      c.bind("dep/" + key + "/staging.read.ready", front_rrsp.ready);
      if (convert) {
        c.bind("dep/" + key + "/gather.write.in.ready", taken_wrsp.ready);
        c.bind("dep/" + key + "/gather.write.out.ready", front_wrsp.ready);
        c.bind("dep/" + key + "/gather.read.in.ready", side.rrsp_ep.ready);
        c.bind("dep/" + key + "/gather.read.out.ready", front_rrsp.ready);
      }
    }
    bind_source_charges(sp, side, splitter, init_wreq, init_rreq);
    join_source(si, side, {wreq_ep, rreq_ep}, convert, converter, splitter);
    // The transport zone: the splitter, the converter and the request merger; it wakes on a
    // request of the protocol zone or an arriving response (return_responses).
    if (auto *zone = c.region(key)) {
      zone->claim(b, first);
      if (!side.read_expand.empty())
        zone->idle.push_back(c.not_(side.read_expand.front()));
      zone->idle.insert(zone->idle.end(), {at_rest(b, splitter.states, packetizer_rest),
                                           at_rest(b, converter.states, width_cut_rest)});
      zone->wake.insert(zone->wake.end(), {init_wreq.valid, init_rreq.valid});
      add_waiting_wakes(side, *zone);
      c.producers[side.req_tr.valid.index] = key;
    }
    sides.push_back(std::move(side));
  }

  // The packet splitter and the width clamp pass on every request field they take that is not
  // constant zero: a field one dropped would reach the frame as zero. The clamp of a source
  // without an AxQOS map drops its level, which the initiator holds at zero (the frame stamps a
  // fixed level).
  void check_passed_fields(const SourcePlan &sp, const std::string &stage, const Channel &up,
                           const Channel &down) const {
    const bool unmapped_clamp = stage == "width clamp" && sp.qos.axqos_map.empty();
    for (std::size_t i = 0; i < c.endpoint_request_fields.size(); ++i) {
      const auto &name = c.endpoint_request_fields[i].first;
      const auto taken = up.data[i].index;
      const bool carried =
          c.driven_wires.contains(taken) &&
          evaluate_cone(c.b.ir, taken, {}, {}, {}, true) != std::optional<std::uint64_t>{0};
      if (carried && !c.driven_wires.contains(down.data[i].index) &&
          !(unmapped_clamp && name == "level"))
        throw std::logic_error("The " + stage + " of " + sp.name + " drops request field " + name);
    }
  }
  // With error codes a read's dropped words reach the response valid: a gate's wake reads the
  // occupancy it implies instead, off the first beat's result and the ID's decode. Clock stays on a
  // little longer; no state differs.
  ValueId tail_wake(const TargetSide &t, ValueId tail) {
    const auto busy = t.merge.states.find("r.busy");
    return plan.failure_classes && busy != t.merge.states.end() ? busy->second : tail;
  }
  ValueId read_face_wake(const TargetSide &t, const Imported &ep, ValueId valid) {
    const auto full = ep.states.find("r.full");
    return plan.failure_classes && t.upsize && full != ep.states.end() ? full->second : valid;
  }
  bool expands_reads(const SourcePlan &sp) const {
    return plan.failure_classes && !sp.write_only && !sp.apb &&
           (sp.protocol != Protocol::Axi4Lite || sp.clamp.has_value());
  }
  Channel answered_channel(const SourcePlan &sp, const Channel &model) {
    if (!expands_reads(sp))
      return model;
    std::vector<unsigned> widths;
    std::ranges::transform(model.data, std::back_inserter(widths),
                           [&](ValueId value) { return b.ir.values.at(value.index).width; });
    return c.channel(widths);
  }
  void drive_read_wake(const SourcePlan &sp, ValueId wake, const Imported &converter,
                       const Imported &splitter) {
    if (!expands_reads(sp))
      return;
    const auto held = splitter.states.find("r.word_full");
    const auto clamp_wake = converter.bound.at("r.up_wake");
    c.drive(wake, held == splitter.states.end() ? clamp_wake : c.or_(clamp_wake, held->second));
  }
  // Answers a local miss descriptor's one word (decode_packet.hpp) as its beats, one a cycle: the
  // word waits on the down face, its data read as zero, until the last one leaves.
  void expand_read(const SourcePlan &sp, SourceSide &side, const Channel &down, const Channel &up) {
    if (!expands_reads(sp))
      return;
    const bool plan_flag = decode_flag(plan);
    const auto at = [&](const char *name) { return c.endpoint_field_index(true, name); };
    const auto field = [&](const char *name) { return down.data[at(name)]; };
    const auto data = field("data");
    const auto data_bits = b.ir.values.at(data.index).width, bits = plan.packet_len_bits;
    auto length = b.slice(data, 0, bits);
    for (unsigned g = 32; g < data_bits; g += 32)
      length = c.or_(length, b.slice(data, g, bits));
    const auto more = b.state(1, c.clock, c.reset), left = b.state(bits, c.clock, c.reset);
    side.read_expand = {more, left};
    const auto packet = plan_flag ? field("error") : c.eq(field("result"), 3);
    const auto ending = c.eq(left, 1), spent = c.eq(left, 0);
    // A word of length zero (a clamp's word ending one beat of several) answered its beat already:
    // the state drops it in a cycle of its own, since readiness never reads a word's data.
    const auto dropped = c.and_(more, spent);
    const auto fire = c.and_(down.valid, c.or_(dropped, up.ready));
    const auto step = b.binary(Op::Subtract, left, b.constant(bits, 1));
    b.update(left, b.select(fire, b.select(more, b.select(spent, left, step), length), left));
    b.update(more,
             b.select(fire, b.select(more, c.and_(c.not_(ending), c.not_(spent)), packet), more));
    c.drive(up.valid, c.and_(down.valid, c.not_(dropped)));
    c.drive(down.ready, c.or_(dropped, c.and_(up.ready, b.select(more, ending, c.not_(packet)))));
    for (unsigned i = 0; i < down.data.size(); ++i)
      if (i != at("first") && i != at("last") && i != at("data") && i != at("error") &&
          i != at("result") && (!plan.memory_tags || i != at("granules")))
        c.drive(up.data[i], down.data[i]);
    c.drive(up.data[at("error")], plan_flag ? b.constant(1, 0) : field("error"));
    c.drive(up.data[at("result")],
            plan_flag ? field("result")
                      : b.select(packet, b.constant(plan.result_bits(), 1), field("result")));
    c.drive(up.data[at("first")], c.and_(field("first"), c.not_(more)));
    // A packet's first beat is its word's last only with length zero.
    c.drive(up.data[at("last")],
            c.and_(field("last"), b.select(more, ending, c.or_(c.not_(packet), c.eq(length, 0)))));
    c.drive(up.data[at("data")], b.select(c.or_(more, packet), b.constant(data_bits, 0), data));
    if (plan.memory_tags) {
      const auto g_idx = at("granules");
      const auto g_bits = b.ir.values.at(down.data[g_idx].index).width;
      c.drive(up.data[g_idx],
              b.select(c.or_(more, packet), b.constant(g_bits, 0), down.data[g_idx]));
    }
  }
  // The write response the conversion (else the splitter) takes from the network: with a splitter
  // it is held while the network entry drops a decode miss packet's beats (release_response).
  Channel held_response(const SourceSide &side, bool packetize_write) {
    if (!packetize_write)
      return side.wrsp_ep;
    return {c.wire(1), c.wire(1), side.wrsp_ep.data};
  }
  void release_response(const SourceSide &side, const Channel &taken, const Imported &splitter) {
    const auto it = splitter.bound.find("w.miss_hold");
    const auto hold = it == splitter.bound.end() ? c.bit(0) : it->second;
    c.drive(taken.valid, c.and_(side.wrsp_ep.valid, c.not_(hold)));
    c.drive(side.wrsp_ep.ready, c.and_(taken.ready, c.not_(hold)));
  }
  // A later packet of a burst whose target differs from the previous packet's (the target of the
  // last packet head the merger passed) waits while any earlier packet of its burst is unanswered
  // (the burst's pool unit, by direction and tag), so responses keep packet order. The merger
  // holds a burst from its first packet to its final one, so one register serves both directions.
  void hold_packets(unsigned si, SourceSide &side, const std::array<Channel, 2> &framed,
                    const Compose::Rejoined &rejoined, const std::array<ValueId, 2> &held_back,
                    unsigned word) {
    const auto &sp = plan.sources[si];
    if (!plan.target_bits || !rejoined.pool)
      throw std::logic_error("Packets into several targets need the target field and the pool");
    const auto key = "source/" + sp.name;
    const auto &bound = c.out.bindings;
    const auto held = bound.at(key + "/request.held"), owner = bound.at(key + "/request.owner");
    const auto field = [&](const Channel &ch, const char *name) {
      return ch.data[c.burst_field_index(false, word, name)];
    };
    const auto &sink = rejoined.sink;
    const auto last = side.last_target.emplace_back(b.state(plan.target_bits, c.clock, c.reset));
    b.update(last,
             b.select(c.and_(c.transfer(sink), field(sink, "first")), field(sink, "target"), last));
    // The merger's candidate of each direction: a full AXI4 source's read face is candidate 0,
    // an AXI4-Lite source's write face.
    const unsigned read = sp.protocol == Protocol::Axi4Lite ? 1 : 0;
    for (unsigned d = 0; d < 2; ++d) {
      const auto &face = framed[d];
      const unsigned at = d ? read : 1 - read;
      // The pool's units by write bit: a write's are units[1].
      const auto &units = rejoined.pool->units[d ? 0 : 1];
      const auto tag = plan.burst_tag_bits ? field(face, "tag") : c.bit(0);
      auto pending = c.bit(0);
      for (unsigned t = 0; t < units.size(); ++t) {
        const auto open = c.not_(c.eq(units[t].packets, 0));
        pending = c.or_(pending, units.size() > 1 ? c.and_(c.eq(tag, t), open) : open);
      }
      const auto later = c.and_(held, c.eq(owner, at));
      const auto apart = c.not_(b.binary(Op::Equal, field(face, "target"), last));
      c.drive(held_back[d], c.and_(c.and_(field(face, "first"), later), c.and_(apart, pending)));
    }
  }

  struct MarkerSource {
    LinkPipeline packets_mode, issue_mode;
    std::optional<MarkerFront> front;
  };
  MarkerSource marker_source(unsigned si) {
    const auto &sp = plan.sources[si];
    MarkerSource result;
    for (const auto &pipe : sp.pipes) {
      if (pipe.name.ends_with("/pipe/packets") || pipe.name.ends_with("/pipe/packets/write"))
        result.packets_mode = pipe.mode;
      if (pipe.name.ends_with("/pipe/issue"))
        result.issue_mode = pipe.mode;
    }
    if (sp.qos.picks() &&
        (result.packets_mode.slice != PipeSlice::None || result.issue_mode.forward_stage()))
      result.front =
          lower_marker_front(b, c.clock, c.reset, c.wire(1), c.wire(1),
                             budget_levels(*sp.qos.shaper, *sp.qos.marker), sp.outstanding);
    if (result.front && initiator_profile(plan, si).late_id_binding)
      result.front->conflict = c.wire(1);
    if (result.front && sp.request_limit) {
      result.front->answered = c.wire(1);
      result.front->request_limit = sp.request_limit;
    }
    return result;
  }
  void finish_source_entry(unsigned si, SourceSide &side, unsigned word,
                           Compose::Rejoined &rejoined, std::optional<MarkerFront> &marker_front,
                           const LinkPipeline &packets_mode, const LinkPipeline &issue_mode) {
    const auto &sp = plan.sources[si];
    const auto key = "source/" + sp.name;
    auto entry = rejoined.sink;
    ValueId bytes{};
    if (sp.qos.shaper) {
      bytes = side.charges ? entry.data.back() : b.constant(budget_charge_bits, word - 1);
      if (side.charges)
        entry.data.pop_back();
    }
    if (sp.qos.holds())
      entry = shape_requests(key + "/shaper", entry, *sp.qos.shaper, word, bytes);
    if (marker_front && packets_mode.slice == PipeSlice::None)
      c.drive(marker_front->presented,
              c.or_(entry.valid, rejoined.pool
                                     ? c.or_(rejoined.pool->head_waits, rejoined.pool->lacks_unit)
                                     : c.bit(0)));
    if (sp.qos.picks())
      entry = schedule(si, entry, side, word, kept_charge(bytes), rejoined.pool,
                       marker_front ? &*marker_front : nullptr, packets_mode, issue_mode,
                       rejoined.source_level, rejoined.qos_words);
    side.req_tr = marker_front && issue_mode.forward_stage()
                      ? entry
                      : endpoint_pipe(sp.pipes, "issue", key, entry, false, word);
    if (side.miss_dropping)
      side.req_tr = drop_miss_beats(key + "/miss_drop", side.req_tr, side, word);
    // The entry drives an inherited level of its packet head's level, a marker its own.
    if (c.inherited_level_width())
      side.req_tr.inherited_level =
          sp.qos.picks() ? c.masked(*entry.inherited_level, side.req_tr.valid)
                         : c.head_inherited_level(side.req_tr.valid, side.req_tr.data, false);
  }
  // Frames a source's two request faces into the transport layout and merges them into its one
  // network entry.
  void join_source(unsigned si, SourceSide &side, const std::array<Channel, 2> &requests,
                   bool convert, const Imported &converter, const Imported &splitter) {
    const auto &sp = plan.sources[si];
    const auto word = word_at(sp.name);
    const auto key = "source/" + sp.name;
    // Frame into the transport layout; the flow identity is stamped here
    // (the endpoint drives a reserved zero field by contract).
    auto stamp_w = b.constant(plan.source_bits, 2 * si);
    auto stamp_r = b.constant(plan.source_bits, 2 * si + 1);
    // A decode miss (an error request) keeps its own route class when that class reaches the flow
    // of the source's miss route. It then stays behind earlier requests of its AxID to that
    // window. Other classes send no mapped request there and take the class of the miss route.
    std::array<std::optional<ValueId>, 2> paths;
    if (plan.burst_path_bits)
      for (unsigned d = 0; d < 2; ++d) {
        paths[d] = flow_of(si, requests[d].data[c.endpoint_field_index(false, "id")]);
        const auto missed = miss_route(plan, sp.name);
        if (!missed || sp.flows.size() < 2)
          continue;
        const auto reach =
            reaching_flows(plan, sp.name, plan.targets[missed->target].name, missed->target_path);
        if (reach == all_flows(sp))
          continue;
        std::vector<ValueId> classes;
        for (unsigned k = 0; k < sp.flows.size(); ++k)
          classes.push_back(
              b.constant(plan.burst_path_bits, (reach >> k) & 1 ? k : missed->source_path));
        const auto id = requests[d].data[c.endpoint_field_index(false, "id")];
        paths[d] = b.select(requests[d].data[c.endpoint_field_index(false, "error")],
                            class_value(b, id, sp.id_ranges, classes), *paths[d]);
      }
    std::array<std::optional<ValueId>, 2> targets;
    if (plan.target_bits)
      for (unsigned d = 0; d < 2; ++d) {
        const auto address = requests[d].data[c.endpoint_field_index(false, "address")];
        const auto at = key + (d ? "/read" : "/write");
        targets[d] = route_target(si, address);
        if (sp.translation_target) {
          const auto ti = plan.target_index(*sp.translation_target);
          const auto tdest = b.constant(plan.target_bits, plan.flow_group(ti, 0));
          if (axi5_request_ports(sp.axi5).mmu_valid) {
            const auto user = requests[d].data[c.endpoint_field_index(false, "user")];
            const auto offset = plan.burst_user_bits - plan.axi5_attributes.bits() +
                                plan.axi5_attributes.mmu_valid_offset();
            const auto mmu_valid = b.slice(user, offset, 1);
            targets[d] = b.select(mmu_valid, tdest, *targets[d]);
            c.bind(at + ".route_mmu_valid", mmu_valid);
          } else {
            targets[d] = tdest;
          }
        }
        c.bind(at + ".route_target", *targets[d]);
        c.bind(at + ".route_address", address);
      }
    // Its runs (width_adapter.hpp request runs): single beats without a converter; whole beats of
    // a target word at least behind the clamp (its narrowest window width, clamp_profile).
    const unsigned clamp_floor = std::accumulate(
        plan.targets.begin(), plan.targets.end(),
        static_cast<unsigned>(std::bit_width(sp.engine_bits / 8) - 1),
        [&](unsigned least, const auto &t) {
          return std::min(least,
                          static_cast<unsigned>(std::bit_width(endpoint_word(plan, t.name)) - 1));
        });
    const unsigned beat_floor = convert ? clamp_floor : 64;
    // A fixed level is stamped per direction (message.hpp point 15).
    std::array<std::optional<ValueId>, 2> levels;
    if (plan.levels() && (sp.qos.levels.write || sp.qos.levels.read))
      levels = {b.constant(3, sp.qos.levels.write), b.constant(3, sp.qos.levels.read)};
    std::array<Channel, 2> framed{c.frame_burst(false, requests[0], stamp_w, word, paths[0],
                                                targets[0], beat_floor, levels[0]),
                                  c.frame_burst(false, requests[1], stamp_r, word, paths[1],
                                                targets[1], beat_floor, levels[1])};
    if (side.charges) {
      framed[0].data.push_back((*side.charges)[0]);
      framed[1].data.push_back((*side.charges)[1]);
    }
    // Formal-observation anchors: the write request packet before the
    // read/write merge (write-engine-local view).
    c.bind(key + "/request.pre_merge_write_valid", framed[0].valid);
    c.bind(key + "/request.pre_merge_write_error",
           framed[0].data[c.burst_field_index(false, word, "error")]);
    // A burst cut into packets or pieces holds the merger to its final packet: the
    // converter's marker when there is one, else the splitter's; a burst without
    // either is one packet.
    std::array<ValueId, 2> final{c.bit(1), c.bit(1)};
    const bool reads_by_granule = reads_granule_target(plan, si);
    auto read_taken = final[1];
    if (convert) {
      final = {converter.bound.at("w.burst_final_packet"),
               converter.bound.at("r.burst_final_packet")};
      if (reads_by_granule)
        read_taken = converter.bound.at("r.burst_taken_packet");
    } else if (sp.packets) {
      if (!sp.read_only)
        final[0] = splitter.bound.at("w.burst_final_packet");
      final[1] = splitter.bound.at("r.burst_final_packet");
      if (reads_by_granule)
        read_taken = splitter.bound.at("r.burst_taken_packet");
    }
    // Each direction's pipe carries its final marker with the fragment.
    for (unsigned d = 0; d < 2; ++d) {
      auto with = framed[d];
      with.data.push_back(final[d]);
      if (d == 1 && reads_by_granule)
        with.data.push_back(read_taken);
      with = endpoint_pipe(sp.pipes, d ? "packets/read" : "packets/write", key, with, false, word);
      if (d == 1 && reads_by_granule) {
        read_taken = with.data.back();
        with.data.pop_back();
      }
      final[d] = with.data.back();
      with.data.pop_back();
      framed[d] = with;
    }
    // A packet into another target than its burst's previous packet waits before the request
    // merger until every earlier packet of the burst is answered (hold_packets).
    std::array<ValueId, 2> held_back{};
    if (side.merger_holds)
      for (unsigned d = 0; d < 2; ++d) {
        held_back[d] = c.wire(1);
        Channel out{c.wire(1), c.wire(1), framed[d].data};
        c.drive(out.valid, c.and_(framed[d].valid, c.not_(held_back[d])));
        c.drive(framed[d].ready, c.and_(out.ready, c.not_(held_back[d])));
        framed[d] = out;
      }
    // Formal-observation anchor: the read request offered to the merge (a held engine's burst
    // stays in its port pipe until the merge takes it).
    c.bind(key + "/request.pre_merge_read_valid", framed[1].valid);
    // A read answered by the converter itself (a burst it rejects) is taken there.
    if (side.read_taken)
      c.drive(*side.read_taken,
              c.or_(c.and_(c.transfer(framed[1]), reads_by_granule ? read_taken : final[1]),
                    convert ? converter.bound.at("r.local_take") : c.bit(0)));
    if (plan.exchange.split_endpoint(sp.name, true)) {
      split_source(si, side, framed, final, held_back, convert, converter, splitter);
      return;
    }
    auto marker = marker_source(si);
    auto &marker_front = marker.front;
    const auto packets_mode = marker.packets_mode, issue_mode = marker.issue_mode;
    const bool no_split = !convert && !sp.split_narrow && !plan.atomic &&
                          (!sp.packets || packetizer_no_split(packet_profile(plan, si)));
    // Reads and writes share one pool of `outstanding` units in flight (SourcePlan::pooled).
    auto rejoined = c.rejoin_requests(
        key + "/request", framed, final, sp.protocol == Protocol::Axi4Lite,
        c.burst_field_index(false, word, "last"),
        sp.pooled ? std::optional<unsigned>{sp.outstanding} : std::nullopt, sp.split_narrow, word,
        std::countr_zero(sp.engine_bits / 8), sp.id_table < sp.id_keys ? sp.id_table : 0U,
        sp.id_table < sp.id_keys ? sp.id_bits.value_or(0) : 0U,
        // A source width converter keeps converted packets of its own between the engine and the
        // merger, so a burst waiting in the engine is not the merger's next head there.
        !convert &&
                (side.ep.bound.contains("write_waiting") || side.ep.bound.contains("read_waiting"))
            ? std::optional<std::array<ValueId, 2>>{std::array{
                  side.ep.bound.contains("write_waiting") ? side.ep.bound.at("write_waiting")
                                                          : c.bit(0),
                  side.ep.bound.contains("read_waiting") ? side.ep.bound.at("read_waiting")
                                                         : c.bit(0)}}
            : std::nullopt,
        marker_front ? &*marker_front : nullptr, packets_mode, sp.engine_slots, no_split);
    if (side.read_chosen)
      c.drive(*side.read_chosen, c.and_(*rejoined.read_waits, c.eq(rejoined.winner, 0)));
    if (side.merge_held) {
      // The merger's candidate 0 is the read face of a full AXI4 source, the write face of Lite;
      // a direction also waits while the shared pool has no room for it.
      const auto &bound = c.out.bindings;
      const auto held = bound.at(key + "/request.held"), owner = bound.at(key + "/request.owner");
      const unsigned read = sp.protocol == Protocol::Axi4Lite ? 1 : 0;
      for (const unsigned d : {0U, 1U}) {
        const unsigned at = d ? read : 1 - read;
        auto blocked = c.and_(held, c.eq(owner, 1 - at));
        if (const auto &pool = rejoined.pool; plan.decodes_modes(si) && pool && pool->admitted_head)
          blocked = c.or_(blocked,
                          c.and_(c.eq(pool->count, sp.outstanding), c.not_(*pool->admitted_head)));
        else if (const auto open = bound.find(key + "/request.open" + std::to_string(at));
                 open != bound.end())
          blocked = c.or_(blocked, c.not_(open->second));
        c.drive((*side.merge_held)[d], blocked);
      }
    }
    if (side.merger_holds)
      hold_packets(si, side, framed, rejoined, held_back, word);
    finish_source_entry(si, side, word, rejoined, marker_front, packets_mode, issue_mode);
    side.pool = std::move(rejoined.pool);
    // Map observation anchors name the merged request packet at the network entry.
    c.bind(key + "/request.packet_valid", side.req_tr.valid);
    c.bind(key + "/request.packet_ready", side.req_tr.ready);
    c.bind(key + "/request.packet_write",
           side.req_tr.data[c.burst_field_index(false, word, "write")]);
    c.bind(key + "/request.packet_error",
           side.req_tr.data[c.burst_field_index(false, word, "error")]);
    if (!sp.qos.axqos_map.empty())
      c.bind(key + "/request.packet_level",
             side.req_tr.data[c.burst_field_index(false, word, "level")]);
    c.bind("dep/" + key + "/request.write.ready", framed[0].ready);
    c.bind("dep/" + key + "/request.read.ready", framed[1].ready);
    c.bind("dep/" + key + "/request.sink.ready", rejoined.sink.ready);
    c.bind("dep/" + key + "/request.out.ready", side.req_tr.ready);
    c.bind("dep/" + key + "/request.out.valid", side.req_tr.valid);
    if (side.pool) {
      c.bind("dep/" + key + "/pool.count", side.pool->count);
      c.bind("dep/" + key + "/pool.admit", side.pool->incr);
      if (!side.pool->id_count.empty())
        c.bind("dep/" + key + "/id_table.count0", side.pool->id_count.front());
    } else {
      c.bind("dep/" + key + "/pool.write_state", side.ep.states.at("wr.state"));
      c.bind("dep/" + key + "/pool.read_state", side.ep.states.at("rr.state"));
    }
    close_source_entry(si, side, {stamp_w, stamp_r}, convert, converter, splitter);
  }
  // The end of join_source: the source stamps, the source's storage records and the anchors of its
  // response faces.
  void close_source_entry(unsigned si, SourceSide &side, const std::array<ValueId, 2> &stamps,
                          bool convert, const Imported &converter, const Imported &splitter) {
    const auto key = "source/" + plan.sources[si].name;
    c.bind(key + "/write.source_stamp", stamps[0]);
    c.bind(key + "/read.source_stamp", stamps[1]);
    register_source_storage(si, side, converter, splitter);
    // The drop state counts with the write engine's controls (its B readiness reads it).
    if (side.miss_drop_state)
      std::ranges::find(c.out.storage, key + "/write", &CrossStorageBinding::resource)
          ->control.push_back(*side.miss_drop_state);
    // The response-face readiness anchors cited by the reserved return
    // write justification (verify_axi4_exchange_composition).
    c.bind(key + "/write.response_ready", side.wrsp_ep.ready);
    c.bind(key + "/read.response_ready", side.rrsp_ep.ready);
    c.bind("view/source/" + plan.sources[si].name + ".req.ready", side.req_tr.ready);
    if (side.read_tr)
      c.bind("view/source/" + plan.sources[si].name + ".req_read.ready", side.read_tr->ready);
    if (convert)
      bind_response_head(si, key, side);
    bind_decode_head(key, side, convert);
  }

  // join_source with separate read and write paths: the write face enters the write request
  // graph, the read face the read request graph (split_requests). Without a marker, shaper or
  // issue pipe (the definition checks reject them with separate paths).
  void split_source(unsigned si, SourceSide &side, const std::array<Channel, 2> &framed,
                    const std::array<ValueId, 2> &final, const std::array<ValueId, 2> &held_back,
                    bool convert, const Imported &converter, const Imported &splitter) {
    const auto &sp = plan.sources[si];
    const auto word = word_at(sp.name);
    const auto key = "source/" + sp.name;
    const bool no_split = !convert && !sp.split_narrow && !plan.atomic &&
                          (!sp.packets || packetizer_no_split(packet_profile(plan, si)));
    auto split = c.split_requests(
        key + "/request", framed, final, c.burst_field_index(false, word, "last"),
        sp.pooled ? std::optional<unsigned>{sp.outstanding} : std::nullopt, sp.split_narrow, word,
        std::countr_zero(sp.engine_bits / 8), sp.id_table < sp.id_keys ? sp.id_table : 0U,
        sp.id_table < sp.id_keys ? sp.id_bits.value_or(0) : 0U, sp.engine_slots, no_split);
    // The engine holds a direction's next request while every unit is taken and that direction
    // holds no burst (as with shared paths, where the merger holds it).
    if (side.merge_held)
      for (unsigned d = 0; d < 2; ++d)
        c.drive((*side.merge_held)[d],
                split.pool ? c.and_(c.eq(split.pool->count, sp.outstanding), c.not_(split.held[d]))
                           : c.bit(0));
    if (side.merger_holds)
      hold_packets_split(side, framed, split, held_back, word);
    side.req_tr = split.sinks[0];
    side.read_tr = split.sinks[1];
    if (side.miss_dropping)
      side.req_tr = drop_miss_beats(key + "/miss_drop", side.req_tr, side, word);
    side.pool = std::move(split.pool);
    c.bind("dep/" + key + "/request/write.in.ready", framed[0].ready);
    c.bind("dep/" + key + "/request/write.out.ready", side.req_tr.ready);
    c.bind("dep/" + key + "/request/write.out.valid", side.req_tr.valid);
    c.bind("dep/" + key + "/request/read.in.ready", framed[1].ready);
    c.bind("dep/" + key + "/request/read.out.ready", side.read_tr->ready);
    c.bind("dep/" + key + "/request/read.out.valid", side.read_tr->valid);
    if (side.pool) {
      c.bind("dep/" + key + "/pool.count", side.pool->count);
      c.bind("dep/" + key + "/pool.admit", side.pool->incr);
      if (!side.pool->id_count.empty())
        c.bind("dep/" + key + "/id_table.count0", side.pool->id_count.front());
    } else {
      c.bind("dep/" + key + "/pool.write_state", side.ep.states.at("wr.state"));
      c.bind("dep/" + key + "/pool.read_state", side.ep.states.at("rr.state"));
    }
    close_source_entry(
        si, side, {b.constant(plan.source_bits, 2 * si), b.constant(plan.source_bits, 2 * si + 1)},
        convert, converter, splitter);
  }
  // hold_packets with separate read and write paths: each direction keeps the target of its own
  // last packet head, and its burst is held from its unit to its final packet (split.held).
  void hold_packets_split(SourceSide &side, const std::array<Channel, 2> &framed,
                          const Compose::Split &split, const std::array<ValueId, 2> &held_back,
                          unsigned word) {
    if (!plan.target_bits || !split.pool)
      throw std::logic_error("Packets into several targets need the target field and the pool");
    const auto field = [&](const Channel &ch, const char *name) {
      return ch.data[c.burst_field_index(false, word, name)];
    };
    for (unsigned d = 0; d < 2; ++d) {
      const auto &sink = split.sinks[d];
      const auto last = side.last_target.emplace_back(b.state(plan.target_bits, c.clock, c.reset));
      b.update(last, b.select(c.and_(c.transfer(sink), field(sink, "first")), field(sink, "target"),
                              last));
      const auto &face = framed[d];
      // The pool's units by write bit: a write's are units[1].
      const auto &units = split.pool->units[d ? 0 : 1];
      const auto tag = plan.burst_tag_bits ? field(face, "tag") : c.bit(0);
      auto pending = c.bit(0);
      for (unsigned t = 0; t < units.size(); ++t) {
        const auto open = c.not_(c.eq(units[t].packets, 0));
        pending = c.or_(pending, units.size() > 1 ? c.and_(c.eq(tag, t), open) : open);
      }
      const auto apart = c.not_(b.binary(Op::Equal, field(face, "target"), last));
      c.drive(held_back[d],
              c.and_(c.and_(field(face, "first"), split.held[d]), c.and_(apart, pending)));
    }
  }

  // A decode packet's word (decode_packet.hpp) is marked by the fragment in front; a clamp's word
  // in front of the source's entry looks at its tag and valid (response_faces).
  void bind_decode_head(const std::string &key, const SourceSide &side, bool convert) {
    if (!plan.failure_classes)
      return;
    const bool flag = decode_flag(plan);
    c.bind(key + (flag ? "/read.response_head_error" : "/read.response_head_result"),
           side.rrsp_ep.data[c.endpoint_field_index(true, flag ? "error" : "result")]);
    if (!convert)
      return;
    c.bind(key + "/read.response_head_valid", side.rrsp_ep.valid);
    if (plan.burst_tag_bits)
      c.bind(key + "/read.response_tag", side.rrsp_ep.data[c.endpoint_field_index(true, "tag")]);
  }

  // What a clamp's response readiness reads of the fragment in front of it (response_faces).
  void bind_response_head(unsigned si, const std::string &key, const SourceSide &side) {
    const auto profile = clamp_profile(plan, si);
    if (!profile.reassembly && !profile.response_runs)
      return;
    const auto field = [&](const char *name) {
      return side.rrsp_ep.data[c.endpoint_field_index(true, name)];
    };
    if (plan.burst_tag_bits)
      c.bind(key + "/read.response_tag", field("tag"));
    c.bind(key + "/read.response_head_address", field("address"));
    c.bind(key + "/read.response_head_last", field("last"));
    if (profile.response_runs)
      c.bind(key + "/read.response_head_count", field("count"));
  }

  ValueId source_charge(const Channel &in, const SourcePlan &sp) {
    const auto field = [&](const char *name) {
      return in.data[c.endpoint_field_index(false, name)];
    };
    return axi_burst_charge(b, field("length"), field("size"), field("burst"),
                            field("start_address"), std::countr_zero(sp.engine_bits / 8));
  }
  // That count as a marker context keeps it: counts past the legal 4096 bytes stop at the
  // largest value.
  ValueId kept_charge(ValueId last) {
    const unsigned w = b.ir.values.at(last.index).width, kept = budget_charge_bits;
    if (w <= kept)
      return w == kept ? last : b.unary(Op::ZeroExtend, last, kept);
    return b.select(c.eq(b.slice(last, kept, w - kept), 0), b.slice(last, 0, kept),
                    b.constant(kept, (1ULL << kept) - 1));
  }
  // A source's shaper on its merged request packets. Its zone rests once the budget drains.
  Channel shape_requests(const std::string &id, const Channel &in, const QosShaper &shaper,
                         unsigned word, ValueId bytes) {
    Channel out{c.wire(1), c.wire(1), in.data};
    const auto r =
        lower_shaper(b, c.clock, c.reset, in.valid,
                     in.data[c.burst_field_index(false, word, "last")], out.ready, shaper, bytes);
    c.drive(out.valid, r.valid);
    c.drive(in.ready, r.ready);
    c.out.storage.push_back({id, c.clock, {}, {r.counter, r.inside, r.held}, r.charge, r.charge});
    if (auto *zone = c.region(id.substr(0, id.rfind('/'))))
      zone->idle.push_back(c.and_(c.eq(r.counter, 0), c.not_(r.held)));
    return out;
  }

  // A source's marker on its merged request packets: a transfer is charged its bytes
  // (kept_charge) after its last response transfer; an upgrade packet is the transfer's address
  // with head and tail markers and the read flow, its other fields those of the input. Its zone
  // rests once the budget is drained and no transfer or upgrade packet is in flight.
  struct Retirement {
    ValueId read, write, read_tag, write_tag;
  };

  Retirement retire(const SourceSide &side, const std::optional<Compose::Pool> &pool) {
    const auto tail = [&](const Channel &ch) {
      return c.and_(c.transfer(ch), ch.data[c.endpoint_field_index(true, "last")]);
    };
    const auto tag = [&](const Channel &ch) {
      return plan.burst_tag_bits ? ch.data[c.endpoint_field_index(true, "tag")] : c.bit(0);
    };
    const auto r = tail(side.rrsp_ep), w = tail(side.wrsp_ep);
    const auto rt = tag(side.rrsp_ep), wt = tag(side.wrsp_ep);
    if (!pool || pool->units[1].empty())
      return {r, w, rt, wt};

    // Physical tails also release packet credits. A marker finishes only
    // the original request, including both halves of an atomic write.
    auto paired = c.bit(0), finished_w = c.bit(0), finished_r = c.bit(0), write_tag = wt;
    const auto final = [&](const auto &u) { return c.and_(u.whole, c.eq(u.packets, 1)); };
    for (unsigned k = 0; k < pool->units[1].size(); ++k) {
      const auto &u = pool->units[1][k];
      auto match = c.and_(w, c.eq(wt, k));
      if (u.atomic_r) {
        const auto same = u.pair_tag ? b.binary(Op::Equal, *u.pair_tag, rt) : c.bit(1);
        const auto pair = c.and_(r, c.and_(*u.atomic_r, same));
        paired = c.or_(paired, pair);
        match = c.or_(match, pair);
        if (plan.burst_tag_bits)
          write_tag = b.select(pair, b.constant(plan.burst_tag_bits, k), write_tag);
      }
      finished_w = c.or_(finished_w, c.and_(match, final(u)));
    }
    for (unsigned k = 0; k < pool->units[0].size(); ++k)
      finished_r = c.or_(finished_r, c.and_(c.eq(rt, k), final(pool->units[0][k])));
    return {c.and_(r, c.and_(c.not_(paired), finished_r)), finished_w, rt, write_tag};
  }

  // Where a source's transfer goes, as an upgrade packet for it repeats: the address, then the
  // target index and the route class, each where the source has a choice.
  ValueId transfer_route(const Channel &ch, const SourcePlan &sp, unsigned word) {
    const auto field = [&](const char *name) {
      return ch.data[c.burst_field_index(false, word, name)];
    };
    auto route = field("address");
    if (plan.target_bits)
      route = b.concat(field("target"), route);
    const auto bits = plan.route_class_bits(sp);
    return bits ? b.concat(b.slice(field("path"), 0, bits), route) : route;
  }
  void route_upgrade(Channel &out, const Marker &r, const SourcePlan &sp, unsigned word) {
    unsigned at = 0;
    const auto take = [&](const char *name, unsigned width) {
      if (!width)
        return;
      auto &value = out.data[c.burst_field_index(false, word, name)];
      auto kept = b.slice(r.route, at, width);
      if (const auto field_bits = b.ir.values.at(value.index).width; field_bits > width)
        kept = b.unary(Op::ZeroExtend, kept, field_bits);
      value = b.select(r.upgrade, kept, value);
      at += width;
    };
    take("address", plan.transport_address_bits);
    take("target", plan.target_bits);
    take("path", plan.route_class_bits(sp));
  }

  Channel schedule_piped(unsigned si, const Channel &in, const SourceSide &side, unsigned word,
                         ValueId bytes, const std::optional<Compose::Pool> &pool,
                         MarkerFront *front, const LinkPipeline &packets_mode,
                         const LinkPipeline &issue_mode, std::optional<ValueId> source_level,
                         std::vector<ValueId> qos_words) {
    const auto key = "source/" + plan.sources[si].name;
    const auto field = [&](const char *name) { return c.burst_field_index(false, word, name); };
    const auto &sp = plan.sources[si];
    Channel allocated = in;
    if (packets_mode.slice == PipeSlice::None)
      allocated.data[field("level")] = front->request_level;
    if (!allocated.inherited_level) {
      const auto waiting = pool ? c.or_(pool->head_waits, pool->lacks_unit) : c.bit(0);
      const auto active_inherited_level =
          b.select(waiting,
                   b.select(b.binary(Op::UnsignedLess, front->now, front->request_level),
                            front->request_level, front->now),
                   front->now);
      allocated.inherited_level = c.inherited_level_of(active_inherited_level);
    }
    Channel normal = allocated;
    MarkerPipe pipe;
    pipe.front = front;
    pipe.issue = issue_mode.forward_stage();
    pipe.delayed = packets_mode.forward_stage();
    pipe.inherited_level = *allocated.inherited_level;
    pipe.network_inherited_level = *allocated.inherited_level;
    pipe.head_level = allocated.data[field("level")];
    pipe.source_level = source_level.value_or(front->now);
    std::vector<ValueId> allocation;
    if (pipe.issue) {
      for (unsigned i = 0; i < sp.outstanding; ++i)
        allocation.push_back(c.wire(1));
      normal.data.insert(normal.data.end(), allocation.begin(), allocation.end());
      const auto head = c.masked(c.inherited_level_of(allocated.data[field("level")]),
                                 c.and_(allocated.valid, allocated.data[field("first")]));
      normal.inherited_level.reset();
      normal = c.pipeline(key + "/pipe/issue", normal, {PipeSlice::Forward}, false, word);
      auto &stored = c.out.storage.back();
      stored.control.insert(stored.control.end(),
                            stored.payload.end() - static_cast<long>(sp.outstanding),
                            stored.payload.end());
      stored.payload.resize(stored.payload.size() - sp.outstanding);
      const auto qp =
          lower_qos_inherited_level(b, c.clock, c.reset, allocated.valid, head,
                                    *allocated.inherited_level, normal.ready, {PipeSlice::Forward});
      const auto qh = lower_qos_level(b, c.clock, c.reset, 1, source_level.value_or(front->now),
                                      c.marker_empty(*front, c.or_(allocated.valid, normal.valid)),
                                      allocated.valid, allocated.ready, normal.valid, normal.ready);
      normal.inherited_level = qp.value;
      pipe.network_inherited_level = qp.value;
      pipe.source_level = qh.value;
      pipe.head_level = normal.data[field("level")];
      pipe.alloc_valid = allocated.valid;
      pipe.alloc_first = allocated.data[field("first")];
      pipe.alloc_ready = allocated.ready;
      pipe.offered_context.assign(normal.data.end() - static_cast<long>(sp.outstanding),
                                  normal.data.end());
      qos_words.insert(qos_words.end(), qp.words.begin(), qp.words.end());
      qos_words.insert(qos_words.end(), qh.words.begin(), qh.words.end());
      if (packets_mode.slice == PipeSlice::None)
        c.drive(front->taken, c.and_(allocated.valid, allocated.ready));
    }
    Channel out{c.wire(1), c.wire(1), normal.data};
    if (pipe.issue)
      out.data.resize(in.data.size());
    const auto route = transfer_route(normal, sp, word);
    const auto [done_r, done_w, read_tag, write_tag] = retire(side, pool);
    if (pipe.issue) {
      pipe.alloc_route = transfer_route(allocated, sp, word);
      pipe.alloc_write = allocated.data[field("write")];
      pipe.alloc_tag = plan.burst_tag_bits ? allocated.data[field("tag")] : c.bit(0);
      pipe.alloc_charge = bytes;
    }
    const auto tag = plan.burst_tag_bits ? normal.data[field("tag")] : c.bit(0);
    std::optional<ValueId> wait_id;
    if (plan.burst_id_bits)
      wait_id = allocated.data[field("id")];
    auto r = lower_marker_contexts(
        b, c.clock, c.reset, normal.valid, normal.data[field("last")], route,
        plan.target_bits + plan.route_class_bits(sp), normal.data[field("write")], tag,
        {sp.outstanding > 1 && pool ? pool->head_waits : c.bit(0),
         sp.outstanding > 1 && pool ? pool->lacks_unit : c.bit(0), wait_id},
        out.ready, {done_r, read_tag}, {done_w, write_tag},
        budget_levels(*sp.qos.shaper, *sp.qos.marker), bytes, sp.outstanding, &pipe);
    if (!pipe.issue && packets_mode.slice == PipeSlice::None)
      c.drive(front->taken, c.and_(normal.valid, r.ready));
    if (front->conflict)
      c.drive(*front->conflict, r.conflict);
    if (front->answered)
      c.drive(*front->answered, c.or_(done_w, done_r));
    if (pipe.issue)
      for (unsigned i = 0; i < sp.outstanding; ++i)
        c.drive(allocation[i], r.allocation[i]);
    r.words.insert(r.words.end(), qos_words.begin(), qos_words.end());
    c.drive(out.valid, r.valid);
    c.drive(normal.ready, r.ready);
    route_upgrade(out, r, sp, word);
    out.data[field("last")] = c.or_(r.upgrade, normal.data[field("last")]);
    if (!sp.apb)
      out.data[field("first")] = c.or_(r.upgrade, normal.data[field("first")]);
    out.data[field("source")] =
        b.select(r.upgrade, b.constant(plan.source_bits, 2 * si + 1), normal.data[field("source")]);
    out.data[field("level")] = r.head_level;
    out.data[field("upgrade")] = r.upgrade;
    if (c.inherited_level_width())
      out.inherited_level = r.inherited_level;
    c.out.storage.push_back({key + "/marker", c.clock,
                             r.routes.empty() ? std::vector{r.route} : r.routes, r.words, r.charged,
                             r.charged});
    for (const auto &[name, value] : r.bindings)
      c.bind(key + "/marker." + name, value);
    c.bind(key + "/request.packet_upgrade", r.upgrade);
    c.bind("dep/" + key + "/marker.in.ready", normal.ready);
    c.bind("dep/" + key + "/marker.out.ready", out.ready);
    if (auto *zone = c.region(key))
      zone->idle.push_back(r.idle);
    return out;
  }

  Channel schedule(unsigned si, const Channel &in, const SourceSide &side, unsigned word,
                   ValueId bytes, const std::optional<Compose::Pool> &pool, MarkerFront *front,
                   const LinkPipeline &packets_mode, const LinkPipeline &issue_mode,
                   std::optional<ValueId> source_level, std::vector<ValueId> qos_words) {
    if (front)
      return schedule_piped(si, in, side, word, bytes, pool, front, packets_mode, issue_mode,
                            source_level, std::move(qos_words));
    const auto key = "source/" + plan.sources[si].name;
    const auto field = [&](const char *name) { return c.burst_field_index(false, word, name); };
    Channel out{c.wire(1), c.wire(1), in.data};
    const auto &sp = plan.sources[si];
    const auto route = transfer_route(in, sp, word);
    const auto [done_r, done_w, read_tag, write_tag] = retire(side, pool);
    // A source with several transfers in flight keeps a context per transfer, found again by the
    // response's direction and slot (tag).
    const auto r =
        sp.outstanding > 1 && !sp.apb
            ? lower_marker_contexts(
                  b, c.clock, c.reset, in.valid, in.data[field("last")], route,
                  plan.target_bits + plan.route_class_bits(sp), in.data[field("write")],
                  in.data[field("tag")],
                  {pool ? pool->head_waits : c.bit(0), pool ? pool->lacks_unit : c.bit(0),
                   plan.burst_id_bits ? std::optional{in.data[field("id")]} : std::nullopt},
                  out.ready, {done_r, read_tag}, {done_w, write_tag},
                  budget_levels(*sp.qos.shaper, *sp.qos.marker), bytes, sp.outstanding)
            : lower_marker(b, c.clock, c.reset, in.valid, in.data[field("last")], route, out.ready,
                           c.or_(done_w, done_r), budget_levels(*sp.qos.shaper, *sp.qos.marker),
                           bytes);
    c.drive(out.valid, r.valid);
    c.drive(in.ready, r.ready);
    route_upgrade(out, r, sp, word);
    out.data[field("last")] = c.or_(r.upgrade, in.data[field("last")]);
    if (!plan.sources[si].apb)
      out.data[field("first")] = c.or_(r.upgrade, in.data[field("first")]);
    out.data[field("source")] =
        b.select(r.upgrade, b.constant(plan.source_bits, 2 * si + 1), in.data[field("source")]);
    // The packet carries its level and the upgrade mark; the output drives an inherited level
    // of the marker's arbitration level.
    out.data[field("level")] = r.head_level;
    out.data[field("upgrade")] = r.upgrade;
    if (c.inherited_level_width())
      out.inherited_level = c.inherited_level_of(r.level);
    c.out.storage.push_back({key + "/marker", c.clock,
                             r.routes.empty() ? std::vector{r.route} : r.routes, r.words, r.charged,
                             r.charged});
    for (const auto &[name, value] : r.bindings)
      c.bind(key + "/marker." + name, value);
    c.bind(key + "/request.packet_upgrade", r.upgrade);
    c.bind("dep/" + key + "/marker.in.ready", in.ready);
    c.bind("dep/" + key + "/marker.out.ready", out.ready);
    if (auto *zone = c.region(key))
      zone->idle.push_back(r.idle);
    return out;
  }

  // The storage records of a source's write and read engines (axi4_initiator.cpp): descriptor,
  // slot and queued-descriptor words with the converter's and splitter's words of the direction,
  // then the return staging (the B response register, the one-beat R skid).
  static void ahb5_source_names(std::vector<std::string> &fields, const SourcePlan &sp) {
    if (sp.ahb5) {
      if (sp.hnonsec)
        fields.push_back("ahb.nonsecure");
      if (sp.hmaster_bits)
        fields.push_back("ahb.master");
      if (sp.hexcl)
        fields.push_back("ahb.exclusive");
      if (sp.user_bits)
        fields.push_back("ahb.user");
    }
  }
  static void wishbone_words(const Imported &ep, Names &words) {
    for (const auto &[name, value] : ep.states)
      if (name.starts_with("wb."))
        (name.starts_with("wb.response.") && (name.ends_with(".data") || name.ends_with(".error"))
             ? words.first
             : words.second)
            .push_back(name);
  }
  ValueId source_write_consume(const SourcePlan &sp, const Imported &ep) {
    if (sp.external_protocol == Protocol::Wishbone)
      return ep.bound.at("wb.b_take");
    if (adapted_source(sp))
      return ep.bound.at("wr.b_take");
    return c.and_(ep.axi.at("bvalid"), ep.axi.at("bready"));
  }
  void register_tilelink_storage(const Imported &ep, const std::string &key,
                                 std::set<std::string> &assigned) {
    Names words;
    for (const auto &[name, value] : ep.states)
      if (name.starts_with("tl."))
        words.first.push_back(name);
    if (words.first.empty())
      return;
    std::vector<ValueId> payload, control;
    consume_states(ep, words, assigned, payload, control);
    c.out.storage.push_back({key + "/tilelink", c.clock, payload, control, ep.bound.at("tl.a_take"),
                             ep.bound.at("tl.d_take")});
  }

  void source_slot_names(Names &words, const SourcePlan &sp, const Imported &ep,
                         const std::string &dir, bool read) {
    auto &[fields, controls] = words;
    const auto &states = ep.states;
    // A slot's write poison or read prefix is payload. Slot flags, the ID table, the tags,
    // the read's local beat and the B staging flag are control.
    for (unsigned k = 0; k < sp.engine_slots; ++k) {
      const auto at = dir + ".s" + std::to_string(k) + ".";
      const auto payload = at + std::array{"poison", "prefix"}[read];
      if (states.contains(payload))
        fields.push_back(payload);
      if (states.contains(at + "echo"))
        fields.push_back(at + "echo");
      if (states.contains(at + "match"))
        fields.push_back(at + "match");
      if (states.contains(at + "persist"))
        fields.push_back(at + "persist");
      if (states.contains(at + "tf"))
        controls.push_back(at + "tf");
      if (states.contains(at + "is_atomic"))
        controls.push_back(at + "is_atomic");
      // An atomic's read slot names its write slot, which stays owed until that R.
      if (states.contains(at + "pair_write"))
        controls.push_back(at + "pair_write");
      if (states.contains(at + "pair_owed"))
        controls.push_back(at + "pair_owed");
      controls.push_back(at + "valid");
      if (states.contains(at + "id"))
        controls.push_back(at + "id");
      if (states.contains(at + "dest"))
        controls.push_back(at + "dest");
    }
    if (states.contains(dir + ".i0.count")) {
      for (unsigned j = 0; j < sp.outstanding_ids; ++j) {
        const auto at = dir + ".i" + std::to_string(j) + ".";
        controls.push_back(at + "count");
        if (plan.burst_id_bits)
          controls.push_back(at + "id");
        controls.push_back(at + "dest");
      }
    }
    if (!read)
      controls.insert(controls.end(), {"wr.tag", "wr.b_full"});
  }

  void register_source_storage(unsigned si, const SourceSide &side, const Imported &converter,
                               const Imported &splitter) {
    const auto &sp = plan.sources[si];
    const auto key = "source/" + sp.name;
    const unsigned outstanding = sp.engine_slots;
    const bool lite = sp.protocol == Protocol::Axi4Lite, id = plan.burst_id_bits != 0;
    const auto &bound = side.ep.bound;
    const auto &states = side.ep.states;
    std::set<std::string> assigned;
    // A tracked engine's slot flags.
    auto slots_taken = [&](const std::string &prefix) {
      auto taken = states.at(prefix + ".s0.valid");
      for (unsigned k = 1; k < outstanding; ++k)
        taken = c.or_(taken, states.at(prefix + ".s" + std::to_string(k) + ".valid"));
      return taken;
    };
    const bool staged_one = outstanding == 1 && states.contains("wr.b_full");
    for (const bool read : {false, true}) {
      const std::string dir = read ? "rr" : "wr";
      const auto way = read ? "read" : "write";
      const auto state = states.at(dir + ".state");
      ValueId capture, consume, full;
      if (!read) {
        consume = source_write_consume(sp, side.ep);
        capture = bound.at("wr.aw_fire");
        if (lite)
          capture = c.or_(c.and_(capture, c.not_(states.at("wr.beat_full"))),
                          c.and_(bound.at("wr.accept"), c.eq(state, 0)));
        full = c.not_(c.eq(state, 0));
        if (lite)
          full = c.or_(full, states.at("wr.beat_full"));
        // A tracked engine holds bursts while any slot is taken.
        if (outstanding > 1)
          full = c.or_(full, slots_taken("wr"));
      } else {
        // A tracked engine completes a burst when the face accepts its last
        // beat (rr.pop).
        capture = bound.at("rr.ar_fire");
        consume = outstanding > 1 ? bound.at("rr.pop")
                  : sp.apb        ? bound.at("rr.accept")
                                  : c.and_(bound.at("rr.accept"), bound.at("rr.rlast"));
        full = outstanding > 1 ? c.or_(c.not_(c.eq(state, 0)), slots_taken("rr"))
                               : c.not_(c.eq(state, 0));
      }
      // An engine of one burst holds it until its staged response leaves.
      if (staged_one)
        full = c.or_(full, states.at(read ? "rr.rsp_full" : "wr.b_full"));
      if (states.contains("wr.local_r_active"))
        full = c.or_(full, states.at("wr.local_r_active"));
      c.bind(key + "/" + way + ".capture", capture);
      c.bind(key + "/" + way + ".transfer", bound.at(read ? "rr.emit_fire" : "wr.transfer"));
      c.bind(key + "/" + way + ".deliver", bound.at(read ? "rr.rsp_load" : "wr.wrsp_fire"));
      c.bind(key + "/" + way + ".consume", consume);
      c.bind(key + "/" + way + ".full", full);
      Names words;
      auto &[fields, controls] = words;
      const bool mapped = !sp.qos.axqos_map.empty();
      if (!sp.apb) {
        std::vector<std::string> desc;
        add_descriptor(desc, dir + ".desc.", id, plan.burst_user_bits, mapped,
                       plan.burst_audit_bits != 0,
                       coherence_checked(axi5_request_ports(sp.axi5)) ||
                           (sp.axi5 && sp.axi5->mte != Axi5Tagging::None));
        std::ranges::copy_if(desc, std::back_inserter(fields),
                             [&](const auto &name) { return states.contains(name); });
      }
      if (states.contains(dir + ".desc.tag_op"))
        fields.push_back(dir + ".desc.tag_op");
      if (states.contains(dir + ".desc.echo"))
        fields.push_back(dir + ".desc.echo");
      if (!read && states.contains("wr.desc.atop"))
        fields.push_back("wr.desc.atop");
      if (states.contains(dir + ".desc.persist"))
        fields.push_back(dir + ".desc.persist");
      add_source_progress(words, side.ep, sp, read);
      plane_words(side.ep.states, dir, words);
      if (read)
        wishbone_words(side.ep, words);
      // The AHB face's data phase and its open piece count with the read engine: its R readiness
      // reads them, and its B readiness is constant.
      if (read && sp.ahb) {
        fields.insert(fields.end(), {"ahb.addr", "ahb.write", "ahb.size", "ahb.burst", "ahb.prot",
                                     "ahb.lock", "ahb.first"});
        ahb5_source_names(fields, sp);
        controls.insert(controls.end(), {"ahb.phase", "ahb.sent", "ahb.done", "ahb.err", "ahb.end",
                                         "ahb.left", "ahb.flight", "ahb.open_write"});
      }
      if (outstanding > 1)
        source_slot_names(words, sp, side.ep, dir, read);
      std::vector<ValueId> payload, control;
      consume_states(side.ep, words, assigned, payload, control);
      for (const auto *part : {&converter, &splitter})
        for (const auto &[name, q] : part->states)
          if (name.starts_with(read ? "r." : "w."))
            payload.push_back(q);
      if (read)
        control.insert(control.end(), side.read_expand.begin(), side.read_expand.end());
      // The shared pool and its per-tag bookkeeping count with the read engine's controls, with
      // the target of the last packet head the merger passed (hold_packets).
      if (read && side.pool) {
        control.insert(control.end(), side.last_target.begin(), side.last_target.end());
        control.push_back(side.pool->count);
        if (b.ir.values.at(side.pool->narrow_held.index).op == Op::State)
          control.push_back(side.pool->narrow_held);
        if (b.ir.values.at(side.pool->piece_wait.index).op == Op::State)
          control.push_back(side.pool->piece_wait);
        if (side.pool->head_held)
          control.push_back(*side.pool->head_held);
        if (side.pool->pending)
          control.push_back(*side.pool->pending);
        for (const auto &units : side.pool->units)
          for (const auto &u : units) {
            control.insert(control.end(), {u.packets, u.whole, u.narrow});
            if (u.atomic_r)
              control.push_back(*u.atomic_r);
            if (u.pair_tag)
              control.push_back(*u.pair_tag);
          }
        control.insert(control.end(), side.pool->id_count.begin(), side.pool->id_count.end());
        control.insert(control.end(), side.pool->id_key.begin(), side.pool->id_key.end());
        control.insert(control.end(), side.pool->more.begin(), side.pool->more.end());
      }
      c.out.storage.push_back({key + "/" + way, c.clock, payload, control, capture, consume});
      Names staging;
      if (!read) {
        staging.first = {"wr.bresp"};
        if (plan.burst_response_user_bits)
          staging.first.push_back("wr.b_user");
        if (states.contains("wr.rsp_echo"))
          staging.first.push_back("wr.rsp_echo");
        if (states.contains("wr.b_trace"))
          staging.first.push_back("wr.b_trace");
        if (states.contains("wr.b_tagmatch"))
          staging.first.push_back("wr.b_tagmatch");
        if (states.contains("wr.b_persist"))
          staging.first.push_back("wr.b_persist");
        if (staged_one)
          staging.second.push_back("wr.b_full");
      } else {
        staging.first = {"rr.rsp_data", "rr.rsp_result", "rr.rsp_error", "rr.rsp_last"};
        if (sp.data_user_bits || data_side(plan, sp.axi5, sp.data_user_bits))
          staging.first.push_back("rr.rsp_data_user");
        if (states.contains("rr.rsp_granules"))
          staging.first.push_back("rr.rsp_granules");
        if (plan.exclusive)
          staging.first.push_back("rr.rsp_exclusive_okay");
        if (plan.burst_response_user_bits)
          staging.first.push_back("rr.rsp_user");
        if (states.contains("rr.rsp_echo"))
          staging.first.push_back("rr.rsp_echo");
        staging.second = {"rr.rsp_full"};
      }
      for (const auto &name : {dir + ".rsp_id", dir + ".pslverr", dir + ".prdata_read",
                               dir + ".prdata_lane", dir + ".pruser_lane"})
        if (side.ep.states.contains(name))
          staging.second.push_back(name);
      std::vector<ValueId> staged, staged_control;
      consume_states(side.ep, staging, assigned, staged, staged_control);
      c.out.storage.push_back({key + "/" + way + "/return", c.clock, staged, staged_control,
                               bound.at(read ? "rr.rsp_load" : "wr.wrsp_fire"),
                               read ? bound.at("rr.accept") : consume});
    }
    register_tilelink_storage(side.ep, key, assigned);
    if (assigned.size() != side.ep.states.size())
      throw std::logic_error("Unowned initiator state word at " + key);
  }

  // A class is a pure function of the transaction's captured ID on both directions.
  ValueId flow_of(unsigned si, ValueId id) {
    const auto &sp = plan.sources[si];
    if (sp.flows.size() < 2)
      return b.constant(plan.burst_path_bits, 0);
    std::vector<ValueId> values;
    for (unsigned k = 0; k < sp.flows.size(); ++k)
      values.push_back(b.constant(plan.burst_path_bits, k));
    return class_value(b, id, sp.id_ranges, values);
  }
  // The return path of a target's response (message.hpp point 14) from its source and AxID: of
  // the target's response route to that source and flow.
  ValueId return_of(const std::string &target, const Channel &response,
                    std::optional<ValueId> flow_hint = std::nullopt) {
    const auto &g = plan.exchange.response;
    const auto source = response.data[c.endpoint_field_index(true, "source")];
    auto path = b.constant(plan.burst_path_bits, 0);
    std::map<unsigned, ValueId> flows;
    std::optional<ValueId> target_path = flow_hint;
    for (const auto &route : g.routes) {
      const auto value = return_path(g, route);
      if (route.entry != target || !value)
        continue;
      // A target of several flows: the flow of the mapping holding the response address.
      if (route.target_path && !target_path)
        target_path =
            flow_at(plan.target(target), response.data[c.endpoint_field_index(true, "address")]);
      const auto si = static_cast<unsigned>(
          std::ranges::find(plan.sources, route.exit, &SourcePlan::name) - plan.sources.begin());
      auto hit = c.or_(c.eq(source, 2 * si), c.eq(source, 2 * si + 1));
      if (!route.flows.empty() && route.flows.size() < plan.sources[si].flows.size()) {
        if (!flows.contains(si))
          flows[si] = flow_of(si, response.data[c.endpoint_field_index(true, "id")]);
        hit = c.and_(hit, std::accumulate(route.flows.begin(), route.flows.end(), c.bit(0),
                                          [&](ValueId any, unsigned k) {
                                            return c.or_(any, c.eq(flows.at(si), k));
                                          }));
      }
      if (route.target_path)
        hit = c.and_(hit, c.eq(*target_path, *route.target_path));
      path = b.select(hit, b.constant(plan.burst_path_bits, value), path);
    }
    // A response of a flow pair the matrix leaves out (only a miss has one) returns over the
    // source's miss route. A miss answer of a connected pair takes that pair's own route, behind
    // the earlier responses of its AxID.
    for (unsigned si = 0; si < plan.sources.size(); ++si) {
      const auto &sp = plan.sources[si];
      const auto missed = miss_route(plan, sp.name);
      if (!missed || plan.targets[missed->target].name != target)
        continue;
      const auto route = std::ranges::find_if(g.routes, [&](const SwitchRoute &r) {
        return r.entry == target && r.exit == sp.name &&
               r.target_path.value_or(0) == missed->target_path &&
               (r.flows.empty() ||
                std::ranges::find(r.flows, missed->source_path) != r.flows.end());
      });
      auto other = c.bit(0);
      bool any = false;
      const auto &tp = plan.target(target);
      for (unsigned f = 0; f < std::max<std::size_t>(1, sp.flows.size()); ++f)
        for (unsigned k = 0; k < tp.flows; ++k)
          if (!(reaching_flows(plan, sp.name, target, k) >> f & 1)) {
            any = true;
            auto pair = c.bit(1);
            if (sp.flows.size() > 1) {
              if (!flows.contains(si))
                flows[si] = flow_of(si, response.data[c.endpoint_field_index(true, "id")]);
              pair = c.eq(flows.at(si), f);
            }
            if (tp.flows > 1) {
              if (!target_path)
                target_path = flow_at(tp, response.data[c.endpoint_field_index(true, "address")]);
              pair = c.and_(pair, c.eq(*target_path, k));
            }
            other = c.or_(other, pair);
          }
      if (route == g.routes.end() || !any)
        continue;
      path = b.select(c.and_(c.or_(c.eq(source, 2 * si), c.eq(source, 2 * si + 1)), other),
                      b.constant(plan.burst_path_bits, return_path(g, *route)), path);
    }
    return path;
  }

  // The target flow of a transport address: that of the routing window holding it, else of the
  // last window in base order, as the outlet decodes it (mapping_decode::flow).
  ValueId flow_at(const TargetPlan &tp, ValueId address) {
    std::vector<std::pair<AddressWindow, unsigned>> rows;
    for (const auto &m : tp.mappings)
      std::ranges::transform(m.routes, std::back_inserter(rows),
                             [&](const AddressWindow &r) { return std::pair{r, m.flow}; });
    std::ranges::sort(rows, {}, [](const auto &x) { return x.first.base; });
    const auto bits = b.ir.values.at(address.index).width, width = tp.flow_bits();
    if (tp.stripes.empty()) {
      auto flow = b.constant(width, rows.back().second);
      for (auto k = rows.size() - 1; k-- > 0;) {
        const auto &[w, f] = rows[k];
        const auto offset = b.binary(Op::Subtract, address, b.constant(bits, w.base));
        flow = b.select(b.binary(Op::UnsignedLess, offset, b.constant(bits, w.size)),
                        b.constant(width, f), flow);
      }
      return flow;
    }
    auto flow = b.constant(width, tp.stripes.back().flow);
    for (auto k = tp.stripes.size() - 1; k-- > 0;) {
      const auto &ts = tp.stripes[k];
      const unsigned g = static_cast<unsigned>(std::countr_zero(ts.stripe_bytes));
      const unsigned m_bits = static_cast<unsigned>(std::countr_zero(ts.members));
      const auto member = c.eq(b.slice(address, g, m_bits), ts.member_index);
      const auto hit =
          bits < 64 && ts.window.size == (std::uint64_t{1} << bits)
              ? member
              : c.and_(mapping_decode::stripe_hit(b, address, bits, ts.window, g, ts.members),
                       member);
      flow = b.select(hit, b.constant(width, ts.flow), flow);
    }
    for (auto k = rows.size(); k-- > 0;) {
      const auto &[w, f] = rows[k];
      const auto offset = b.binary(Op::Subtract, address, b.constant(bits, w.base));
      flow = b.select(b.binary(Op::UnsignedLess, offset, b.constant(bits, w.size)),
                      b.constant(width, f), flow);
    }
    return flow;
  }
  // A request destination: a target, or one flow of a target of several.
  static std::string destination(const std::string &target, std::optional<unsigned> flow) {
    return flow ? target + "/" + std::to_string(*flow) : target;
  }
  // The request destinations (message.hpp point 16): each target, each flow of a target of
  // several, with its routing windows; a request's target field holds its index here.
  std::vector<std::pair<std::string, std::vector<AddressWindow>>> request_destinations() const {
    std::vector<std::pair<std::string, std::vector<AddressWindow>>> out;
    for (const auto &t : plan.targets)
      for (unsigned f = 0; f < t.flows; ++f) {
        const auto flow = t.flows > 1 ? std::optional{f} : std::nullopt;
        out.emplace_back(destination(t.name, flow), t.routes(flow));
      }
    return out;
  }
  // A decision over a field's bits that is 1 on the blocks marked on, 0 on those marked off and
  // free elsewhere. A block is the aligned [base, base + 2^bits); the blocks are disjoint. The
  // decision tests a bit only where the two halves below it decide differently, and alike
  // decisions are one node (decision_nodes), so a field the blocks follow bit for bit decides by
  // that bit alone.
  struct DecisionBlock {
    std::uint64_t base;
    unsigned bits;
    bool on;
  };
  static constexpr int decision_free = -1, decision_zero = -2, decision_one = -3;
  struct DecisionNode {
    unsigned bit;
    int high, low;
    auto operator<=>(const DecisionNode &) const = default;
  };
  std::vector<DecisionNode> decision_nodes;
  std::map<DecisionNode, int> decision_index;
  // The decision of the blocks inside one aligned span of 2^bits values (bases relative to it).
  int decision(std::span<const DecisionBlock> blocks, unsigned bits) {
    if (blocks.empty())
      return decision_free;
    if (std::ranges::all_of(blocks, [&](const auto &k) { return k.on == blocks.front().on; }))
      return blocks.front().on ? decision_one : decision_zero;
    if (std::ranges::any_of(blocks, [&](const auto &k) { return k.bits >= bits; }))
      throw std::logic_error("Decision blocks overlap");
    const auto half = std::uint64_t{1} << (bits - 1);
    std::vector<DecisionBlock> low, high;
    for (const auto &k : blocks)
      (k.base < half ? low : high).push_back({k.base & (half - 1), k.bits, k.on});
    const auto h = decision(high, bits - 1), l = decision(low, bits - 1);
    if (h == decision_free || h == l)
      return l;
    if (l == decision_free)
      return h;
    const DecisionNode node{bits - 1, h, l};
    const auto [at, fresh] =
        decision_index.try_emplace(node, static_cast<int>(decision_nodes.size()));
    if (fresh)
      decision_nodes.push_back(node);
    return at->second;
  }
  // The decisions over one value: each node, bit and inverted bit made once.
  struct Decided {
    ValueId value{};
    std::map<int, ValueId> nodes = {};
    std::map<unsigned, ValueId> bits = {}, inverted = {};
  };
  ValueId decide(Decided &d, int root) {
    if (root < 0)
      return c.bit(root == decision_one ? 1 : 0);
    if (const auto at = d.nodes.find(root); at != d.nodes.end())
      return at->second;
    const auto node = decision_nodes[static_cast<std::size_t>(root)];
    auto test = [&] {
      const auto [at, fresh] = d.bits.try_emplace(node.bit);
      if (fresh)
        at->second =
            b.ir.values.at(d.value.index).width == 1 ? d.value : b.slice(d.value, node.bit, 1);
      return at->second;
    };
    auto inverted = [&] {
      const auto [at, fresh] = d.inverted.try_emplace(node.bit);
      if (fresh)
        at->second = c.not_(test());
      return at->second;
    };
    const auto high = node.high, low = node.low;
    ValueId out;
    if (high == decision_one && low == decision_zero)
      out = test();
    else if (high == decision_zero && low == decision_one)
      out = inverted();
    else if (high == decision_one)
      out = c.or_(test(), decide(d, low));
    else if (high == decision_zero)
      out = c.and_(inverted(), decide(d, low));
    else if (low == decision_zero)
      out = c.and_(test(), decide(d, high));
    else if (low == decision_one)
      out = c.or_(inverted(), decide(d, high));
    else
      out = b.select(test(), decide(d, high), decide(d, low));
    return d.nodes[root] = out;
  }
  // The address windows of request destinations as decision blocks: each window split into
  // aligned power-of-two blocks, marked on for the destinations `here`.
  static void window_blocks(std::vector<DecisionBlock> &blocks,
                            const std::vector<AddressWindow> &windows, bool on) {
    for (const auto &w : windows)
      for (auto at = w.base; at < w.base + w.size;) {
        auto size = at ? at & ~(at - 1) : std::uint64_t{1} << 63;
        while (at + size > w.base + w.size)
          size /= 2;
        blocks.push_back({at, static_cast<unsigned>(std::countr_zero(size)), on});
        at += size;
      }
  }
  // The decisions of each target index bit over the global address, per set of reached
  // destinations (alike for every source that reaches the same ones).
  std::map<std::pair<unsigned, std::set<unsigned>>, std::vector<int>> index_decisions;
  // The destination index a source's request carries into the network (message.hpp point 16),
  // decoded from its global address over the destinations the source reaches: every request it
  // sends lies in one of their windows (a decode miss moves into its default target's), each
  // index bit telling the reached destinations with it set from those without.
  ValueId route_target(unsigned si, ValueId address) {
    const auto all = request_destinations();
    std::set<unsigned> reached;
    for (const auto &route : plan.exchange.request.routes)
      if (route.entry == plan.sources[si].name)
        reached.insert(static_cast<unsigned>(
            std::ranges::find(all, destination(route.exit, route.target_path),
                              &std::pair<std::string, std::vector<AddressWindow>>::first) -
            all.begin()));
    const auto width = b.ir.values.at(address.index).width;
    auto [roots, fresh] = index_decisions.try_emplace({width, reached});
    if (fresh) {
      for (unsigned k = 0; k < plan.target_bits; ++k) {
        std::vector<DecisionBlock> blocks;
        for (const auto t : reached)
          window_blocks(blocks, all[t].second, (t >> k & 1) != 0);
        std::ranges::sort(blocks, {}, &DecisionBlock::base);
        const auto root = decision(blocks, width);
        roots->second.push_back(root == decision_free ? decision_zero : root);
      }
    }
    Decided decided{address};
    std::vector<ValueId> bits;
    std::ranges::transform(roots->second, std::back_inserter(bits),
                           [&](int root) { return decide(decided, root); });
    auto result = std::accumulate(std::next(bits.begin()), bits.end(), bits.front(),
                                  [&](ValueId low, ValueId bit) { return b.concat(bit, low); });
    if (plan.stripes.empty())
      return result;
    const auto &source = plan.sources[si].name;
    for (const auto &stripe : plan.stripes) {
      if (!stripe_reaches(plan, source, stripe))
        continue;
      const unsigned g = static_cast<unsigned>(std::countr_zero(stripe.stripe_bytes));
      std::vector<unsigned> table;
      table.reserve(stripe.members.size());
      std::ranges::transform(stripe.members, std::back_inserter(table),
                             [&](const auto &m) { return plan.flow_group(m.target, m.flow); });
      const auto dest = mapping_decode::member_table(b, address, g, table, plan.target_bits);
      if (stripe.window.size == (std::uint64_t{1} << width)) {
        result = dest;
      } else {
        const auto hit = mapping_decode::stripe_hit(b, address, width, stripe.window, g,
                                                    static_cast<unsigned>(stripe.members.size()));
        result = b.select(hit, dest, result);
      }
    }
    return result;
  }
  // The destinations a switch input carries that leave by this output: the selection of one
  // candidate. A response route is the source slot (2i writes, 2i + 1 reads), a request route the
  // target index. carried maps each destination to the outputs its routes leave by and the entries
  // of each; a request destination split over several outputs also compares the source slot.
  ValueId switch_select(const SwitchGraphPlan &g, const std::string &node, const std::string &input,
                        const SwitchOutputPlan &output, ValueId route, ValueId source,
                        std::optional<ValueId> path, const std::map<std::string, Leaving> &carried,
                        bool read) {
    const bool response = g.graph.response;
    const auto key = (output.endpoint ? "endpoint/" : "node/") + output.output;
    // Request destinations are targets, each flow of a target of several (destination()).
    std::vector<std::string> destinations;
    if (response)
      destinations = names(plan.sources);
    else
      std::ranges::transform(request_destinations(), std::back_inserter(destinations),
                             [](const auto &d) { return d.first; });
    auto hit = [&](ValueId flow, unsigned i) {
      return c.or_(c.eq(flow, 2 * i), c.eq(flow, 2 * i + 1));
    };
    auto routed = [&](unsigned i) { return response ? hit(route, i) : c.eq(route, i); };
    // Of the destinations this input carries, the output takes
    // `here` and the other outputs `elsewhere`. With nothing
    // elsewhere the selection is constant; otherwise it compares
    // the shorter list (inverted when it is `elsewhere`).
    std::vector<unsigned> here, elsewhere, split;
    for (unsigned i = 0; i < destinations.size(); ++i)
      if (const auto at = carried.find(destinations[i]); at != carried.end()) {
        if (at->second.size() > 1 && at->second.contains(key))
          split.push_back(i);
        (at->second.size() == 1 && at->second.contains(key) ? here : elsewhere).push_back(i);
      }
    if (!split.empty() && response && !path)
      throw std::logic_error("Response routes split at " + node + " without a route path");
    // Of a split destination, the route paths that leave by this output.
    auto paths = [&](unsigned i, auto keep) {
      auto any = c.bit(0);
      std::set<unsigned> seen;
      for (const auto &[entry, value] : carried.at(destinations[i]).at(key))
        if (keep(entry) && seen.insert(value).second)
          any = c.or_(any, c.eq(*path, value));
      return any;
    };
    const auto &compared = here.size() <= elsewhere.size() ? here : elsewhere;
    auto selected = c.bit(elsewhere.empty() ? 1 : 0);
    if (response || elsewhere.empty()) {
      selected = std::accumulate(compared.begin(), compared.end(), selected,
                                 [&](ValueId any, unsigned i) { return c.or_(any, routed(i)); });
      if (!elsewhere.empty() && here.size() > elsewhere.size())
        selected = c.not_(selected);
    } else {
      // A request decides on the target index bits that tell `here` from `elsewhere`.
      std::vector<DecisionBlock> blocks;
      for (const auto *set : {&here, &elsewhere})
        std::ranges::transform(*set, std::back_inserter(blocks),
                               [&](unsigned i) { return DecisionBlock{i, 0, set == &here}; });
      std::ranges::sort(blocks, {}, &DecisionBlock::base);
      Decided decided{route};
      selected = decide(decided, decision(blocks, plan.target_bits));
    }
    // A split destination: its return paths, or the sources (and with a route path, their flows)
    // whose routes toward it leave by this output.
    const auto sources = names(plan.sources);
    for (const auto i : split) {
      if (response) {
        selected =
            c.or_(selected, c.and_(routed(i), paths(i, [](const std::string &) { return true; })));
        continue;
      }
      std::set<std::string> entries;
      for (const auto &leaving : carried.at(destinations[i]).at(key))
        entries.insert(leaving.first);
      const auto from = std::accumulate(
          entries.begin(), entries.end(), c.bit(0), [&](ValueId any, const std::string &entry) {
            const auto si =
                static_cast<unsigned>(std::ranges::find(sources, entry) - sources.begin());
            auto term = hit(source, si);
            if (path && plan.sources[si].flows.size() > 1)
              term =
                  c.and_(term, paths(i, [&](const std::string &other) { return other == entry; }));
            return c.or_(any, term);
          });
      selected = c.or_(selected, c.and_(routed(i), from));
    }
    // Queued sources: the selection and its route operand, for the
    // destination self-check over this switch's own logic.
    if (!response &&
        std::ranges::any_of(plan.sources, [](const auto &s) { return s.outstanding > 1; })) {
      const auto at = path_lane("decode/graph/" + g.scope() + node + ">" +
                                    (output.endpoint ? "endpoint/" : "node/") + output.output,
                                read);
      c.bind(at + ".select/" + input, selected);
      c.bind(at + ".route/" + input, route);
      if (!split.empty())
        c.bind(at + ".source/" + input, source);
      if (!split.empty() && path)
        c.bind(at + ".path/" + input, *path);
    }
    return selected;
  }

  // An arbitrated candidate's flow and head marker, named for inspection with its level.
  void name_candidate(const std::string &at, const SwitchOutputPlan &output, std::size_t k,
                      const Channel &in, bool response, unsigned word) {
    if (!c.inherited_level_width() || !plan.source_bits || output.inputs.size() < 2)
      return;
    const auto field = [&](const char *name) {
      return in.data[c.burst_field_index(response, word, name)];
    };
    c.bind(at + ".flow" + std::to_string(k), field("source"));
    c.bind(at + ".first" + std::to_string(k), field("first"));
  }
  using SwitchInput = std::pair<std::string, std::string>;
  using SwitchChannels = std::map<SwitchInput, PathChannels>;
  // Per switch input and lane (write, read): the ready of each output that selects it.
  using SwitchReadies = std::map<SwitchInput, std::array<std::vector<ValueId>, 2>>;
  using SwitchRoutes = std::map<SwitchInput, std::map<std::string, Leaving>>;

  // One physical switch output chooses its destination candidates and grants one packet.
  Channel switch_output(const SwitchGraphPlan &g, const SwitchOutputPlan &output,
                        const SwitchRoutes &carried, const SwitchChannels &incoming,
                        SwitchReadies &readies, bool read) {
    const auto &node = output.node;
    const bool response = g.graph.response;
    const auto prefix = g.scope();
    const auto at = path_lane(
        prefix + node + ">" + (output.endpoint ? "endpoint/" : "node/") + output.output, read);
    const Builder::Step step(b, "switch/" + at);
    const auto widths = c.burst_fragment_widths(response, word_of(node));
    const auto last = c.burst_field_index(response, word_of(node), "last");
    const bool routed = response || plan.target_bits;
    const auto route =
        routed ? c.burst_field_index(response, word_of(node), response ? "source" : "target") : 0;
    c.select_object(prefix + node);
    // An arbiter's state moves only while a candidate is valid.
    auto *gated = output.inputs.size() > 1 ? c.region(prefix + node) : nullptr;
    const auto first = b.ir.states.size();
    std::vector<Channel> candidates;
    for (const auto &key : output.inputs) {
      const auto &in = incoming.at({node, key}).lane(read);
      c.consume(gated, prefix + node, in.valid);
      const auto &leaving = carried.at({node, key});
      // The source slot field, compared only where routes toward one target split.
      const bool split = std::ranges::any_of(
          leaving, [](const auto &destination) { return destination.second.size() > 1; });
      const auto selected = switch_select(
          g, node, key, output, routed ? in.data[route] : c.bit(0),
          split ? in.data[c.burst_field_index(false, word_of(node), "source")] : c.bit(0),
          split && plan.burst_path_bits
              ? std::optional{in.data[c.burst_field_index(response, word_of(node), "path")]}
              : std::nullopt,
          leaving, read);
      auto filtered = c.channel(widths);
      c.drive(filtered.valid, c.and_(in.valid, selected));
      for (std::size_t f = 0; f < widths.size(); ++f)
        c.drive(filtered.data[f], in.data[f]);
      // An input drives an inherited level only on the output its packet takes.
      if (in.inherited_level)
        filtered.inherited_level = c.masked(*in.inherited_level, selected);
      readies[{node, key}][read].push_back(c.and_(selected, filtered.ready));
      // The hop of this input through this output and its selection, named for inspection.
      const auto hop = "graph/" + at + ".hop/" + key;
      c.bind(hop + ".valid", filtered.valid);
      c.bind(hop + ".ready", filtered.ready);
      c.bind(hop + ".select", selected);
      name_candidate(hop.substr(0, hop.find(".hop/")), output, candidates.size(), in, response,
                     word_of(node));
      c.name_channel("switch/" + at + "/in/" + key, filtered, std::pair{response, word_of(node)});
      candidates.push_back(filtered);
    }
    auto sink = c.channel(widths);
    const auto id = "graph/" + at;
    const auto arbiter = plan.arbiters.find(at);
    if ((arbiter == plan.arbiters.end()) != (candidates.size() < 2))
      throw std::logic_error("Unplanned arbiter at " + id);
    c.graph_merge(id, candidates, sink, last,
                  arbiter == plan.arbiters.end() ? treadle::Spec{} : arbiter->second.spec,
                  response);
    c.name_channel("switch/" + at + "/out", sink, std::pair{response, word_of(node)});
    if (gated)
      gated->claim(b, first);
    // A single candidate passes through: the sink keeps its producer.
    const auto from =
        c.producers[incoming.at({node, output.inputs.front()}).lane(read).valid.index];
    c.producers[sink.valid.index] = output.inputs.size() > 1 ? prefix + node : from;
    // A source takes its responses without arbitration: their inherited level ends at the exit.
    if (response && output.endpoint)
      sink.inherited_level.reset();
    c.bind("view/output/" + path_lane(prefix + node + ">" + output.output, read) + ".ready",
           sink.ready);
    return sink;
  }

  // A splitter uses the direction field to route each fragment.
  PathChannels divide_paths(const Channel &in, bool response, unsigned word) {
    const auto field = in.data[c.burst_field_index(response, word, response ? "source" : "write")];
    const auto read = response ? b.slice(field, 0, 1) : c.not_(field);
    Channel writes{c.and_(in.valid, c.not_(read)), c.wire(1), in.data};
    Channel reads{c.and_(in.valid, read), c.wire(1), in.data};
    c.drive(in.ready, b.select(read, reads.ready, writes.ready));
    const auto owner = c.producers[in.valid.index];
    for (const auto *lane : {&writes, &reads})
      c.producers[lane->valid.index] = owner;
    return {writes, reads};
  }

  PathChannels adapt_paths(const LinkPlan &planned, PathChannels paths, bool receiver) {
    const bool split = receiver ? planned.to_split : planned.split;
    if (paths.read.has_value() == split)
      return paths;
    const auto word = receiver ? planned.to_bytes : planned.from_bytes;
    if (split)
      return divide_paths(paths.first, planned.response, word);
    const auto &owner = receiver ? planned.to : planned.from;
    c.select_object(owner);
    auto *region = c.region(owner);
    const auto first = b.ir.states.size();
    for (const auto *lane : {&paths.first, &*paths.read})
      c.consume(region, owner, lane->valid);
    auto joined = c.like(paths.first);
    const auto join_id = planned.join_id(receiver);
    c.graph_merge(join_id, {*paths.read, paths.first}, joined,
                  c.burst_field_index(planned.response, word, "last"), treadle::Spec{},
                  planned.response);
    c.bind("dep/" + join_id + ".read.ready", paths.read->ready);
    c.bind("dep/" + join_id + ".write.ready", paths.first.ready);
    c.bind("dep/" + join_id + ".out.ready", joined.ready);
    if (region)
      region->claim(b, first);
    c.producers[joined.valid.index] = owner;
    return {joined, std::nullopt};
  }

  PathChannels lower_paths_link(const LinkPlan &planned, PathChannels paths) {
    const Builder::Step step(b, "link/" + planned.name);
    const auto ends = [&](const std::string &end, const PathChannels &lanes, unsigned word) {
      const auto transport = std::pair{planned.response, word};
      const auto &domain = end == "in" ? planned.from_domain : planned.to_domain;
      c.name_channel("link/" + planned.name + "/" + end, lanes.first, transport, domain);
      if (lanes.read)
        c.name_channel("link/" + planned.name + "/" + end + "/read", *lanes.read, transport,
                       domain);
    };
    ends("in", paths, planned.from_bytes);
    if (plan.exchange.mixed) {
      paths = adapt_paths(planned, std::move(paths), false);
      paths.first = c.lower_link(planned, paths.first);
      if (paths.read)
        paths.read = c.lower_link(link(path_lane(planned.name, true)), *paths.read);
      paths = adapt_paths(planned, std::move(paths), true);
    } else {
      paths = {c.lower_link(planned, paths.first), std::nullopt};
    }
    ends("out", paths, planned.to_bytes);
    return paths;
  }

  Channels compose_transport(const SwitchGraphPlan &g, const Channels &entries) {
    Paths paths;
    for (const auto &[name, channel] : entries)
      paths.emplace(name, PathChannels{channel, std::nullopt});
    Channels exits;
    for (const auto &[name, channel] : compose_transport_paths(g, paths))
      exits.emplace(name, channel.first);
    return exits;
  }

  // One direction's transport graph from its entries to its exits: each switch output arbitrates
  // the packets its inputs select for it (reads and writes together), each link takes its planned
  // stages.
  Paths compose_transport_paths(const SwitchGraphPlan &g, const Paths &entries) {
    Paths exits;
    const bool response = g.graph.response;
    const std::string prefix = g.scope();
    if (refinement) {
      const auto &entry = g.graph.entries.front();
      bind_refinement_face(prefix + "entry", entries.at(entry.endpoint).first,
                           word_at(entry.endpoint), response);
    }
    // The destinations a switch input can carry, each with the output its routes leave by: those
    // of the admitted routes that enter the switch through it. Every packet on the input is bound
    // for one of them (the source completes every other access locally), so its decode compares
    // only these windows or sources.
    SwitchRoutes carried;
    for (const auto &route : g.routes) {
      // A response's return path, else the request flows of the route (flow 0 for one).
      const auto tags = response              ? std::vector<unsigned>{return_path(g, route)}
                        : route.flows.empty() ? std::vector<unsigned>{0}
                                              : route.flows;
      const auto to = response ? route.exit : destination(route.exit, route.target_path);
      for (std::size_t i = 0; i < route.nodes.size(); ++i)
        for (const auto tag : tags)
          carried[{route.nodes[i], i ? "node/" + route.nodes[i - 1] : "endpoint/" + route.entry}]
                 [to][i + 1 < route.nodes.size() ? "node/" + route.nodes[i + 1]
                                                 : "endpoint/" + route.exit]
                     .insert({route.entry, tag});
    }
    SwitchChannels incoming;
    for (const auto &a : g.graph.entries)
      incoming.emplace(
          std::pair{a.node, "endpoint/" + a.endpoint},
          lower_paths_link(link(prefix + a.endpoint + ">" + a.node), entries.at(a.endpoint)));
    // Each output once its inputs exist: one pass in topological order, or more over a cyclic
    // graph (planning admits one only when no route chains its cycle).
    SwitchReadies readies;
    std::set<const SwitchOutputPlan *> done;
    for (std::size_t pass = 0; done.size() < g.outputs.size(); ++pass)
      for (const auto &node : g.topological_order) {
        if (pass > g.outputs.size())
          throw std::logic_error("No switch output order in " + prefix + node);
        std::vector<const SwitchOutputPlan *> ready;
        for (const auto &output : g.outputs)
          if (output.node == node && !done.contains(&output) &&
              std::ranges::all_of(output.inputs,
                                  [&](const auto &key) { return incoming.contains({node, key}); }))
            ready.push_back(&output);
        if (ready.empty())
          continue;
        for (const auto *at_output : ready) {
          const auto &output = *at_output;
          done.insert(at_output);
          PathChannels sink{switch_output(g, output, carried, incoming, readies, false),
                            std::nullopt};
          if (g.graph.separate_nodes.contains(node))
            sink.read = switch_output(g, output, carried, incoming, readies, true);
          auto tail = lower_paths_link(link(prefix + node + ">" + output.output), sink);
          if (output.endpoint)
            exits.emplace(output.output, std::move(tail));
          else
            incoming.emplace(std::pair{output.output, "node/" + node}, std::move(tail));
        }
        if (std::ranges::none_of(
                g.outputs, [&](const auto &o) { return o.node == node && !done.contains(&o); }))
          for (const auto &[key, input] : incoming)
            if (key.first == node) {
              // A switch input is ready when the output that selects its packet is ready.
              const Builder::Step step(b, "switch/" + prefix + node + ":input/" + key.second, true);
              const auto zero = c.bit(0);
              std::array taken{zero, zero};
              for (const bool read : {false, true})
                for (const auto term : readies[key][read])
                  taken[read] = c.or_(taken[read], term);
              c.drive(input.first.ready, taken[0]);
              if (input.read)
                c.drive(input.read->ready, taken[1]);
            }
      }
    if (refinement) {
      const auto &exit = g.graph.exits.front();
      bind_refinement_face(prefix + "exit", exits.at(exit.endpoint).first, word_at(exit.endpoint),
                           response);
    }
    return exits;
  }

  // An upgrade packet (message.hpp point 15) leaves the request path after the dispatch stage: it
  // is taken at once and passed no further.
  Channel discard_upgrades(const Channel &in, unsigned word) {
    if (!plan.has_marker())
      return in;
    const auto upgrade = c.and_(in.data[c.burst_field_index(false, word, "upgrade")], in.valid);
    Channel out{c.wire(1), c.wire(1), in.data};
    c.drive(out.valid, c.and_(in.valid, c.not_(upgrade)));
    c.drive(in.ready, c.or_(out.ready, upgrade));
    return out;
  }
  // Each in-flight request owns a context until its response tail transfers.
  // Upgrades update all lower-level contexts of that source. The response path combines
  // active contexts with sampled admission and output congestion demands.
  struct TargetInheritedLevel {
    ValueId level, inherited_level;
  };
  unsigned target_level_capacity(const TargetSide &t, const TargetPlan &tp) const {
    if (!t.upsize)
      return std::max(tp.outstanding, 1U);
    // A write can start in the merge before it has an outlet slot. A nonjoined read can
    // wait in the merge or finish there after the outlet releases its slot.
    const auto dispatch = std::ranges::any_of(
        tp.pipes, [](const EndpointPipe &e) { return pipe_place(e) == "dispatch"; });
    return tp.outstanding + 1U + unsigned(!joined_target(plan, tp)) + unsigned(dispatch);
  }
  TargetInheritedLevel lower_target_inherited_level(const TargetSide &t, const TargetPlan &tp,
                                                    const Channel &offered, const Channel &arrived,
                                                    const Channel &response, ValueId stall) {
    const auto id = "target/" + tp.name + "/";
    const auto field = [&](const Channel &ch, bool rsp, const char *name) {
      return ch.data[rsp ? c.endpoint_field_index(true, name)
                         : c.burst_field_index(false, t.word, name)];
    };
    const auto upgraded = plan.has_marker() ? field(arrived, false, "upgrade") : c.bit(0);
    // Inherited level of incoming requests at context allocation, through the arrival pipe.
    const InheritedLevelPath arrival_model{b, c.inherited_level_width()};
    const InheritedLevelSlot packet{arrival_model.encode(field(offered, false, "level")),
                                    field(offered, false, "first")};
    const auto it = std::ranges::find(tp.pipes, "arrival", pipe_place);
    const auto piped = lower_qos_inherited_level(
        b, c.clock, c.reset, offered.valid, arrival_model.join({packet}), *offered.inherited_level,
        arrived.ready, it == tp.pipes.end() ? LinkPipeline{} : it->mode);
    const std::array bound{"arrival.occupancy", "arrival.kept", "arrival"};
    for (std::size_t i = 0; i < piped.words.size(); ++i)
      c.bind("inherited_level/" + id + bound[bound.size() - piped.words.size() + i],
             piped.words[i]);
    const auto inside = c.inherited_level_owned(id + "inside", 1);
    b.update(inside, b.select(c.transfer(arrived), c.not_(field(arrived, false, "last")), inside));
    const auto head = c.not_(inside);
    const auto flow = field(arrived, false, "source");
    const auto flow_bits = b.ir.values.at(flow.index).width;
    const auto tagged = plan.burst_tag_bits > 0;
    struct Context {
      ValueId active, flow, level;
      std::optional<ValueId> tag;
    };
    std::vector<Context> contexts;
    const auto capacity = target_level_capacity(t, tp);
    for (unsigned i = 0; i < capacity; ++i) {
      const auto at = id + "context" + decimal(i) + ".";
      contexts.push_back(
          {c.inherited_level_owned(at + "used", 1), c.inherited_level_owned(at + "flow", flow_bits),
           c.inherited_level_owned(at + "level", 3),
           tagged ? std::optional{c.inherited_level_owned(at + "tag", plan.burst_tag_bits)}
                  : std::nullopt});
    }
    const auto level = field(arrived, false, "level");
    const auto start =
        c.and_(c.and_(c.transfer(arrived), field(arrived, false, "first")), c.not_(upgraded));
    const auto lift = c.and_(c.and_(arrived.valid, field(arrived, false, "first")), upgraded);
    // A source's flows differ in their low (direction) bit only.
    const auto source_of = [&](ValueId x) {
      return flow_bits > 1 ? b.slice(x, 1, flow_bits - 1) : c.bit(0);
    };
    const auto rsp_flow = field(response, true, "source");
    const auto done = c.and_(c.transfer(response), field(response, true, "last"));
    auto taken = c.bit(0), found = c.bit(0), all = c.bit(1);
    auto own = b.constant(3, 0);
    const InheritedLevelPath path{b, c.inherited_level_width()};
    std::vector<InheritedLevelSlot> demands;
    for (const auto &context : contexts) {
      const auto take = c.and_(c.and_(start, c.not_(context.active)), c.not_(taken));
      taken = c.or_(taken, c.not_(context.active));
      auto match = c.and_(context.active, b.binary(Op::Equal, context.flow, rsp_flow));
      if (tagged)
        match = c.and_(match, b.binary(Op::Equal, *context.tag, field(response, true, "tag")));
      const auto release = c.and_(c.and_(done, match), c.not_(found));
      own = b.select(c.and_(match, c.not_(found)), context.level, own);
      found = c.or_(found, match);
      all = c.and_(all, context.active);
      const auto up = c.and_(c.and_(c.and_(lift, context.active),
                                    b.binary(Op::Equal, source_of(context.flow), source_of(flow))),
                             b.binary(Op::UnsignedLess, context.level, level));
      b.update(context.active, c.or_(take, c.and_(context.active, c.not_(release))));
      b.update(context.flow, b.select(take, flow, context.flow));
      if (tagged)
        b.update(*context.tag, b.select(take, field(arrived, false, "tag"), *context.tag));
      b.update(context.level, b.select(c.or_(take, up), level, context.level));
      demands.push_back({path.encode(context.level), context.active});
    }
    c.bind(t.key + "/context_overflow", c.and_(start, all));
    // A free context is offered a cycle after it is free, and not in the cycle after one is
    // taken; a request head waits for the offer (held back).
    const auto offer = c.inherited_level_owned(id + "offered", 1);
    b.update(offer, c.and_(c.not_(all), c.not_(start)));
    struct WaitSample {
      ValueId demand, applies;
      const char *name = nullptr;
    };
    const std::array waits{
        WaitSample{piped.value, c.and_(c.and_(head, c.not_(offer)), c.not_(upgraded)), "admission"},
        WaitSample{
            path.join({{piped.value, c.bit(1)}, {path.encode(level), c.and_(head, arrived.valid)}}),
            stall, "response"}};
    for (const auto &wait : waits) {
      const auto sampled =
          c.inherited_level_state(id + wait.name, path.mask(wait.demand, wait.applies));
      demands.push_back({sampled, c.bit(1)});
    }
    return {own, path.mask(path.join(demands), response.valid)};
  }
  // An interleaving target's segment end toward the transport (message.hpp point 17); none where
  // the transport has no marker. A clamp a target can cut for gathers per read (clamp_reassembles).
  std::optional<ValueId> response_segment(TargetSide &t) {
    if (!plan.response_segments)
      return std::nullopt;
    t.cut = c.wire(1);
    return t.cut;
  }
  // An AXI4 outlet's dispatch stage sits after admission: a head enters it only while the outlet
  // pool has room for it, and counts there (Axi4OutletProfile::admitted). A default target's miss
  // gate stands here too, so a waiting miss head is not counted in the pool it waits to drain.
  Channel gate_dispatch(unsigned o, TargetSide &t, const TargetPlan &tp, Channel arrived,
                        ValueId &pending) {
    if (!t.shared_bus && !t.upsize && tp.protocol == Protocol::Axi4 &&
        std::ranges::any_of(tp.pipes,
                            [](const EndpointPipe &e) { return pipe_place(e) == "dispatch"; })) {
      t.admit_ok = {c.wire(1), c.wire(1)};
      const auto starts = arrived.data[c.burst_field_index(false, t.word, "first")];
      const auto writes = arrived.data[c.burst_field_index(false, t.word, "write")];
      // An upgrade packet takes no room in the pool.
      const auto upgrade = plan.has_marker()
                               ? arrived.data[c.burst_field_index(false, t.word, "upgrade")]
                               : c.bit(0);
      auto open = *t.admit_ok;
      pending = miss_gate(o, t, arrived, open);
      if (t.miss_answer && plan.has_marker())
        pending = c.and_(pending, c.not_(upgrade));
      const auto allowed =
          c.or_(c.or_(c.not_(starts), upgrade), b.select(writes, open[0], open[1]));
      auto gated = c.like(arrived);
      c.drive(gated.valid, c.and_(arrived.valid, allowed));
      for (std::size_t f = 0; f < arrived.data.size(); ++f)
        c.drive(gated.data[f], arrived.data[f]);
      c.drive(arrived.ready, c.and_(gated.ready, allowed));
      const auto head = c.and_(c.and_(c.transfer(gated), starts), c.not_(upgrade));
      t.admits = {c.and_(head, writes), c.and_(head, c.not_(writes))};
      arrived = gated;
    }
    return arrived;
  }
  // The width of a shared-bus target's arrival count: the packets of one direction between
  // acquisition and release. An AXI4-Lite outlet (also pipelined Wishbone) holds max_outstanding
  // packets in its table and one more in its response stage (ahb_outlet.cpp, LiteOutlet). A
  // TileLink outlet holds at most max_outstanding, as bus_open keeps a head out at that count.
  unsigned arrival_count_bits(const TargetPlan &tp) const {
    const auto most = lite_target(plan, tp.name) ? tp.outstanding + 1U : tp.outstanding;
    return std::max(3U, static_cast<unsigned>(std::bit_width(most)));
  }
  // Packet-head admission depends on shared-bus capacity and direction, target flow,
  // and single-context occupancy.
  std::array<ValueId, 2> bus_open(TargetSide &t, const TargetPlan &tp, const Channel &taken) {
    const auto &target = tp.name;
    std::array<ValueId, 2> open{c.or_(c.eq(t.count, 0), c.not_(t.turn)),
                                c.or_(c.eq(t.count, 0), t.turn)};
    if (tp.tilelink_packet_outlet() && tp.outstanding > 1) {
      const auto room =
          b.binary(Op::UnsignedLess, t.count, b.constant(t.count_bits, tp.outstanding));
      const auto pass =
          c.or_(c.not_(taken.data[c.burst_field_index(false, t.word, "first")]), room);
      open = {pass, pass};
    }
    // An AXI4-Lite target of several flows lets a packet of another flow in only when none is in
    // flight: the packets in flight share one flow, that of the last packet let in.
    if (lite_target(plan, target) && tp.flows > 1) {
      t.flow = b.state(tp.flow_bits(), c.clock, c.reset);
      // The packet's flow: its target index (message.hpp point 15) less that of the first flow.
      const auto all = request_destinations();
      const auto flow0 = static_cast<std::uint64_t>(
          std::ranges::find(all, destination(target, 0U),
                            &std::pair<std::string, std::vector<AddressWindow>>::first) -
          all.begin());
      const auto flow =
          b.slice(b.binary(Op::Subtract, taken.data[c.burst_field_index(false, t.word, "target")],
                           b.constant(plan.target_bits, flow0)),
                  0, tp.flow_bits());
      const auto same = c.or_(c.eq(t.count, 0), b.binary(Op::Equal, flow, *t.flow));
      open = {c.and_(open[0], same), c.and_(open[1], same)};
      b.update(*t.flow, b.select(c.and_(c.transfer(taken),
                                        taken.data[c.burst_field_index(false, t.word, "first")]),
                                 flow, *t.flow));
    }
    // An AHB target holds one packet of either direction from its head to its response tail: a
    // packet head waits until no packet is in flight (one transaction context, as the bus serves
    // one transfer sequence at a time).
    // A register window relies on the same: its outlet keeps the source, the kind and the result
    // of one word only (log_bank_outlet.cpp, at the answer register).
    if (ahb_target(plan, target) || tp.log_bank ||
        (tp.tilelink_packet_outlet() && tp.outstanding == 1)) {
      const auto one =
          c.or_(c.not_(taken.data[c.burst_field_index(false, t.word, "first")]), c.eq(t.count, 0));
      open = {c.and_(open[0], one), c.and_(open[1], one)};
      t.one_packet = t.shared_bus;
    }
    return open;
  }
  // A default target answers one decode miss at a time. It takes a miss head once it is empty
  // (a shared-bus target sees it one cycle after it arrives, so its local answer leaves as late
  // as at an AXI4 target) (count: no packet of either direction between
  // acquisition and release; at an AXI4 target its outlet's in-flight pool). From then on
  // it takes no packet head until it is empty again and the miss's response tail has left
  // (miss_answer; miss_replied: the tail has left while it is not empty yet).
  // With a dispatch stage the gate stands in front of it (gate_dispatch). A target with a network
  // atomic engine counts a packet only when it leaves that stage, so a miss head right behind a
  // packet can pass before the target is empty. The outlet still answers each ID in order.
  ValueId miss_gate(unsigned o, TargetSide &t, const Channel &taken, std::array<ValueId, 2> &open) {
    ValueId pending{};
    if (!fallbacks) {
      fallbacks.emplace();
      for (const auto &s : plan.sources)
        if (const auto d = default_target(plan, s.name))
          fallbacks->insert(*d);
    }
    if (fallbacks->contains(o)) {
      t.empty = t.shared_bus ? c.eq(t.count, 0) : c.wire(1);
      const auto starts = taken.data[c.burst_field_index(false, t.word, "first")];
      const auto error_bit = taken.data[c.burst_field_index(false, t.word, "error")];
      t.miss_seen = b.state(1, c.clock, c.reset);
      t.miss_answer = b.state(1, c.clock, c.reset);
      t.miss_replied = b.state(1, c.clock, c.reset);
      const auto seen =
          t.shared_bus ? *t.miss_seen
                       : c.or_(*t.miss_seen,
                               c.not_(taken.data[c.burst_field_index(false, t.word, "write")]));
      const auto empty = c.and_(seen, *t.empty);
      const auto quiet = c.not_(*t.miss_answer);
      const auto pass =
          c.or_(c.not_(starts), c.or_(c.and_(quiet, c.not_(error_bit)), c.and_(quiet, empty)));
      open = {c.and_(open[0], pass), c.and_(open[1], pass)};
      pending = c.and_(taken.valid, c.and_(starts, error_bit));
    }
    return pending;
  }
  // miss_gate for an AXI4 target with separate read and write paths: a head arrives on each path.
  // A decode miss head waits for the target to be empty, as with shared paths, and holds back the
  // heads of the other path meanwhile, so the target drains; of two miss heads the write's goes
  // first. The paths take turns, though (read_turn: the path that did not let the last head in,
  // the write path after reset): a miss head yields while the other path has the turn and its
  // head has waited since the last cycle (miss_owed). So a source that keeps several misses in
  // flight lets one head of the other path in between its misses. The yield is registered, so
  // that a head's valid passes as many gates as without turns. With several bursts the outlet may
  // take the AW or the first beat of a write head word before the word leaves (w.head_pending,
  // w.head_beat_in): that word holds a pool entry already, so the gate stays open for it; closing
  // it would keep the target from draining. Such a word is no miss head: a miss head enters
  // whole, as the pool is empty then. Returns the miss head offered and the miss head taken, none
  // without misses.
  std::optional<std::pair<ValueId, ValueId>> miss_gate_split(unsigned o, TargetSide &t,
                                                             const std::array<Channel, 2> &offered,
                                                             std::array<ValueId, 2> &open) {
    if (!fallbacks) {
      fallbacks.emplace();
      for (const auto &s : plan.sources)
        if (const auto d = default_target(plan, s.name))
          fallbacks->insert(*d);
    }
    if (!fallbacks->contains(o))
      return std::nullopt;
    t.empty = c.wire(1);
    t.miss_seen = b.state(1, c.clock, c.reset);
    t.miss_answer = b.state(1, c.clock, c.reset);
    t.miss_replied = b.state(1, c.clock, c.reset);
    t.read_turn = b.state(1, c.clock, c.reset);
    t.miss_owed = b.state(1, c.clock, c.reset);
    const auto quiet = c.not_(*t.miss_answer), read_turn = *t.read_turn;
    // yields[d]: a miss head of path d lets the waiting head of the other path go first.
    const std::array<ValueId, 2> yields{c.and_(read_turn, *t.miss_owed),
                                        c.and_(c.not_(read_turn), *t.miss_owed)};
    std::array<ValueId, 2> head{}, miss{}, errs{}, entered{};
    for (unsigned d = 0; d < 2; ++d) {
      head[d] =
          c.and_(offered[d].valid, offered[d].data[c.burst_field_index(false, t.word, "first")]);
      errs[d] = offered[d].data[c.burst_field_index(false, t.word, "error")];
      miss[d] = c.and_(head[d], errs[d]);
    }
    // holds[d]: a miss head of path d that does not yield holds back the other path. The head's
    // valid and first bits join last, as they come the longest way.
    std::array<ValueId, 2> holds{};
    for (unsigned d = 0; d < 2; ++d)
      holds[d] = c.and_(head[d], c.and_(errs[d], c.not_(yields[d])));
    auto taken = c.bit(0);
    for (unsigned d = 0; d < 2; ++d) {
      const auto starts = offered[d].data[c.burst_field_index(false, t.word, "first")];
      // A read miss is seen at once, a write miss one cycle after it arrives.
      const auto seen = d ? c.bit(1) : *t.miss_seen;
      const auto free = c.and_(c.and_(quiet, c.and_(seen, *t.empty)), c.not_(yields[d]));
      const auto miss_ok = d ? c.and_(free, c.not_(holds[0])) : free;
      const auto head_ok = c.and_(quiet, c.not_(holds[1 - d]));
      open[d] = c.or_(c.not_(starts), b.select(errs[d], miss_ok, head_ok));
      if (d == 0 && plan.targets[o].outstanding > 1) {
        t.write_held = c.wire(1);
        open[d] = c.or_(open[d], *t.write_held);
      }
      entered[d] = c.and_(head[d], offered[d].ready);
      taken = c.or_(taken, c.and_(miss[d], c.and_(open[d], offered[d].ready)));
    }
    const auto turn = c.or_(entered[0], c.and_(read_turn, c.not_(entered[1])));
    b.update(read_turn, turn);
    b.update(*t.miss_owed, b.select(turn, c.and_(head[1], c.not_(entered[1])),
                                    c.and_(head[0], c.not_(entered[0]))));
    // A write miss may count as seen although a read head entered beside it: the target is not
    // empty in the next cycle, as the outlet's pool counts a head from the cycle after it enters.
    return std::pair{c.or_(miss[0], miss[1]), taken};
  }
  void close_miss_split(const TargetSide &t, ValueId offered, ValueId taken,
                        const std::array<Channel, 2> &sent) {
    const auto tail = std::accumulate(
        sent.begin(), sent.end(), c.bit(0), [&](ValueId any, const Channel &leaving) {
          return c.or_(any, c.and_(c.transfer(leaving),
                                   leaving.data[c.burst_field_index(true, t.word, "last")]));
        });
    const auto replied = c.or_(tail, *t.miss_replied), done = c.and_(*t.empty, replied);
    b.update(*t.miss_seen, c.and_(c.and_(offered, c.not_(taken)), c.not_(*t.miss_answer)));
    b.update(*t.miss_replied, c.and_(c.and_(*t.miss_answer, c.not_(done)), replied));
    b.update(*t.miss_answer, c.or_(taken, c.and_(*t.miss_answer, c.not_(done))));
  }
  // A miss answer ends once the target is empty and the miss response's tail has left.
  void close_miss(const TargetSide &t, ValueId pending, const Channel &taken, const Channel &sent) {
    const auto tail = c.and_(c.and_(sent.valid, sent.ready),
                             sent.data[c.burst_field_index(true, t.word, "last")]);
    const auto replied = c.or_(tail, *t.miss_replied), done = c.and_(*t.empty, replied);
    b.update(*t.miss_seen, c.and_(c.and_(pending, c.not_(taken.ready)), c.not_(*t.miss_answer)));
    b.update(*t.miss_replied, c.and_(c.and_(*t.miss_answer, c.not_(done)), replied));
    b.update(*t.miss_answer,
             c.or_(c.and_(pending, taken.ready), c.and_(*t.miss_answer, c.not_(done))));
  }
  Channel attach_target(unsigned o, const Channel &offered) {
    const Builder::Step step(b, "target/" + plan.targets[o].name);
    const auto &tp = plan.targets[o];
    const auto &target = tp.name;
    c.select_object("target/" + target);
    // The inherited level ends at the target (lower_target_inherited_level reads offered).
    auto arriving = offered;
    arriving.inherited_level.reset();
    TargetSide t;
    const auto first = b.ir.states.size();
    t.key = "burst_service/" + target;
    t.word = word_at(target);
    t.bits_ep = plan.per_endpoint ? t.word * 8 : 0;
    t.upsize = tp.upsize.has_value();
    // A shared-bus target serves in arrival order: a packet waits while packets of the other
    // direction (turn) are between acquisition and release (count, at most four).
    t.shared_bus = ahb_target(plan, target) || apb_target(plan, target) ||
                   lite_target(plan, target) || tp.tilelink_packet_outlet();
    if (lite_target(plan, target) || tp.tilelink_packet_outlet())
      t.count_bits = arrival_count_bits(tp);
    t.count = t.shared_bus ? b.state(t.count_bits, c.clock, c.reset) : c.bit(0);
    t.turn = t.shared_bus ? b.state(1, c.clock, c.reset) : c.bit(0);
    // Formal-observation anchors: the request packet as it leaves the network
    // toward this target, and the response packet as it re-enters it.
    const auto write = arriving.data[c.burst_field_index(false, t.word, "write")];
    c.bind(t.key + "/offer_valid", arriving.valid);
    c.bind(t.key + "/offer_write", write);
    c.bind(t.key + "/offer_error", arriving.data[c.burst_field_index(false, t.word, "error")]);
    const auto object = "target/" + target;
    auto arrived = endpoint_pipe(tp.pipes, "arrival", object, arriving, false, t.word);
    const auto arrival = arrived;
    ValueId pending{};
    arrived = gate_dispatch(o, t, tp, arrived, pending);
    if (t.admits) {
      const auto id = t.key + "/pool_dispatch";
      c.bind_pool_face(id, arrival);
      c.bind("dep/" + id + ".ready", arrival.ready);
      for (const auto *field : {"first", "last", "length", "write"})
        c.bind(id + "." + field, arrival.data[c.burst_field_index(false, t.word, field)]);
      if (plan.has_marker())
        c.bind(id + ".upgrade", arrival.data[c.burst_field_index(false, t.word, "upgrade")]);
    }
    const auto taken = discard_upgrades(
        endpoint_pipe(tp.pipes, "dispatch", object, arrived, false, t.word), t.word);
    auto open = bus_open(t, tp, taken);
    if (!t.admits)
      pending = miss_gate(o, t, taken, open);
    const auto faces =
        c.steer(taken, c.not_(taken.data[c.burst_field_index(false, t.word, "write")]), open, 1,
                false, t.word);
    std::tie(t.wreq, t.rreq, t.wrsp, t.rrsp) = ep_faces(t.bits_ep);
    // The global address bits above the transport's are those of the target's span.
    const auto span = transport_span(plan, tp).base;
    c.deframe_burst_into(false, faces[0], t.wreq, t.word, span);
    c.deframe_burst_into(false, faces[1], t.rreq, t.word, span);
    const bool joined = (tp.tilelink_packet_outlet() && tp.outstanding > 1) ||
                        (!t.shared_bus && joined_target(plan, tp));
    if (!t.shared_bus && tp.protocol == Protocol::Axi4 && tp.outstanding > 1 && !tp.write_only &&
        !joined)
      t.picked.emplace();
    // A single-slot native AXI atomic can fill the outlet's separate B and R entries together.
    // Arbitrate on the shared path and leave the unselected entry pending.
    const bool atomic_pair = joined && tp.protocol == Protocol::Axi4 && tp.outstanding == 1 &&
                             tp.atomic == AtomicAccess::Target;
    auto segment = atomic_pair ? response_segment(t) : std::nullopt;
    std::optional<ValueId> read_owner;
    if (atomic_pair)
      read_owner = t.merger.emplace_back(b.state(1, c.clock, c.reset));
    const auto rejoined =
        joined ? c.joined_responses({t.wrsp, t.rrsp}, t.upsize && tp.outstanding > 1, read_owner,
                                    segment)
               : c.rejoin_responses({t.wrsp, t.rrsp}, c.endpoint_field_index(true, "first"),
                                    c.endpoint_field_index(true, "last"), t.merger,
                                    t.picked ? &*t.picked : nullptr);
    if (joined && !atomic_pair)
      segment = response_segment(t);
    if (plan.response_runs)
      t.wrap_end = c.wire(1);
    // The feedback word holds the blocked output and the level of an offered response.
    std::optional<TargetInheritedLevel> target_inherited_level;
    std::optional<ValueId> feedback, next_offer, level;
    if (c.inherited_level_width()) {
      feedback = c.inherited_level_owned("target/" + target + "/feedback", 5);
      const auto response_pending = b.slice(*feedback, 1, 1), kept = b.slice(*feedback, 2, 3);
      c.bind("inherited_level/target/" + target + "/response.pending", response_pending);
      c.bind("inherited_level/target/" + target + "/response.level", kept);
      target_inherited_level =
          lower_target_inherited_level(t, tp, offered, arrival, rejoined, b.slice(*feedback, 0, 1));
      level = b.select(c.and_(rejoined.valid, c.not_(response_pending)),
                       target_inherited_level->level, kept);
      next_offer =
          b.concat(*level, c.and_(c.not_(rejoined.ready), c.or_(response_pending, rejoined.valid)));
    }
    std::optional<ValueId> flow_hint;
    if (compact_axi_target(tp) && tp.flows > 1 && plan.burst_path_bits) {
      if (joined) {
        t.response_flow = c.wire(tp.flow_bits());
        flow_hint = t.response_flow;
      } else {
        t.w_response_flow = c.wire(tp.flow_bits());
        t.r_response_flow = c.wire(tp.flow_bits());
        flow_hint = t.picked ? b.select((*t.picked)[0], *t.w_response_flow, *t.r_response_flow)
                             : *t.w_response_flow;
      }
    }
    auto framed = c.frame_burst(
        true, rejoined, std::nullopt, t.word,
        plan.burst_path_bits ? std::optional{return_of(target, rejoined, flow_hint)} : std::nullopt,
        std::nullopt, 0, level, segment, t.wrap_end);
    if (target_inherited_level)
      framed.inherited_level = target_inherited_level->inherited_level;
    const auto sent = endpoint_pipe(tp.pipes, "response", object, framed, true, t.word);
    if (feedback)
      b.update(*feedback, b.concat(*next_offer, b.select(sent.valid, c.not_(sent.ready),
                                                         b.slice(*feedback, 0, 1))));
    if (t.miss_answer)
      close_miss(t, pending, t.admits ? arrival : taken, sent);
    observe_target(o, t, rejoined);
    c.bind(t.key + "/emit_valid", sent.valid);
    c.bind(t.key + "/emit_result", sent.data[c.burst_field_index(true, t.word, "result")]);
    c.bind(t.key + "/emit_route", sent.data[c.burst_field_index(true, t.word, "source")]);
    // The transport zone: the arrival order, the response merger (resting once it has seen no
    // R transfer for a cycle) and the upsize merge (import_outlet); it wakes on an arriving
    // request or a response of the protocol zone.
    if (auto *zone = c.region("target/" + target)) {
      zone->claim(b, first);
      if (!t.merger.empty())
        zone->idle.push_back(c.not_(b.slice(t.merger.front(), 0, 1)));
      c.consume(zone, "target/" + target, arriving.valid);
      c.producers[sent.valid.index] = "target/" + target;
    }
    attach_engine(o, t, sent);
    c.bind("dep/" + t.key + "/pool.ready", taken.ready);
    c.bind("dep/" + t.key + "/pool.wreq.ready", t.wreq.ready);
    c.bind("dep/" + t.key + "/pool.rreq.ready", t.rreq.ready);
    if (t.shared_bus)
      c.bind("dep/" + t.key + "/pool.count", t.count);
    c.bind("dep/" + t.key + "/head.ready", framed.ready);
    c.bind("dep/" + t.key + "/head.valid", framed.valid);
    c.bind("dep/" + t.key + "/head.wrsp.ready", t.wrsp.ready);
    c.bind("dep/" + t.key + "/head.rrsp.ready", t.rrsp.ready);
    c.bind("view/target/" + target + ".req.ready", arriving.ready);
    c.bind("view/target/" + target + ".rsp.ready", sent.ready);
    return sent;
  }
  // attach_target with separate read and write paths: the write request path arrives at the
  // outlet's write face and the read path at its read face, and each response face leaves on the
  // response path of its direction. A target that serves one transfer at a time (APB, AHB,
  // AXI4-Lite) takes both request paths through one packet arbiter (join_paths), then serves them
  // in arrival order as with shared paths. Without endpoint pipes, default targets, levels or
  // error logs (the definition checks reject them with separate paths).
  std::array<Channel, 2> attach_target_paths(unsigned o, const Channel &write_offered,
                                             const Channel &read_offered) {
    const Builder::Step step(b, "target/" + plan.targets[o].name);
    const auto &tp = plan.targets[o];
    const auto &target = tp.name;
    c.select_object("target/" + target);
    TargetSide t;
    const auto first = b.ir.states.size();
    t.key = "burst_service/" + target;
    t.word = word_at(target);
    t.bits_ep = plan.per_endpoint ? t.word * 8 : 0;
    t.upsize = tp.upsize.has_value();
    t.shared_bus = joins_paths(plan, tp);
    if (tp.log_bank || tp.tilelink_packet_outlet() ||
        std::ranges::any_of(tp.pipes,
                            [](const EndpointPipe &e) { return !socket_channel(pipe_place(e)); }))
      throw std::logic_error("Separate read and write paths reach an unsupported target " + target);
    if (lite_target(plan, target))
      t.count_bits = arrival_count_bits(tp);
    t.count = t.shared_bus ? b.state(t.count_bits, c.clock, c.reset) : c.bit(0);
    t.turn = t.shared_bus ? b.state(1, c.clock, c.reset) : c.bit(0);
    std::array<Channel, 2> faces;
    // A default target's decode miss: the head offered and the head taken.
    ValueId miss_offered = c.bit(0), miss_taken = c.bit(0);
    if (t.shared_bus) {
      auto joined = c.like(write_offered);
      // Candidate 0 is the read path: the join serves a read first after reset.
      c.graph_merge(t.key + "/join", {read_offered, write_offered}, joined,
                    c.burst_field_index(false, t.word, "last"), treadle::Spec{}, false);
      c.bind("dep/" + t.key + "/join/write.ready", write_offered.ready);
      c.bind("dep/" + t.key + "/join/write.valid", write_offered.valid);
      c.bind("dep/" + t.key + "/join/read.ready", read_offered.ready);
      c.bind("dep/" + t.key + "/join/read.valid", read_offered.valid);
      c.bind("dep/" + t.key + "/join.out.ready", joined.ready);
      c.bind("dep/" + t.key + "/pool.ready", joined.ready);
      c.bind("dep/" + t.key + "/pool.count", t.count);
      auto open = bus_open(t, tp, joined);
      if (const auto pending = miss_gate(o, t, joined, open); t.miss_answer) {
        miss_offered = pending;
        miss_taken = c.and_(pending, joined.ready);
      }
      faces = c.steer(joined, c.not_(joined.data[c.burst_field_index(false, t.word, "write")]),
                      open, 1, false, t.word);
    } else {
      c.bind("dep/" + t.key + "/pool.write.ready", write_offered.ready);
      c.bind("dep/" + t.key + "/pool.read.ready", read_offered.ready);
      std::array<ValueId, 2> open{c.bit(1), c.bit(1)};
      if (const auto miss = miss_gate_split(o, t, {write_offered, read_offered}, open)) {
        miss_offered = miss->first;
        miss_taken = miss->second;
      }
      faces = {c.one_side(write_offered, 0, open[0], 1, false, t.word),
               c.one_side(read_offered, 1, open[1], 1, false, t.word)};
    }
    std::tie(t.wreq, t.rreq, t.wrsp, t.rrsp) = ep_faces(t.bits_ep);
    const auto span = transport_span(plan, tp).base;
    c.deframe_burst_into(false, faces[0], t.wreq, t.word, span);
    c.deframe_burst_into(false, faces[1], t.rreq, t.word, span);
    const bool joined = !t.shared_bus && joined_target(plan, tp);
    // Each response face is offered whenever it is valid.
    if (!t.shared_bus && tp.protocol == Protocol::Axi4 && tp.outstanding > 1 && !tp.write_only &&
        !joined)
      t.picked = std::array{c.bit(1), c.bit(1)};
    const auto segment = joined ? response_segment(t) : std::nullopt;
    if (plan.response_runs)
      t.wrap_end = c.wire(1);
    if (compact_axi_target(tp) && tp.flows > 1 && plan.burst_path_bits) {
      t.w_response_flow = c.wire(tp.flow_bits());
      t.r_response_flow = c.wire(tp.flow_bits());
    }
    std::array<Channel, 2> sent;
    const bool separate_b = joined && (tp.outstanding > 1 || joins_directly(tp));
    for (unsigned d = 0; d < 2; ++d) {
      const auto &face = d ? t.rrsp : t.wrsp;
      const bool read_marks = d || !separate_b;
      const auto flow_hint = d ? t.r_response_flow : t.w_response_flow;
      sent[d] = c.frame_burst(
          true, face, std::nullopt, t.word,
          plan.burst_path_bits ? std::optional{return_of(target, face, flow_hint)} : std::nullopt,
          std::nullopt, 0, std::nullopt, read_marks ? segment : std::nullopt,
          read_marks ? t.wrap_end : std::nullopt);
    }
    if (t.miss_answer)
      close_miss_split(t, miss_offered, miss_taken, sent);
    if (auto *zone = c.region("target/" + target)) {
      zone->claim(b, first);
      for (const auto *arrival : {&write_offered, &read_offered})
        c.consume(zone, "target/" + target, arrival->valid);
      for (const auto &leaving : sent)
        c.producers[leaving.valid.index] = "target/" + target;
    }
    attach_engine(o, t, sent[0]);
    c.bind("dep/" + t.key + "/pool.wreq.ready", t.wreq.ready);
    c.bind("dep/" + t.key + "/pool.rreq.ready", t.rreq.ready);
    c.bind("dep/" + t.key + "/head/write.ready", sent[0].ready);
    c.bind("dep/" + t.key + "/head/write.valid", sent[0].valid);
    c.bind("dep/" + t.key + "/head/read.ready", sent[1].ready);
    c.bind("dep/" + t.key + "/head/read.valid", sent[1].valid);
    c.bind("dep/" + t.key + "/head/write.wrsp.ready", t.wrsp.ready);
    c.bind("dep/" + t.key + "/head/read.rrsp.ready", t.rrsp.ready);
    c.bind("view/target/" + target + ".req.ready", write_offered.ready);
    c.bind("view/target/" + target + ".req_read.ready", read_offered.ready);
    c.bind("view/target/" + target + ".rsp.ready", sent[0].ready);
    c.bind("view/target/" + target + ".rsp_read.ready", sent[1].ready);
    return sent;
  }
  // The engine on a target's faces, by what the target is.
  void attach_engine(unsigned o, TargetSide &t, const Channel &sent) {
    if (plan.targets[o].log_bank && crossed_bank(o)) {
      c.bind(t.key + "/reply.valid", sent.valid);
      c.bind(t.key + "/reply.ready", sent.ready);
    }
    if (plan.targets[o].log_bank)
      attach_target_log_bank(o, t);
    else if (plan.targets[o].tilelink_packet_outlet())
      attach_target_tilelink_packets(o, t);
    else if (t.shared_bus)
      attach_target_bus(o, t);
    else
      attach_target_axi4(o, t);
  }

  // The outlet on the target's faces; a target wider than a source it serves merges the narrow
  // beats between the network and its outlet, on the target layout.
  Imported import_outlet(unsigned o, TargetSide &t, const NodeHardware &outlet,
                         const std::map<std::string, unsigned> &ports,
                         std::map<std::string, ValueId> hints = {}) {
    const auto &target = plan.targets[o].name;
    auto [out_wreq, out_rreq, out_wrsp, out_rrsp] =
        t.upsize ? ep_faces(t.bits_ep) : std::tuple{t.wreq, t.rreq, t.wrsp, t.rrsp};
    if (plan.targets[o].protocol == Protocol::Axi4 || lite_target(plan, target)) {
      for (unsigned d = 0; d < 2; ++d) {
        const auto id = t.key + "/pool_in" + decimal(d);
        const auto &face = d ? out_rreq : out_wreq;
        c.bind_pool_face(id, face);
        for (const auto *field : {"first", "last", "length"})
          c.bind(id + "." + field, face.data[c.endpoint_field_index(false, field)]);
        c.bind(t.key + "/pool_ready" + decimal(d), d ? out_rrsp.ready : out_wrsp.ready);
      }
    }
    if (plan.targets[o].protocol == Protocol::Axi4) {
      c.bind(t.key + "/pool_response0.valid", out_wrsp.valid);
      c.bind(t.key + "/pool_response1.valid", out_rrsp.valid);
      c.bind(t.key + "/pool_response1.last", out_rrsp.data[c.endpoint_field_index(true, "last")]);
    }
    auto first = b.ir.states.size();
    const auto stores = c.out.storage.size();
    // An AXI4 outlet with several reads behind the merge frees a read's entry after the merge's
    // last word of it.
    const bool tails = t.upsize && plan.targets[o].protocol == Protocol::Axi4 &&
                       (plan.targets[o].outstanding > 1 || joined_target(plan, plan.targets[o]));
    if (tails)
      hints["read_tail"] = c.wire(1);
    const bool stored =
        t.upsize && plan.targets[o].outstanding > 1 && joined_target(plan, plan.targets[o]);
    if (stored)
      hints["read_stored"] = c.wire(1);
    if (t.admits)
      hints.insert({{"write_admit", (*t.admits)[0]}, {"read_admit", (*t.admits)[1]}});
    if (t.picked)
      hints.insert({{"write_picked", (*t.picked)[0]}, {"read_picked", (*t.picked)[1]}});
    auto ep = c.import_endpoint(
        outlet, t.key + "/", "nl_t_" + target + "_", "target:" + target,
        {{"wreq", &out_wreq}, {"wrsp", &out_wrsp}, {"rreq", &out_rreq}, {"rrsp", &out_rrsp}}, ports,
        hints, plan.targets[o].pipes);
    c.bind(t.key + "/outlet.read_valid", out_rrsp.valid);
    if (t.cut && !t.upsize)
      c.drive(*t.cut, ep.bound.at("cut"));
    if (t.wrap_end && !t.upsize)
      c.drive(*t.wrap_end, ep.bound.at("wrap_end"));
    if (t.response_flow)
      c.drive(*t.response_flow, ep.bound.at("response_flow"));
    if (t.w_response_flow)
      c.drive(*t.w_response_flow, ep.bound.at("w_response_flow"));
    if (t.r_response_flow)
      c.drive(*t.r_response_flow, ep.bound.at("r_response_flow"));
    // The protocol zone wakes on a request or a response valid of the target face; the transport
    // zone on the outlet's responses.
    auto *transport = c.region("target/" + target);
    if (auto *zone = c.region("target/" + target + "/protocol")) {
      zone->claim(b, first, ep.states, outlet_free);
      zone->idle.push_back(at_rest(
          b, ep.states, compact_axi_target(plan.targets[o]) ? compact_outlet_rest : outlet_rest));
      if (plan.targets[o].wishbone_burst_tags)
        zone->idle.push_back(at_rest(b, ep.states,
                                     "bus.busy w.filling w.bank0.used w.bank1.used r.pending "
                                     "r.response.t0.count w.response.t0.count"));
      if (plan.targets[o].wishbone_packet_outlet())
        zone->idle.push_back(at_rest(b, ep.states, "wb.credits wb.pending wb.stalled"));
      if (plan.targets[o].external_protocol == Protocol::TlUl &&
          !plan.targets[o].tilelink_packet_outlet())
        zone->idle.push_back(at_rest(b, ep.states, "tl.phase"));
      if (plan.targets[o].tilelink_packet_outlet())
        zone->idle.push_back(at_rest(
            b, ep.states,
            "tl.busy tl.wfull tl.rfull tl.dfull "
            "tl.context#.tl.busy tl.context#.tl.wfull tl.context#.tl.rfull tl.context#.tl.dfull "
            "tl.context#.timeout.pending tl.dbuffer#.valid tl.read_active "
            "tl.write_response_active"));
      c.hold_open(zone, stores);
      for (const auto *signal : {"bvalid", "rvalid", "d_valid"})
        if (ep.axi.contains(signal))
          zone->wake.push_back(ep.axi.at(signal));
      zone->wake.insert(zone->wake.end(), {out_wreq.valid, out_rreq.valid});
      // A head admitted ahead (into the dispatch stage) counts in the outlet's pool at once.
      if (t.admits)
        zone->wake.insert(zone->wake.end(), {(*t.admits)[0], (*t.admits)[1]});
    }
    if (transport)
      transport->wake.insert(transport->wake.end(),
                             {out_wrsp.valid, read_face_wake(t, ep, out_rrsp.valid)});
    first = b.ir.states.size();
    if (t.upsize) {
      const auto merge_profile = upsize_profile(plan, o);
      std::map<std::string, ValueId> merge_hints;
      if (merge_profile.held_hint)
        merge_hints["read_held"] = ep.bound.at("read_held");
      t.merge =
          c.import_endpoint(admitted(lower_axi4_upsize(merge_profile)), t.key + "/merge/", "", "",
                            {{"up_wreq", &t.wreq},
                             {"up_wrsp", &t.wrsp},
                             {"up_rreq", &t.rreq},
                             {"up_rrsp", &t.rrsp},
                             {"down_wreq", &out_wreq},
                             {"down_wrsp", &out_wrsp},
                             {"down_rreq", &out_rreq},
                             {"down_rrsp", &out_rrsp}},
                            {}, merge_hints);
      if (transport) {
        transport->claim(b, first);
        transport->idle.push_back(at_rest(b, t.merge.states, upsize_rest));
      }
      if (t.cut)
        c.drive(*t.cut, c.and_(ep.bound.at("cut"), t.merge.bound.at("word_end")));
      if (t.wrap_end)
        c.drive(*t.wrap_end, t.merge.bound.at("wrap_end"));
      if (stored)
        c.drive(hints.at("read_stored"), t.merge.bound.at("read_stored"));
      if (tails) {
        c.drive(hints.at("read_tail"),
                c.and_(c.transfer(t.rrsp), t.rrsp.data[c.endpoint_field_index(true, "last")]));
        c.bind(t.key + "/outlet.read_tail", hints.at("read_tail"));
        // The merge's last beat of a read may leave while the outlet's protocol zone rests.
        if (auto *zone = c.region("target/" + target + "/protocol"))
          zone->wake.push_back(tail_wake(t, hints.at("read_tail")));
      }
      c.bind("dep/" + t.key + "/merge.up_wreq.ready", t.wreq.ready);
      c.bind("dep/" + t.key + "/merge.up_rreq.ready", t.rreq.ready);
      c.bind("dep/" + t.key + "/merge.up_wrsp.ready", t.wrsp.ready);
      c.bind("dep/" + t.key + "/merge.up_rrsp.ready", t.rrsp.ready);
      c.bind("dep/" + t.key + "/merge.down_wrsp.ready", out_wrsp.ready);
      c.bind("dep/" + t.key + "/merge.down_rrsp.ready", out_rrsp.ready);
      if (stored) {
        c.bind("dep/" + t.key + "/merge/stored.state", t.merge.bound.at("read_stored"));
        c.bind("dep/" + t.key + "/merge/stored.rrsp.ready", t.rrsp.ready);
        c.bind("dep/" + t.key + "/merge/stored.wrsp.ready", t.wrsp.ready);
      }
    }
    return ep;
  }

  // One direction's packet record (write, then read). With a merge in front, a packet's
  // lifecycle spans the merge and the outlet, from its first source beat to its B or last R.
  void record(TargetSide &t, bool read, ValueId acquire, ValueId release,
              std::vector<ValueId> payload, std::vector<ValueId> control) {
    const auto &request = read ? t.rreq : t.wreq;
    const auto &response = read ? t.rrsp : t.wrsp;
    if (t.upsize) {
      acquire = c.and_(c.transfer(request), request.data[c.endpoint_field_index(false, "first")]);
      release = c.transfer(response);
      if (read)
        release = c.and_(release, response.data[c.endpoint_field_index(true, "last")]);
    }
    const auto resource = t.key + (read ? "/read" : "/write");
    c.bind(resource + ".acquire", acquire);
    c.bind(resource + ".release", release);
    t.acquired[read] = acquire;
    t.released[read] = release;
    if (t.shared_bus && read) {
      // Count minus (out - in); one direction acquires at a time.
      const auto in = c.or_(t.acquired[0], t.acquired[1]),
                 out = c.or_(t.released[0], t.released[1]);
      const auto step = b.select(out, b.constant(t.count_bits, 1), b.constant(t.count_bits, 0));
      b.update(
          t.count,
          b.binary(Op::Subtract, t.count,
                   b.select(in, b.binary(Op::Subtract, step, b.constant(t.count_bits, 1)), step)));
      b.update(t.turn, b.select(in, t.acquired[1], t.turn));
    } else if (t.miss_answer && read) {
      control.insert(control.end(), {*t.miss_seen, *t.miss_answer, *t.miss_replied});
      if (t.read_turn)
        control.insert(control.end(), {*t.read_turn, *t.miss_owed});
    }
    for (const auto &[name, q] : t.merge.states)
      if (name.starts_with(read ? "r." : "w."))
        payload.push_back(q);
    if (read)
      control.insert(control.end(), t.merger.begin(), t.merger.end());
    c.out.storage.push_back({resource, c.clock, payload, control, acquire, release});
  }

  // A log bank target: the outlet and its bank on one byte-serial path. The bank's fields answer
  // from its own registers; a hardware value reads zero until something drives it.
  void attach_target_log_bank(unsigned o, TargetSide &t) {
    // The outlet holds what it keeps of one word: see bus_open.
    if (!t.one_packet)
      throw std::logic_error("A register window target admits one packet at a time");
    const auto &tp = plan.targets[o];
    const auto &banks = tp.log_bank->banks;
    const auto ready = c.wire(1), out_valid = c.wire(1), out_tail = c.wire(1);
    const auto out_data = c.wire(register_frame_word_bits);
    const bool crossed = crossed_bank(o);
    std::map<std::string, ValueId> inputs{{"bank_ready", ready},
                                          {"bank_out_valid", out_valid},
                                          {"bank_out_data", out_data},
                                          {"bank_out_tail", out_tail}};
    if (!crossed) {
      inputs["bank_read_sample"] = c.wire(1);
      inputs["bank_read_word"] = c.wire(32);
    }
    const auto outlet = import_outlet(
        o, t, admitted(lower_log_bank_outlet(log_bank_outlet_profile(plan, o), !crossed)), {},
        inputs);
    if (t.wrap_end && t.upsize)
      c.drive(*t.wrap_end, outlet.bound.at("wrap_end"));
    // Read data arrives with no word on a face; the bank itself keeps the domain's clock.
    if (auto *zone = c.region("target/" + tp.name + "/protocol"))
      zone->wake.push_back(out_valid);
    std::vector<Imported> imported_banks;
    std::vector<BankRead> reads;
    const BankRequest face{
        [&](const std::string &signal) { return outlet.bound.at("bank_" + signal); },
        outlet.bound.at("bank_out_ready")};
    const BankOutputs answer{ready, out_valid, out_data, out_tail};
    if (crossed)
      import_crossed_window(o, t, face, answer, imported_banks);
    else if (banks.back().branch == 0)
      import_branch(o, t, 0, face, answer, imported_banks, reads);
    else
      // The word register stands between the outlet and the branches.
      imported_banks.push_back(import_log_bank_switch(
          o, t, face, answer,
          [&](unsigned k, const BankRequest &branch, const BankOutputs &drives) {
            import_branch(o, t, k, branch, drives, imported_banks, reads);
          }));
    if (crossed)
      own_crossed_banks(o, imported_banks);
    else {
      const auto read = join_bank_reads(reads);
      c.drive(inputs.at("bank_read_sample"), read.sample);
      c.drive(inputs.at("bank_read_word"), read.word);
      // The bank can sample the word before its acknowledgement reaches the outlet.
      if (auto *zone = c.region("target/" + tp.name + "/protocol"))
        zone->wake.push_back(read.sample);
    }
    Names words[2];
    words[1].first = {"r.gather"};
    std::set<std::string> assigned;
    for (bool read : {false, true}) {
      std::vector<ValueId> payload, control;
      consume_states(outlet, words[read], assigned, payload, control);
      const auto &request = read ? t.rreq : t.wreq;
      record(t, read, c.transfer(request), c.transfer(read ? t.rrsp : t.wrsp), payload, control);
    }
    std::vector<ValueId> control{t.count, t.turn};
    if (t.miss_seen)
      control.insert(control.end(), {*t.miss_seen, *t.miss_answer, *t.miss_replied});
    for (const auto &[name, value] : outlet.states)
      if (!assigned.contains(name))
        control.push_back(value);
    if (!crossed)
      for (const auto &bank : imported_banks)
        for (const auto &[name, value] : bank.states)
          control.push_back(value);
    const auto taken = outlet.bound.at("bus.taken");
    c.bind(t.key + "/bus.acquire", taken);
    c.bind(t.key + "/bus.release", taken);
    c.out.storage.push_back({t.key + "/bus", c.clock, {}, control, taken, taken});
  }

  struct BankRequest {
    std::function<ValueId(const std::string &)> signal;
    ValueId answer_ready;
  };
  struct BankOutputs {
    ValueId ready, valid, data, tail;
  };
  struct BankRead {
    ValueId sample, word;
  };
  BankRead join_bank_reads(const std::vector<BankRead> &reads) {
    std::vector<ValueId> samples, words;
    for (const auto &read : reads) {
      samples.push_back(read.sample);
      words.push_back(read.word);
    }
    return {treadle::join(b, samples), treadle::join(b, words)};
  }
  bool crossed_bank(unsigned o) const {
    const auto &tp = plan.targets[o];
    return plan.clocked() && !tp.log_bank->domain.empty() &&
           tp.log_bank->domain != plan.object_domains.at("target/" + tp.name);
  }
  // The clock adapter named by a serial path.
  const ClockCut &serial_cut(const std::string &segment) const {
    return *std::ranges::find(plan.cuts, "cut/" + segment, &ClockCut::name);
  }
  // What serves branch k of a switch: its request, and the wires of its answer to drive.
  using BranchImport = std::function<void(unsigned, const BankRequest &, const BankOutputs &)>;
  // The log bank switch in front of several branches of banks, and the branches' answers merged.
  // Registered, it holds the word and the branch it goes to; unregistered, the register before it
  // does. Returns the switch; its request comes as named and takes the merged answer's ready.
  Imported import_log_bank_switch(unsigned o, const TargetSide &t, const BankRequest &from,
                                  const BankOutputs &to, const BranchImport &branch_of,
                                  bool registered = true) {
    const auto branch_count = plan.targets[o].log_bank->banks.back().branch + 1;
    const auto hardware =
        admitted(lower_log_bank_switch("t" + std::to_string(o), branch_count, registered));
    std::vector<BankOutputs> branches;
    std::ranges::generate_n(std::back_inserter(branches), branch_count, [&] {
      return BankOutputs{c.wire(1), c.wire(1), c.wire(register_frame_word_bits), c.wire(1)};
    });
    Imported fabric;
    std::map<std::string, ValueId> faces;
    c.import_component(
        hardware, t.key + "/switch/", fabric,
        [&](const Port &port) -> ValueId {
          const auto &signal = port.signal;
          if (signal.starts_with("in_"))
            return from.signal(signal.substr(3));
          const auto &branch =
              branches.at(std::stoul(signal.substr(signal.find_first_of("0123456789"))));
          if (signal.ends_with("_ready"))
            return branch.ready;
          return signal.ends_with("_valid")  ? branch.valid
                 : signal.ends_with("_data") ? branch.data
                                             : branch.tail;
        },
        [&](const Port &port, ValueId value) {
          if (port.signal == "in_ready")
            c.drive(to.ready, value);
          else if (port.signal == "back_valid")
            c.drive(to.valid, value);
          else if (port.signal == "back_data")
            c.drive(to.data, value);
          else if (port.signal == "back_tail")
            c.drive(to.tail, value);
          else
            faces[port.signal] = value;
        });
    for (unsigned k = 0; k < branch_count; ++k) {
      const auto out = "out" + std::to_string(k) + "_";
      if (registered) {
        const auto stem = "dep/" + t.key + "/switch/branch" + std::to_string(k);
        c.bind(stem + ".in.ready", to.ready);
        c.bind(stem + ".out.ready", branches[k].ready);
        c.bind(stem + ".out.valid", faces.at(out + "valid"));
      }
      const BankRequest face{
          [&faces, out](const std::string &signal) { return faces.at(out + signal); },
          from.answer_ready};
      branch_of(k, face, branches[k]);
    }
    return fabric;
  }
  // The serializer of a crossed answer: the sampled read word and the access's header, as frame
  // words to the response crossing.
  void import_read_frame(const std::string &id, const std::vector<BankRead> &reads,
                         ValueId complete, ValueId header, ValueId ready, const BankOutputs &to,
                         std::vector<Imported> &imported) {
    const auto read = join_bank_reads(reads);
    c.import_component(
        admitted(lower_log_bank_read_frame()), id, imported.emplace_back(),
        [&](const Port &port) {
          if (port.endpoint == "read")
            return port.signal == "sample" ? read.sample : read.word;
          if (port.endpoint == "access")
            return port.signal == "complete" ? complete : header;
          return ready;
        },
        [&](const Port &port, ValueId value) {
          c.drive(port.signal == "valid"  ? to.valid
                  : port.signal == "data" ? to.data
                                          : to.tail,
                  value);
        });
  }
  // The banks of a window in another clock domain than its target's outlet. The serial words go
  // through one crossing and the answers through another, however many logs the window serves.
  // With several, each word carries its branch, and the crossing's output register holds the word
  // that the switch steers to its branch. The banks' registers answer to their own domain.
  void import_crossed_window(unsigned o, const TargetSide &t, const BankRequest &from,
                             const BankOutputs &to, std::vector<Imported> &imported) {
    const auto &tp = plan.targets[o];
    const auto &log_bank = *tp.log_bank;
    const auto stem = "log_bank/" + tp.name;
    const bool branched = log_bank.banks.back().branch != 0;
    const std::array<std::string, 2> ends{};
    Channel sent{from.signal("valid"), to.ready, {from.signal("data"), from.signal("tail")}};
    std::vector<unsigned> widths{register_frame_word_bits, 1};
    if (branched) {
      sent.data.push_back(from.signal("branch"));
      widths.push_back(b.ir.values.at(sent.data.back().index).width);
    }
    const auto request = c.cross_async(serial_cut(stem + "/request"), widths, sent, ends);
    const std::vector<unsigned> word{register_frame_word_bits, 1};
    const auto answer = c.channel(word);
    const auto response = c.cross_async(serial_cut(stem + "/response"), word, answer, ends);
    c.drive(to.valid, response.valid);
    c.drive(to.data, response.data[0]);
    c.drive(to.tail, response.data[1]);
    c.drive(response.ready, from.answer_ready);
    const auto kept = std::pair{c.clock, c.reset};
    std::tie(c.clock, c.reset) = c.domains.at(log_bank.domain);
    // There is one acknowledgement per admitted access. A serializer can always accept it: the
    // next access starts only after the outlet has received the previous frame.
    const auto serve = [&](const std::string &id, unsigned k,
                           const std::function<ValueId(const std::string &)> &word,
                           const BankOutputs &answered) {
      std::vector<BankRead> reads;
      const auto complete = c.wire(1), header = c.wire(register_frame_word_bits);
      const BankRequest face{word, b.constant(1, 1)};
      const BankOutputs acknowledged{answered.ready, complete, header, c.wire(1)};
      import_branch(o, t, k, face, acknowledged, imported, reads);
      import_read_frame(id, reads, complete, header, answer.ready, answered, imported);
    };
    const auto crossed_word = [&request](const std::string &signal) {
      return signal == "valid"  ? request.valid
             : signal == "data" ? request.data[0]
             : signal == "tail" ? request.data[1]
                                : request.data.at(2);
    };
    const BankOutputs merged{request.ready, answer.valid, answer.data[0], answer.data[1]};
    // With several logs each branch has its serializer next to its banks, and the switch merges
    // the serializers' words. One packet is on the path, so one serializer speaks at a time.
    if (branched)
      imported.push_back(import_log_bank_switch(
          o, t, {crossed_word, b.constant(1, 1)}, merged,
          [&](unsigned k, const BankRequest &face, const BankOutputs &answered) {
            serve(t.key + log_bank_branch_suffix(log_bank, k) + "/read_frame/", k, face.signal,
                  answered);
          },
          false));
    else
      serve(t.key + "/read_frame/", 0, crossed_word, merged);
    std::tie(c.clock, c.reset) = kept;
  }
  // Names the registers of banks in another domain than the target's.
  void own_crossed_banks(unsigned o, const std::vector<Imported> &imported) {
    for (std::size_t k = 0; k < imported.size(); ++k)
      for (const auto &[name, value] : imported[k].states)
        c.bind("log_bank/bank/" + plan.targets[o].name + "/" + std::to_string(k) + "/" + name,
               value);
  }

  // The banks of a chain between two register stages. One bank adds about three gate levels to
  // the path of the ready that runs back through the chain; eight keep it below the paths of the
  // rest of a network.
  static constexpr std::size_t log_bank_chain_segment = 8;
  // One bank of a log bank target. Its request comes as named and takes the answer's ready; the
  // wires it drives are given, and its logger's fields and controls go by the bank's place.
  // A branch's banks in series. A word not for a bank passes it, and so does the answer of a bank
  // before it: one cycle each.
  void import_branch(unsigned o, const TargetSide &t, unsigned branch, const BankRequest &request,
                     const BankOutputs &drives, std::vector<Imported> &imported,
                     std::vector<BankRead> &reads) {
    const auto &banks = plan.targets[o].log_bank->banks;
    std::vector<unsigned> members;
    for (unsigned k = 0; k < banks.size(); ++k)
      if (banks[k].branch == branch)
        members.push_back(k);
    // What each bank but the last hands on, and what the next bank takes. After every eighth bank
    // a register stage stands between the two, in both directions: no ready of a bank reaches
    // past a segment.
    std::vector<BankOutputs> sent, taken;
    std::vector<Imported> stages;
    for (std::size_t n = 0; n + 1 < members.size(); ++n) {
      const BankOutputs handed{c.wire(1), c.wire(1), c.wire(register_frame_word_bits), c.wire(1)};
      sent.push_back(handed);
      if ((n + 1) % log_bank_chain_segment != 0) {
        taken.push_back(handed);
        continue;
      }
      const BankOutputs past{c.wire(1), c.wire(1), c.wire(register_frame_word_bits), c.wire(1)};
      taken.push_back(past);
      const auto id = t.key + log_bank_branch_suffix(*plan.targets[o].log_bank, branch) + "/stage" +
                      std::to_string((n + 1) / log_bank_chain_segment) + "/";
      c.import_component(
          admitted(lower_log_bank_stage()), id, stages.emplace_back(),
          [&](const Port &port) -> ValueId {
            return port.signal == "in_valid"  ? handed.valid
                   : port.signal == "in_data" ? handed.data
                   : port.signal == "in_tail" ? handed.tail
                                              : past.ready;
          },
          [&](const Port &port, ValueId value) {
            c.drive(port.signal == "in_ready"    ? handed.ready
                    : port.signal == "out_valid" ? past.valid
                    : port.signal == "out_data"  ? past.data
                                                 : past.tail,
                    value);
          });
    }
    for (std::size_t n = 0; n < members.size(); ++n) {
      const auto before = n ? &taken[n - 1] : nullptr;
      const auto after = n + 1 < members.size() ? &sent[n] : nullptr;
      BankRequest asked{request.signal, after ? after->ready : request.answer_ready};
      if (before)
        asked.signal = [before](const std::string &signal) {
          return signal == "valid" ? before->valid : signal == "data" ? before->data : before->tail;
        };
      auto outputs = after ? *after : drives;
      outputs.ready = before ? before->ready : drives.ready;
      imported.push_back(import_bank(o, t, members[n], asked, outputs, reads.emplace_back()));
    }
    std::ranges::move(stages, std::back_inserter(imported));
  }
  static std::string bank_scope(unsigned k) { return k ? "bank" + std::to_string(k) + "/" : ""; }
  Imported import_bank(unsigned o, const TargetSide &t, unsigned k, const BankRequest &request,
                       const BankOutputs &drives, BankRead &read) {
    const auto &log_bank = *plan.targets[o].log_bank;
    const auto bank_hardware = admitted(lower_register_bank(log_bank.banks[k].plan, true));
    const auto scope = bank_scope(k);
    Imported bank;
    c.import_component(
        bank_hardware, t.key + "/" + (k ? "bank" + std::to_string(k) : std::string("bank")) + "/",
        bank,
        [&](const Port &port) -> ValueId {
          if (port.endpoint == "field") {
            if (!plan.error_logs.empty())
              return logger_fields.emplace(scope + port.signal, c.wire(port.width)).first->second;
            return b.constant(port.width, 0);
          }
          if (port.endpoint == "response")
            return request.answer_ready;
          return request.signal(port.signal);
        },
        [&](const Port &port, ValueId value) {
          if (port.endpoint == "field")
            logger_controls[scope + port.signal] = value;
          else if (port.endpoint == "read") {
            if (port.signal == "sample")
              read.sample = value;
            else
              read.word = value;
          } else if (port.endpoint == "request")
            c.drive(drives.ready, value);
          else if (port.signal == "valid")
            c.drive(drives.valid, value);
          else if (port.signal == "data")
            c.drive(drives.data, value);
          else if (port.signal == "tail")
            c.drive(drives.tail, value);
        });
    return bank;
  }

  // The error events of an observed target. A request head fixes what its packet's record says; a
  // response word moved makes the event (error_logger.hpp).
  void observe_target(unsigned o, const TargetSide &t, const Channel &rejoined) {
    for (const auto &observer : plan.error_logs)
      for (std::size_t k = 0; k < observer.observed.size(); ++k)
        if (observer.observed[k].target == o)
          observed_events[observer.logger.name + "/" + std::to_string(k)] =
              target_events(observer, observer.observed[k], t, rejoined);
  }
  std::map<std::string, ValueId> target_events(const ErrorLogPlan &observer,
                                               const ObservedTarget &seen, const TargetSide &t,
                                               const Channel &rejoined) {
    const auto &shape = observer.logger.shape;
    const auto id = "observe/" + plan.targets[seen.target].name + "/";
    const auto top_bit = std::uint64_t{1} << (shape.address_bits - 1);
    const auto all_ones = top_bit | (top_bit - 1);
    const auto mask_bits = [](unsigned bits) -> std::uint64_t {
      return bits == 0 ? 0ULL : bits >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << bits) - 1;
    };
    const auto low_bits = std::min(observer.target_address_bits.value_or(8U), shape.address_bits);
    const auto low_mask = mask_bits(low_bits);
    const auto field_of = [&](const Channel &request, const char *name) {
      return request.data[c.endpoint_field_index(false, name)];
    };
    const auto fit = [&](ValueId value, unsigned bits) {
      const auto have = b.ir.values.at(value.index).width;
      return have == bits  ? value
             : have < bits ? b.unary(Op::ZeroExtend, value, bits)
                           : b.slice(value, 0, bits);
    };
    // A target of one burst holds one packet, whichever its direction: its head fixes the record.
    const auto request_head = [&](const Channel &request) {
      return c.and_(c.transfer(request), field_of(request, "first"));
    };
    const auto write_head = request_head(t.wreq), read_head = request_head(t.rreq);
    const auto of_request = [&](const char *name) {
      return b.select(write_head, field_of(t.wreq, name), field_of(t.rreq, name));
    };
    const auto start = b.slice(of_request("start_address"), 0, shape.address_bits);
    const auto source = of_request("source");
    const auto miss = of_request("error");
    const auto burst_kind = of_request("burst");
    const auto head = c.or_(write_head, read_head);
    // Build each present route field directly and pack as {entry, target, initiator, id}.
    std::vector<ValueId> from_source;
    from_source.reserve(seen.sources.size());
    std::ranges::transform(
        seen.sources, std::back_inserter(from_source), [&](const ObservedSource &row) {
          return plan.source_bits > 1 ? c.eq(b.slice(source, 1, plan.source_bits - 1), row.source)
                                      : b.constant(1, 1);
        });
    ValueId route_now{};
    if (shape.route_bits) {
      bool has_route_part = false;
      const auto append_field = [&](ValueId part) {
        route_now = has_route_part ? b.concat(part, route_now) : part;
        has_route_part = true;
      };
      if (shape.id_bits) {
        std::vector<std::size_t> keep_rows;
        for (std::size_t idx = 0; idx < seen.sources.size(); ++idx)
          if (seen.sources[idx].keeps_id)
            keep_rows.push_back(idx);
        ValueId id_val = b.constant(shape.id_bits, 0);
        if (keep_rows.size() == seen.sources.size() && !keep_rows.empty()) {
          id_val = fit(of_request("id"), shape.id_bits);
        } else if (!keep_rows.empty()) {
          const auto keep_cond = std::accumulate(
              std::next(keep_rows.begin()), keep_rows.end(), from_source[keep_rows.front()],
              [&](ValueId acc, std::size_t idx) { return c.or_(acc, from_source[idx]); });
          id_val = b.select(keep_cond, fit(of_request("id"), shape.id_bits),
                            b.constant(shape.id_bits, 0));
        }
        append_field(id_val);
      }
      if (shape.initiator_bits) {
        ValueId init_val = b.constant(shape.initiator_bits, 0);
        if (seen.sources.size() == 1) {
          init_val = b.constant(shape.initiator_bits,
                                observer.initiators.at(plan.sources[seen.sources[0].source].name));
        } else {
          bool has_init = false;
          for (std::size_t idx = 0; idx < seen.sources.size(); ++idx) {
            const auto init_idx =
                observer.initiators.at(plan.sources[seen.sources[idx].source].name);
            if (init_idx == 0)
              continue;
            const auto piece =
                (shape.initiator_bits == 1 && init_idx == 1)
                    ? from_source[idx]
                    : b.select(from_source[idx], b.constant(shape.initiator_bits, init_idx),
                               b.constant(shape.initiator_bits, 0));
            init_val = has_init ? b.binary(Op::BitOr, init_val, piece) : piece;
            has_init = true;
          }
        }
        append_field(init_val);
      }
      if (shape.target_bits) {
        const auto target_idx = observer.targets.at(plan.targets[seen.target].name);
        std::vector<std::size_t> cross_rows;
        for (std::size_t idx = 0; idx < seen.sources.size(); ++idx)
          if (seen.sources[idx].miss_target != target_idx)
            cross_rows.push_back(idx);
        ValueId target_val = b.constant(shape.target_bits, target_idx);
        if (!cross_rows.empty()) {
          const auto cross_target = seen.sources[cross_rows.front()].miss_target;
          ValueId cross_cond = miss;
          if (cross_rows.size() != seen.sources.size()) {
            const auto any_cross = std::accumulate(
                std::next(cross_rows.begin()), cross_rows.end(), from_source[cross_rows.front()],
                [&](ValueId acc, std::size_t idx) { return c.or_(acc, from_source[idx]); });
            cross_cond = c.and_(miss, any_cross);
          }
          target_val = b.select(cross_cond, b.constant(shape.target_bits, cross_target),
                                b.constant(shape.target_bits, target_idx));
        }
        append_field(target_val);
      }
      if (shape.entry_bits) {
        std::map<std::tuple<std::uint64_t, std::uint64_t, unsigned>, bool> nonzero_blocks;
        for (const auto &row : seen.sources)
          for (const auto &block : row.blocks)
            if (block.entry != 0)
              nonzero_blocks[{block.base, block.size, block.entry}] = true;
        auto hit_entry = b.constant(shape.entry_bits, 0);
        bool has_hit = false;
        const auto whole = of_request("address");
        const auto width = b.ir.values.at(whole.index).width;
        const auto top = std::min(width, seen.entry_address_bits.value_or(width));
        for (const auto &[key, ignored] : nonzero_blocks) {
          (void)ignored;
          const auto [base, size, entry] = key;
          const auto bits = static_cast<unsigned>(std::countr_zero(size));
          const auto prefix = top == width ? base : base & ((std::uint64_t{1} << top) - 1);
          const auto hit = bits >= top ? b.constant(1, 1)
                                       : b.binary(Op::Equal, b.slice(whole, bits, top - bits),
                                                  b.constant(top - bits, prefix >> bits));
          const auto piece = (shape.entry_bits == 1 && entry == 1)
                                 ? hit
                                 : b.select(hit, b.constant(shape.entry_bits, entry),
                                            b.constant(shape.entry_bits, 0));
          hit_entry = has_hit ? b.binary(Op::BitOr, hit_entry, piece) : piece;
          has_hit = true;
        }
        bool any_miss_nz = false;
        bool uniform_miss = !seen.sources.empty();
        const unsigned first_miss = seen.sources.empty() ? 0U : seen.sources[0].miss_entry;
        for (const auto &row : seen.sources) {
          any_miss_nz = any_miss_nz || row.miss_entry != 0;
          uniform_miss = uniform_miss && row.miss_entry == first_miss;
        }
        ValueId miss_entry = b.constant(shape.entry_bits, 0);
        if (any_miss_nz) {
          if (uniform_miss) {
            miss_entry = b.constant(shape.entry_bits, first_miss);
          } else {
            bool has_miss = false;
            for (std::size_t idx = 0; idx < seen.sources.size(); ++idx)
              if (seen.sources[idx].miss_entry != 0) {
                const auto me = seen.sources[idx].miss_entry;
                const auto piece =
                    (shape.entry_bits == 1 && me == 1)
                        ? from_source[idx]
                        : b.select(from_source[idx], b.constant(shape.entry_bits, me),
                                   b.constant(shape.entry_bits, 0));
                miss_entry = has_miss ? b.binary(Op::BitOr, miss_entry, piece) : piece;
                has_miss = true;
              }
          }
        }
        const auto entry_val = (nonzero_blocks.empty() && !any_miss_nz)
                                   ? b.constant(shape.entry_bits, 0)
                                   : b.select(miss, miss_entry, hit_entry);
        append_field(entry_val);
      }
    }
    auto kept = b.constant(shape.address_bits, 0);
    bool uniform_kept = !seen.sources.empty();
    const auto first_kept = seen.sources.empty() ? 0ULL : (seen.sources[0].miss_mask & all_ones);
    for (const auto &row : seen.sources)
      uniform_kept = uniform_kept && ((row.miss_mask & all_ones) == first_kept);
    if (uniform_kept) {
      kept = b.constant(shape.address_bits, first_kept);
    } else {
      bool has_kept = false;
      for (std::size_t idx = 0; idx < seen.sources.size(); ++idx) {
        const auto mask = seen.sources[idx].miss_mask & all_ones;
        if (mask != 0) {
          const auto piece = b.select(from_source[idx], b.constant(shape.address_bits, mask),
                                      b.constant(shape.address_bits, 0));
          kept = has_kept ? b.binary(Op::BitOr, kept, piece) : piece;
          has_kept = true;
        }
      }
    }
    const auto whole_low = observer.whole_record ? all_ones : low_mask;
    const auto hit_record = b.binary(Op::BitAnd, start, b.constant(shape.address_bits, whole_low));
    const auto kept_address = b.select(miss, b.binary(Op::BitAnd, start, kept), hit_record);
    // The fields a request head fixes for its response's record.
    std::map<std::string, ValueId> fields{{"address", kept_address},
                                          {"write", write_head},
                                          {"wrap", c.eq(burst_kind, 2)},
                                          {"miss", miss}};
    if (shape.route_bits)
      fields["route"] = route_now;
    // The source fixed a burst's length and a miss's lock; an APB transfer's length is its word's.
    if (!observer.logger.fixed_length) {
      const auto fixed_there = of_request("record");
      fields["last_offset"] = b.slice(fixed_there, 0, shape.length_bits);
      fields["exclusive"] = b.slice(fixed_there, shape.length_bits, 1);
    }
    if (shape.user_bits) {
      // A record keeps the user bits below the AXI5 attributes.
      auto ordered = of_request("user");
      if (plan.axi5_attributes.bits())
        ordered = b.slice(ordered, 0, shape.user_bits);
      // Without kept fields a target's error records no flags; a miss's still does.
      fields["user_flags"] =
          observer.whole_record ? ordered : b.select(miss, ordered, b.constant(shape.user_bits, 0));
    }
    if (shape.audit_bits)
      fields["audit_flags"] = of_request("audit");
    const auto &target = plan.targets[seen.target];
    const bool one = target.outstanding == 1;
    const bool axi4 = target.protocol == Protocol::Axi4;
    const bool registered_pool =
        !one && target.external_protocol == Protocol::Axi4 && !t.shared_bus && !target.log_bank &&
        !target.tilelink_packet_outlet() && !target.upsize && !target.timeout &&
        target.atomic == AtomicAccess::None && !t.admits;
    const auto write_moved = c.transfer(t.wrsp), read_moved = c.transfer(t.rrsp);
    const auto response = [&](const char *name) {
      const auto at = c.endpoint_field_index(true, name);
      return one ? b.select(write_moved, t.wrsp.data[at], t.rrsp.data[at]) : rejoined.data[at];
    };
    const auto read_field = [&](const char *name) {
      return t.rrsp.data[c.endpoint_field_index(true, name)];
    };
    const auto moved = one ? c.or_(write_moved, read_moved) : c.transfer(rejoined);
    const auto is_first = response("first"), is_last = response("last");
    // A read word that came after two cycles or more without one at the target's port heads a
    // packet of its own, when it is not its burst's first.
    auto cut = b.constant(1, 0);
    ValueId continuation{}, split = cut;
    if (axi4) {
      const auto port_valid = c.wire(1), port_ready = c.wire(1);
      observed_reads.emplace(seen.target, std::pair{port_valid, port_ready});
      const auto quiet = b.state(2, c.clock, c.reset), marked = b.state(1, c.clock, c.reset);
      c.bind(id + "quiet", quiet);
      c.bind(id + "marked", marked);
      const auto idle_long = b.slice(quiet, 1, 1);
      b.update(quiet, b.select(port_valid, b.constant(2, 0),
                               b.concat(b.slice(quiet, 0, 1), b.constant(1, 1))));
      const auto taken = c.and_(port_valid, port_ready);
      const auto arrived = c.and_(taken, idle_long);
      b.update(marked, b.select(read_moved, b.constant(1, 0), c.or_(marked, arrived)));
      split = c.or_(marked, arrived);
    }
    std::map<std::string, ValueId> kept_fields;
    if (one) {
      for (const auto &[name, value] : fields)
        kept_fields[name] = latched(id + name, value, head);
    } else {
      const auto with_id = plan.burst_id_bits != 0;
      const auto key_of = [&](ValueId from_source, const auto &id_field) {
        if (axi4 && seen.sources.size() == 1 && plan.source_bits > 1)
          from_source = b.slice(from_source, 0, 1);
        return with_id ? b.concat(from_source, id_field()) : from_source;
      };
      const auto response_key = key_of(response("source"), [&] { return response("id"); });
      kept_fields = held_contexts(id, target.outstanding, fields, head,
                                  key_of(source, [&] { return of_request("id"); }), response_key,
                                  c.and_(moved, is_last), registered_pool);
      // So does one after a word of another burst, a write response included.
      const auto last_key = latched(id + "last_key", response_key, moved);
      const auto cut_key =
          axi4 ? key_of(read_field("source"), [&] { return read_field("id"); }) : response_key;
      const auto key_diff = c.not_(b.binary(Op::Equal, last_key, cut_key));
      if (axi4)
        split = c.or_(split, key_diff);
      else
        cut = c.or_(cut, c.and_(read_moved, c.and_(c.not_(is_first), key_diff)));
    }
    if (axi4) {
      continuation = c.not_(is_first);
      cut = c.and_(continuation, split);
    }
    const auto result = response("result");
    auto result_ok_bit = b.binary(Op::Equal, result, b.constant(plan.result_bits(), 0));
    if ((plan.extended_read_ok || plan.extended_write_result) && plan.result_bits() == 3)
      result_ok_bit =
          c.or_(result_ok_bit, c.or_(b.binary(Op::Equal, result, b.constant(3, result_prefetched)),
                                     b.binary(Op::Equal, result, b.constant(3, result_okaydirty))));
    const auto failed = c.or_(response("error"), b.unary(Op::BitNot, result_ok_bit, 1));
    // A packet that starts at a cut records the low address bits of its first failed word.
    // Only the cut itself starts a packet for the probe's first-failure tracking.
    auto partial = cut;
    if (axi4) {
      const auto cut_started = b.state(1, c.clock, c.reset);
      c.bind(id + "cut_started", cut_started);
      partial = c.and_(continuation, c.or_(split, cut_started));
      b.update(cut_started, b.select(read_moved, c.and_(c.not_(is_last), partial), cut_started));
    }
    // A local length descriptor is tagged separately from a native target DECERR.
    const auto decode_word = !plan.failure_classes ? b.constant(1, 0)
                             : decode_flag(plan)   ? response("error")
                                                   : c.eq(result, 3);
    const auto first_moved = c.and_(moved, is_first);
    const auto decode_held = latched(id + "decode_packet", decode_word, first_moved);
    const auto decode_packet = b.select(is_first, decode_word, decode_held);
    std::map<std::string, ValueId> event{
        {"moved", moved},
        // A decode miss has one event, at its last word.
        {"head",
         c.or_(b.select(c.or_(kept_fields.at("miss"), decode_packet), is_last, is_first), cut)},
        {"cut", cut},
        {"tail", is_last},
        {"failed", failed},
    };
    for (const auto &[name, value] : kept_fields)
      event[name] = value;
    // Such a packet's record has only its word's low address bits, and says so.
    const auto word =
        b.binary(Op::BitAnd,
                 b.slice(axi4 ? read_field("address") : response("address"), 0, shape.address_bits),
                 b.constant(shape.address_bits, low_mask));
    event["address"] = b.select(partial, word, event.at("address"));
    const bool full_target_address = observer.whole_record || low_bits == shape.address_bits;
    const auto low_only = full_target_address ? b.constant(1, 0) : c.not_(kept_fields.at("miss"));
    event["address_partial"] = c.or_(partial, low_only);
    if (shape.class_bits) {
      const auto bits = shape.class_bits;
      auto code = b.select(c.or_(decode_word, c.eq(result, 1)), b.constant(bits, ClassDecode),
                           b.constant(bits, ClassTarget));
      if (bits > error_class_bits)
        code = b.select(c.eq(result, result_translation_fault),
                        b.constant(bits, ClassTranslationFault), code);
      event["class"] = code;
    }
    return event;
  }
  // A target of several bursts holds a request's fields from its head until its response tail, a
  // response finding them as the oldest of its source and ID. Returns the found fields.
  std::map<std::string, ValueId> held_contexts(const std::string &id, unsigned contexts,
                                               const std::map<std::string, ValueId> &fields,
                                               ValueId head, ValueId request_key,
                                               ValueId response_key, ValueId tail,
                                               bool registered_pool = false) {
    const auto name = [&](unsigned k) { return id + "context" + std::to_string(k) + "."; };
    std::vector<ValueId> valid, stored_key, matches, selected, releases, allocates;
    std::map<std::pair<unsigned, unsigned>, ValueId> older;
    for (unsigned k = 0; k < contexts; ++k) {
      valid.push_back(b.state(1, c.clock, c.reset));
      stored_key.push_back(b.state(b.ir.values.at(request_key.index).width, c.clock, c.reset));
      c.bind(name(k) + "valid", valid[k]);
      c.bind(name(k) + "key", stored_key[k]);
      matches.push_back(c.and_(valid[k], b.binary(Op::Equal, stored_key[k], response_key)));
      for (unsigned j = k + 1; j < contexts; ++j) {
        older[{k, j}] = b.state(1, c.clock, c.reset);
        c.bind(name(k) + "older" + std::to_string(j), older[{k, j}]);
      }
    }
    for (unsigned k = 0; k < contexts; ++k) {
      auto pick = matches[k];
      for (unsigned j = 0; j < contexts; ++j)
        if (j != k) {
          const auto j_older = j < k ? older.at({j, k}) : c.not_(older.at({k, j}));
          pick = c.and_(pick, c.not_(c.and_(matches[j], j_older)));
        }
      selected.push_back(pick);
      releases.push_back(c.and_(pick, tail));
    }
    auto earlier_free = b.constant(1, 0);
    for (unsigned k = 0; k < contexts; ++k) {
      const auto free = registered_pool ? c.not_(valid[k]) : c.or_(c.not_(valid[k]), releases[k]);
      allocates.push_back(c.and_(head, c.and_(free, c.not_(earlier_free))));
      earlier_free = c.or_(earlier_free, free);
    }
    for (unsigned k = 0; k < contexts; ++k) {
      b.update(valid[k], c.or_(allocates[k], c.and_(valid[k], c.not_(releases[k]))));
      b.update(stored_key[k], b.select(allocates[k], request_key, stored_key[k]));
      for (unsigned j = k + 1; j < contexts; ++j) {
        const auto bit = older.at({k, j});
        b.update(bit, b.select(allocates[j], b.constant(1, 1),
                               b.select(allocates[k], b.constant(1, 0), bit)));
      }
    }
    std::map<std::string, ValueId> found;
    for (const auto &[field, value] : fields) {
      const auto width = b.ir.values.at(value.index).width;
      auto joined = b.constant(width, 0);
      for (unsigned k = 0; k < contexts; ++k) {
        const auto stored = b.state(width, c.clock, c.reset);
        b.update(stored, b.select(allocates[k], value, stored));
        c.bind(name(k) + field, stored);
        joined = b.binary(Op::BitOr, joined, b.select(selected[k], stored, b.constant(width, 0)));
      }
      found[field] = joined;
    }
    return found;
  }
  ValueId latched(const std::string &name, ValueId value, ValueId enable) {
    const auto state = b.state(b.ir.values.at(value.index).width, c.clock, c.reset);
    b.update(state, b.select(enable, value, state));
    c.bind(name, state);
    return state;
  }
  ValueId log_edge(const std::string &domain) {
    if (b.ir.values.at(c.domains.at(domain).first.index).op != Op::ClockGate)
      return c.bit(1);
    const auto edge = c.selected_edge(domain);
    c.bind("domain/" + domain + "/log_edge", edge);
    return edge;
  }
  bool decouple_log_payload(const ErrorLogPlan &observer) const {
    return std::ranges::any_of(observer.observed, [&](const ObservedTarget &seen) {
      return plan.targets[seen.target].protocol == Protocol::Axi4;
    });
  }
  std::vector<unsigned> related_log_probes(const std::string &log) const {
    std::vector<unsigned> probes;
    for (const auto &cut : plan.cuts)
      if (const auto *related = std::get_if<RelatedLogCut>(&cut.options);
          related && related->log == log)
        probes.push_back(related->probe);
    std::ranges::sort(probes);
    return probes;
  }
  ValueId log_event(const ErrorLogPlan &observer, const std::string &domain, const Port &port,
                    std::span<const unsigned> probes) {
    if (port.endpoint == "handover")
      return port.signal == "log_edge" ? log_edge(domain)
                                       : c.out.bindings.at("domain/" + domain + ".reset_port");
    const auto index = port.endpoint.substr(5);
    const auto k = static_cast<unsigned>(std::stoul(index));
    const auto &signals = observed_events.at(observer.logger.name + "/" + index);
    if (std::ranges::binary_search(probes, k)) {
      const auto &name = plan.targets[observer.observed[k].target].name;
      const auto &target = plan.object_domains.at("target/" + name);
      if (port.signal == "target_live")
        return c.domains.at(target).second;
      if (port.signal == "moved")
        return c.and_(signals.at(port.signal), log_edge(target));
    }
    return signals.at(port.signal);
  }
  struct ParityCandidate {
    ValueId valid, multiple;
    std::array<ValueId, 4> fields;
  };
  // A domain selects one complete checker record. A second event in the same cycle is a drop.
  ParityCandidate select_parity(std::span<const ParityCandidate> events) {
    if (events.empty())
      throw std::logic_error("A parity log's producer has no checkers");
    if (events.size() == 1)
      return events.front();
    const auto a = select_parity(events.first(events.size() / 2));
    const auto z = select_parity(events.subspan(events.size() / 2));
    ParityCandidate next{c.or_(a.valid, z.valid),
                         c.or_(c.or_(a.multiple, z.multiple), c.and_(a.valid, z.valid)),
                         {}};
    for (std::size_t i = 0; i < next.fields.size(); ++i)
      next.fields[i] = b.select(a.valid, a.fields[i], z.fields[i]);
    return next;
  }
  ParityCandidate checker_event(const ParityCheck &check, unsigned index,
                                const ErrorRecordShape &shape) {
    const auto at = [&](const std::string &field) { return c.out.bindings.at(check.id + field); };
    const auto header = at(".header_event"), payload = at(".payload_event");
    const auto lanes = c.out.bindings.find(check.id + ".payload_errors");
    const auto bits = shape.parity_group_bits;
    auto mask = b.constant(bits, 1);
    if (lanes != c.out.bindings.end()) {
      auto groups = lanes->second;
      if (b.ir.values.at(groups.index).width < bits)
        groups = b.unary(Op::ZeroExtend, groups, bits);
      mask = b.select(payload, groups, mask);
    }
    return {c.or_(header, payload),
            c.bit(0),
            {b.constant(shape.checker_bits, index), payload, c.bit(check.link.starts_with("rsp/")),
             mask}};
  }
  Channel parity_source(const ErrorLogPlan &observer, const std::string &domain,
                        const std::string &receiver) {
    const auto &shape = observer.logger.shape;
    std::vector<ParityCandidate> events;
    for (unsigned i = 0; i < c.out.parity_checks.size(); ++i) {
      const auto &check = c.out.parity_checks[i];
      if (check.domain == domain)
        events.push_back(checker_event(check, i, shape));
    }
    const auto event = select_parity(events);
    const auto prefix = "observe/" + observer.logger.name + "/parity/" + domain + "/";
    const auto [clock, reset] = c.domains.at(domain);
    const auto pending = b.state(1, clock, reset);
    Channel channel{pending, c.wire(1), {}};
    const auto waiting = c.and_(pending, c.not_(channel.ready));
    const auto take = c.and_(event.valid, c.not_(waiting));
    b.update(pending, c.or_(waiting, take));
    c.bind(prefix + "pending", pending);
    c.bind(prefix + "ready", channel.ready);
    const auto fields = parity_record_fields(shape);
    std::vector<unsigned> widths;
    for (const auto &[name, width] : fields) {
      const auto state = b.state(width, clock, reset);
      c.bind(prefix + name, state);
      widths.push_back(width);
      channel.data.push_back(state);
    }
    for (std::size_t k = 0; k < event.fields.size(); ++k) {
      const auto state = channel.data[k];
      b.update(state, b.select(take, event.fields[k], state));
    }
    const auto overflow = channel.data.back();
    const auto lost = c.and_(waiting, c.or_(overflow, event.valid));
    b.update(overflow, c.or_(lost, event.multiple));
    if (domain == receiver)
      return channel;
    return c.cross_async(serial_cut("log_bank/parity/" + observer.logger.name + "/" + domain),
                         widths, channel, {});
  }
  void attach_error_logs(bool parity) {
    const Builder::Step step(b, "error_logs");
    for (const auto &observer : plan.error_logs) {
      if (parity != !observer.parity_domains.empty())
        continue;
      const auto &name = observer.logger.name;
      // A face's name ends in its logger's place in the chain: none for the first.
      const auto scope = [&](const std::string &endpoint, std::size_t stem) {
        const auto place = endpoint.substr(stem);
        return bank_scope(observer.bank +
                          (place.empty() ? 0U : static_cast<unsigned>(std::stoul(place))));
      };
      // A logger apart from its targets: each target's sender and its crossing.
      std::vector<Channel> words;
      if (observer.logger.crossed)
        for (std::size_t k = 0; k < observer.observed.size(); ++k)
          words.push_back(import_sender(observer, static_cast<unsigned>(k)));
      const auto kept = std::pair{c.clock, c.reset};
      const auto &domain = plan.clocked() ? plan.observer_domain(name) : plan.domain.name;
      std::ranges::transform(
          observer.parity_domains, std::back_inserter(words),
          [&](const auto &sender) { return parity_source(observer, sender, domain); });
      const auto parity_fields = parity ? parity_record_fields(observer.logger.shape)
                                        : std::vector<std::pair<std::string, unsigned>>{};
      std::tie(c.clock, c.reset) = c.domains.at(domain);
      const auto probes = related_log_probes(name);
      const bool selected_edges = b.ir.values.at(c.clock.index).op == Op::ClockGate;
      Imported imported;
      c.import_component(
          admitted(lower_error_logger(observer.logger, probes, selected_edges,
                                      decouple_log_payload(observer))),
          "observe/" + name + "/", imported,
          [&](const Port &port) -> ValueId {
            if (port.endpoint.starts_with("control"))
              return logger_controls.at(scope(port.endpoint, 7) + port.signal);
            if (port.endpoint.starts_with("word")) {
              const auto &word = words.at(std::stoul(port.endpoint.substr(4)));
              return port.signal == "valid" ? word.valid : word.data[port.signal == "last" ? 1 : 0];
            }
            if (port.endpoint.starts_with("parity")) {
              const auto &word = words.at(std::stoul(port.endpoint.substr(6)));
              if (port.signal == "valid")
                return word.valid;
              const auto field = std::ranges::find(parity_fields, port.signal,
                                                   &std::pair<std::string, unsigned>::first);
              return word.data.at(static_cast<std::size_t>(field - parity_fields.begin()));
            }
            return log_event(observer, domain, port, probes);
          },
          [&](const Port &port, ValueId value) {
            if (port.endpoint.starts_with("word")) {
              c.drive(words.at(std::stoul(port.endpoint.substr(4))).ready, value);
            } else if (port.endpoint.starts_with("parity")) {
              c.drive(words.at(std::stoul(port.endpoint.substr(6))).ready, value);
            } else if (port.endpoint.starts_with("alarm")) {
              const auto suffix = port.endpoint.substr(5);
              b.output("nl_o_" + name + "_alarm" + suffix, value, "error_log:" + name,
                       "alarm" + suffix);
            } else if (const auto at = logger_fields.find(scope(port.endpoint, 5) + port.signal);
                       at != logger_fields.end()) {
              c.drive(at->second, value);
            }
          });
      if (!parity) {
        if (observer.logger.crossed) {
          for (std::size_t k = 0; k < words.size(); ++k)
            c.bind("dep/observe/" + name + "/logger.serial.word" + std::to_string(k) + ".ready",
                   words[k].ready);
        } else {
          for (std::size_t k = 0; k < observer.observed.size(); ++k)
            c.bind("dep/observe/" + name + "/target/" +
                       plan.targets[observer.observed[k].target].name + ".pending",
                   imported.bound.at("probe" + std::to_string(k) + ".pending"));
        }
      }
      std::tie(c.clock, c.reset) = kept;
    }
  }
  // Target k's sender of a crossed error logger, in the target's domain, and the crossing's output.
  Channel import_sender(const ErrorLogPlan &observer, unsigned k) {
    const auto &name = observer.logger.name;
    const auto &target = plan.targets[observer.observed[k].target];
    const auto kept = std::pair{c.clock, c.reset};
    c.select_object("target/" + target.name);
    Channel word{ValueId{}, c.wire(1), {}};
    Imported sender;
    c.import_component(
        admitted(lower_error_sender(observer.logger, k, decouple_log_payload(observer))),
        "observe/" + name + "/sender" + std::to_string(k) + "/", sender,
        [&](const Port &port) -> ValueId {
          if (port.endpoint == "word")
            return word.ready;
          return observed_events.at(name + "/" + std::to_string(k)).at(port.signal);
        },
        [&](const Port &port, ValueId value) {
          if (port.signal == "valid")
            word.valid = value;
          else
            word.data.push_back(value);
        });
    c.bind("dep/observe/" + name + "/target/" + target.name + ".ready", word.ready);
    c.bind("dep/observe/" + name + "/target/" + target.name + ".valid", word.valid);
    std::tie(c.clock, c.reset) = kept;
    return c.cross_async(serial_cut("log_bank/observe/" + name + "/" + target.name),
                         {error_record_word_bits(observer.logger), 1}, word, {});
  }

  void attach_target_tilelink_packets(unsigned o, TargetSide &t) {
    const auto &tp = plan.targets[o];
    auto profile =
        TileLinkUhOutletProfile{outlet_profile(plan, o), tp.tl_source_bits, tp.tl_size_bits,
                                tp.tl_sink_bits, tp.tl_max_transfer_bytes};
    profile.skip_empty_blocks = tp.external_protocol == Protocol::TlUl;
    profile.atomic_messages = tp.atomic == AtomicAccess::Target;
    const auto ep = import_outlet(o, t, admitted(lower_tilelink_uh_outlet(profile)), {});
    std::vector<ValueId> payload, control;
    for (const auto &[name, value] : ep.states)
      (tilelink_uh_payload(name) ? payload : control).push_back(value);
    control.insert(control.end(), {t.count, t.turn});
    if (t.miss_seen)
      control.insert(control.end(), {*t.miss_seen, *t.miss_answer, *t.miss_replied});
    for (bool read : {false, true}) {
      const auto acquire = c.and_(ep.bound.at("tl.accept"), read ? c.not_(ep.bound.at("tl.w_take"))
                                                                 : ep.bound.at("tl.w_take"));
      const auto &response = read ? t.rrsp : t.wrsp;
      auto release =
          c.and_(c.transfer(response), response.data[c.endpoint_field_index(true, "last")]);
      // An atomic transaction sends two response packets and frees its context once.
      if (const auto freed = ep.bound.find("tl.release_write"); freed != ep.bound.end())
        release = read ? c.and_(ep.bound.at("tl.release"), c.not_(freed->second)) : freed->second;
      record(t, read, acquire, release, {}, {});
    }
    c.out.storage.push_back({t.key + "/tilelink", c.clock, payload, control,
                             ep.bound.at("tl.accept"), ep.bound.at("tl.release")});
  }
  // A shared-bus target: the APB, AXI4-Lite or AHB outlet engine.
  void attach_target_bus(unsigned o, TargetSide &t) {
    const auto &target = plan.targets[o].name;
    const bool apb = apb_target(plan, target), lite = lite_target(plan, target);
    const auto profile = outlet_profile(plan, o);
    const auto &tp = plan.targets[o];
    auto lowered =
        tp.external_protocol == Protocol::Wishbone
            ? lower_wishbone_target(profile, tp.wishbone_word, tp.wishbone_retry,
                                    tp.wishbone_pipelined, tp.wishbone_burst_tags)
        : tp.external_protocol == Protocol::TlUl
            ? lower_tilelink_outlet(profile, tp.tl_source_bits, tp.tl_size_bits, tp.tl_sink_bits)
        : apb  ? lower_apb_burst_outlet(profile)
        : lite ? lower_axi_lite_outlet(profile)
               : lower_ahb_outlet(profile);
    const auto ep = import_outlet(o, t, admitted(std::move(lowered)), {});
    // The arrival count holds the packets of one direction between
    // acquisition and release: one in an APB engine, up to the configured
    // packet capacity in an AXI4-Lite engine; in an AHB engine one per
    // write context, or one per read response entry plus the packet still
    // issuing.
    if (ahb_target(plan, target)) {
      auto entries = [&](const std::string &stem, const std::string &field) {
        unsigned n = 0;
        while (ep.states.contains(stem + decimal(n) + "." + field))
          ++n;
        return n;
      };
      const auto writes = entries("w.context", "valid"), reads = entries("r.metadata", "first");
      if (!writes || !reads || std::max(writes, reads + 1) > 7)
        throw std::logic_error("The arrival count of " + target + " cannot hold its packets");
    }
    register_bus_storage(o, t, profile, ep);
  }

  // The APB engine's storage words of one direction.
  Names apb_names(const BurstOutletProfile &profile, const Imported &ep, bool read) const {
    const bool monitored = profile.exclusive_target.mode == ExclusiveAccess::Network;
    const std::string dir = read ? "r" : "w";
    Names words;
    auto &[fields, controls] = words;
    const auto form = apb_outlet_form(profile);
    // Descriptor words, the stem's optional ID and source after its listed fields.
    auto described = [&](const std::string &stem, std::initializer_list<const char *> listed) {
      std::ranges::transform(listed, std::back_inserter(fields),
                             [&](const char *field) { return stem + field; });
      add_id_source(fields, stem, plan.burst_id_bits, plan.source_bits);
    };
    // Only what a serial outlet does not find on its faces or in its response entry.
    if (read && form.single) {
      fields.insert(fields.end(), {"r.descriptor.length", "r.descriptor.burst"});
      if (!form.packet_coded)
        fields.insert(fields.end(), {"r.descriptor.cache", "r.descriptor.protection"});
    } else if (read || !form.write_in_entry)
      described(dir + ".descriptor.",
                {"address", "length", "size", "burst", "cache", "protection"});
    if (!profile.user.empty() && profile.user_bits)
      fields.push_back(dir + ".request_user");
    fields.push_back(dir + ".data");
    if (profile.byte_groups.user && read) {
      fields.insert(fields.end(), {"r.data_user", "r.tail_data_user"});
      if (profile.data_user_port_bits && profile.apb_data_bits < 32)
        fields.push_back("r.gather_user");
    } else if (profile.data_user_port_bits)
      fields.push_back("w.data_user");
    if (!form.at_once)
      fields.insert(fields.end(), {dir + ".address", dir + ".mask"});
    else if (read)
      fields.push_back("r.address");
    if (!read || !form.packet_coded)
      fields.push_back(dir + ".result");
    // The offered read response apart from the current word, and its second slot; both carry the
    // packet's descriptor fields since the next packet may be accepted while the response still
    // waits. Writes keep their two response entries likewise.
    if (read) {
      fields.push_back("r.initial_result");
      described("r.response_", {"size"});
      described("r.tail_meta_", {"size"});
      fields.insert(fields.end(), {"r.response_address", "r.response_result", "r.tail_address",
                                   "r.tail_data", "r.tail_result"});
      if (profile.apb_data_bits < 32)
        fields.push_back("r.gather");
      controls = {"r.busy",  "r.full",           "r.remaining",
                  "r.first", "r.response_first", "r.response_last"};
      if (profile.response_run_bits)
        controls.insert(controls.end(), {"r.response_run_end", "r.tail_meta_run_end"});
      if (plan.burst_tag_bits)
        controls.insert(controls.end(), {"r.response_tag", "r.tail_meta_tag"});
      if (monitored)
        controls.insert(controls.end(), {"r.response_exclusive", "r.tail_meta_exclusive"});
      if (ep.states.contains("r.error_request"))
        controls.push_back("r.error_request");
      controls.insert(controls.end(), {"r.tail_full", "r.tail_first", "r.tail_last"});
    } else {
      for (const auto *stem : {"w.response.", "w.response_tail."}) {
        if (form.write_in_entry)
          described(stem, {"address", "size"});
        else
          described(stem, {"address", "result", "size"});
        if (monitored)
          fields.insert(fields.end(), {stem + std::string("length"), stem + std::string("burst")});
      }
      controls = {"w.busy", "w.response_full", "w.last", "w.response_tail_full"};
      if (!form.at_once)
        controls.push_back("w.full");
      if (!form.single)
        controls.push_back("w.flight");
      if (plan.burst_tag_bits)
        controls.insert(controls.end(), {"w.response.tag", "w.response_tail.tag"});
      if (monitored)
        controls.insert(controls.end(), {"w.response.fail", "w.response.exclusive_okay",
                                         "w.response_tail.fail", "w.response_tail.exclusive_okay"});
    }
    if (profile.dialect == Protocol::Apb5 && profile.response_user_bits &&
        profile.response_user_port_bits) {
      if (read) {
        fields.insert(fields.end(), {"r.packet_user", "r.response_user", "r.tail_meta_user"});
        controls.push_back("r.user_seen");
      } else {
        fields.insert(fields.end(), {"w.packet_user", "w.response.user", "w.response_tail.user"});
        controls.push_back("w.user_seen");
      }
    }
    // A serial outlet without a timer keeps one response entry per direction.
    if (!profile.apb_back_to_back && !profile.timeout_cycles)
      for (auto *list : {&fields, &controls})
        std::erase_if(*list, [](const std::string &n) {
          return n.starts_with("r.tail") || n.starts_with("w.response_tail");
        });
    // The response steering tag of the packet in service.
    if (plan.burst_tag_bits && !(read ? form.single : form.write_in_entry))
      controls.push_back(dir + ".descriptor.tag");
    // The packet's exclusive flags (network monitor).
    if (monitored && read)
      controls.push_back("r.exclusive");
    else if (monitored)
      controls.insert(controls.end(), {"w.exclusive", "w.exclusive_fail"});
    return words;
  }

  // The pipelined AXI4-Lite engine's storage words of one direction: per-direction packet tables,
  // the write packets' completion tallies, one-entry response stages.
  Names lite_names(const BurstOutletProfile &profile, bool read) const {
    const bool monitored = profile.exclusive_target.mode == ExclusiveAccess::Network;
    const std::string dir = read ? "r" : "w";
    Names words;
    auto &[fields, controls] = words;
    const unsigned capacity = profile.max_outstanding;
    // The control states of a one-tag packet_context table.
    const auto table_controls = [&](const std::string &stem, unsigned n) {
      controls.push_back(stem + ".t0.count");
      if (n > 1)
        controls.push_back(stem + ".t0.head");
    };
    // A write packet keeps its length and burst for the exclusive monitor only.
    std::vector<std::string> pkt_fields{"address", "size"};
    if (read || monitored)
      pkt_fields.insert(pkt_fields.end(), {"length", "burst"});
    if (read)
      pkt_fields.insert(pkt_fields.end(), {"cache", "protection", "error"});
    if (read && !profile.user.empty() && profile.user_bits)
      pkt_fields.emplace_back("user");
    add_id_source(pkt_fields, "", plan.burst_id_bits, plan.source_bits);
    for (unsigned i = 0; i < capacity; ++i) {
      const auto prefix = dir + ".packet.t0.s" + std::to_string(i) + ".";
      std::ranges::transform(pkt_fields, std::back_inserter(fields),
                             [&](const auto &f) { return prefix + f; });
      if (plan.burst_tag_bits)
        controls.push_back(prefix + "tag");
      if (read && profile.response_run_bits)
        controls.push_back(prefix + "run_end");
      if (monitored) {
        controls.push_back(prefix + "exclusive");
        if (!read)
          controls.push_back(prefix + "fail");
      }
    }
    table_controls(dir + ".packet", capacity);
    if (!read) {
      // The tally's local answer is payload; its counts are control.
      for (unsigned i = 0; i < capacity; ++i) {
        const auto prefix = "w.tally.s" + std::to_string(i) + ".";
        fields.push_back(prefix + "code");
        controls.push_back(prefix + "reals");
        if (profile.failure_classes)
          controls.push_back(prefix + "after");
      }
      fields.push_back("w.bus_error");
      if (plan.burst_response_user_bits && profile.response_user_port_bits)
        fields.push_back("w.user");
    }
    {
      const auto prefix = dir + ".rsp0.";
      for (const auto *f : {"address", "size", "result"})
        fields.push_back(prefix + f);
      if (read)
        fields.push_back(prefix + "data");
      if (plan.burst_response_user_bits && profile.response_user_port_bits) {
        fields.push_back(prefix + "response_user");
        if (read)
          fields.push_back("r.user_head");
      }
      add_id_source(fields, prefix, plan.burst_id_bits, plan.source_bits);
      if (monitored && !read)
        fields.insert(fields.end(), {prefix + "length", prefix + "burst"});
      if (plan.burst_tag_bits)
        controls.push_back(prefix + "tag");
      if (read)
        controls.insert(controls.end(), {prefix + "first", prefix + "last"});
      if (monitored)
        controls.push_back(prefix + (read ? "exclusive_okay" : "fail"));
      if (monitored && !read)
        controls.push_back(prefix + "exclusive_okay");
    }
    controls.push_back(dir + ".rsp.full");
    if (read) {
      fields.insert(fields.end(), {"r.issue_address", "r.address"});
      controls.insert(controls.end(), {"r.packet.issue", "r.packet.unissued", "r.issuing",
                                       "r.issue_left", "r.on", "r.left", "r.first", "r.ar_done"});
      if (profile.response_run_bits)
        controls.insert(controls.end(), {"r.rsp0.run_end", "r.run_end"});
    } else {
      controls.insert(controls.end(), {"w.open", "w.retired", "w.bus_done"});
      if (monitored)
        controls.push_back("w.fail_tail");
    }
    return words;
  }

  Names bus_names(unsigned o, const BurstOutletProfile &profile, const Imported &ep) const {
    const auto &target = plan.targets[o].name;
    const bool apb = apb_target(plan, target), lite = lite_target(plan, target);
    const bool ahb = ahb_target(plan, target);
    const auto protocol = plan.targets[o].protocol;
    const bool strobeless = protocol == Protocol::Apb3 || protocol == Protocol::Apb2;
    Names bus{{"bus.address"}, {"bus.phase", "bus.write"}};
    auto &[bus_fields, bus_controls] = bus;
    if (!apb && !lite)
      bus_fields.push_back("bus.size");
    if (!ahb)
      bus_fields.push_back("bus.mask");
    if (!ahb && (!apb || profile.apb_back_to_back || profile.timeout_cycles))
      bus_fields.push_back("bus.data");
    if (!strobeless)
      bus_fields.push_back("bus.protection");
    if (lite && !profile.user.empty())
      bus_fields.push_back("bus.user");
    if (apb && !profile.user.empty())
      bus_fields.push_back("bus.request_user");
    if (apb && profile.data_user_port_bits)
      bus_fields.push_back("bus.data_user");
    if (profile.flows > 1)
      bus_fields.push_back("bus.flow");
    if (lite)
      // The pipelined engine: the write word on AW/W and its handshake
      // tracking; reads run on their own channel state above.
      bus_controls = {"bus.open", "bus.aw_done", "bus.w_done"};
    if (ahb) {
      // The pipelined address and data phases replace the phase counter.
      bus_fields.push_back("bus.hwdata");
      if (profile.ahb5) {
        if (profile.hnonsec)
          bus_fields.push_back("bus.nonsecure");
        if (profile.hmaster_bits)
          bus_fields.push_back("bus.master");
        if (profile.exclusive_target.mode == ExclusiveAccess::Target)
          bus_fields.push_back("bus.exclusive");
        if (!profile.user.empty())
          bus_fields.push_back("bus.request_user");
        if (profile.data_user_port_bits)
          bus_fields.insert(bus_fields.end(), {"bus.write_lanes", "bus.hwuser"});
      }
      bus_controls = {"bus.address_phase", "bus.data_phase",     "bus.data_write", "bus.write",
                      "bus.open",          "bus.open_write",     "bus.hburst",     "bus.htrans",
                      "bus.release",       "bus.address_packet", "bus.data_packet"};
      if (profile.hresp_width == 2)
        bus_controls.push_back("bus.abort_pending");
      if (profile.flows > 1)
        bus_controls.push_back("bus.response_select");
      bus_controls.push_back("bus.burst");
    }
    // The timer, the failed flag and the orphan read copy are bus control.
    for (const auto &[name, value] : ep.states)
      if (name.starts_with("timeout."))
        bus_controls.push_back(name);
    // The exclusive monitor's reservations observe the bus; they hold no
    // transaction.
    if (profile.exclusive_target.mode == ExclusiveAccess::Network)
      std::ranges::copy(
          ExclusiveMonitor::state_names(
              "exclusive", monitor_profile(profile.exclusive_target, plan.burst_address_bits,
                                           profile.source_bits, profile.id_bits)),
          std::back_inserter(bus_controls));
    return bus;
  }

  void register_wishbone_burst_storage(TargetSide &t, const Imported &ep) {
    for (bool read : {false, true}) {
      const std::string prefix = read ? "r." : "w.";
      std::vector<ValueId> payload;
      for (const auto &[name, value] : ep.states)
        if (name.starts_with(prefix))
          payload.push_back(value);
      const auto &face = read ? t.rrsp : t.wrsp;
      auto release = c.transfer(face);
      if (read)
        release = c.and_(release, face.data[c.endpoint_field_index(true, "last")]);
      record(t, read, ep.bound.at(read ? "r.accept" : "w.head"), release, payload, {});
    }
    std::vector<ValueId> payload, control{t.count, t.turn};
    // The timer, the failed flag and the End-of-Burst copy are bus control.
    for (const auto &[name, value] : ep.states)
      if (name.starts_with("timeout."))
        control.push_back(value);
      else if (!name.starts_with("w.") && !name.starts_with("r."))
        payload.push_back(value);
    if (t.miss_seen)
      control.insert(control.end(), {*t.miss_seen, *t.miss_answer, *t.miss_replied});
    c.bind(t.key + "/bus.acquire", ep.bound.at("bus.issue"));
    c.bind(t.key + "/bus.release", ep.bound.at("bus.complete"));
    c.out.storage.push_back({t.key + "/bus", c.clock, payload, control, ep.bound.at("bus.issue"),
                             ep.bound.at("bus.complete")});
  }

  // The shared-bus engine's packet records per direction and its bus record.
  void register_bus_storage(unsigned o, TargetSide &t, const BurstOutletProfile &profile,
                            const Imported &ep) {
    const auto &target = plan.targets[o].name;
    const bool apb = apb_target(plan, target), lite = lite_target(plan, target);
    const bool ahb = ahb_target(plan, target);
    if (plan.targets[o].wishbone_burst_tags) {
      register_wishbone_burst_storage(t, ep);
      return;
    }
    std::set<std::string> assigned;
    for (bool read : {false, true}) {
      const std::string dir = read ? "r" : "w";
      Names words;
      if (apb)
        words = apb_names(profile, ep, read);
      else if (lite)
        words = lite_names(profile, read);
      else {
        // AHB packet contexts and reserved response metadata have their
        // own lifecycle; assign every word once by its explicit role.
        static const std::set<std::string> data_names{
            "address",        "length",       "size",      "burst",     "cache",
            "protection",     "id",           "source",    "data",      "mask",
            "result",         "next_address", "next_data", "next_mask", "issue_address",
            "initial_result", "data_user",    "exokay"};
        for (const auto &[name, value] : ep.states)
          if (name.starts_with(dir + "."))
            ((data_names.contains(name.substr(name.find_last_of('.') + 1)) ||
              (profile.ahb5 && name.ends_with(".user")))
                 ? words.first
                 : words.second)
                .push_back(name);
      }
      // A denied direction holds each packet's first fragment one cycle.
      if ((apb || lite) && (read ? profile.write_only : profile.read_only))
        words.second.push_back(dir + ".denied_held");
      std::vector<ValueId> payload, control;
      consume_states(ep, words, assigned, payload, control);
      auto release = c.transfer(read ? t.rrsp : t.wrsp);
      if (read)
        release = c.and_(release, apb    ? ep.states.at("r.response_last")
                                  : lite ? t.rrsp.data[c.endpoint_field_index(true, "last")]
                                         : ep.bound.at("r.last"));
      const auto &request = read ? t.rreq : t.wreq;
      record(t, read,
             ahb ? ep.bound.at(read ? "r.accept" : "w.head")
             : lite
                 ? c.and_(c.transfer(request), request.data[c.endpoint_field_index(false, "first")])
                 : c.and_(c.transfer(request), c.not_(ep.states.at(dir + ".busy"))),
             release, payload, control);
    }
    std::vector<ValueId> payload, control;
    auto bus = bus_names(o, profile, ep);
    wishbone_words(ep, bus);
    consume_states(ep, bus, assigned, payload, control);
    control.insert(control.end(), {t.count, t.turn});
    if (t.flow)
      control.push_back(*t.flow);
    if (t.miss_seen)
      control.insert(control.end(), {*t.miss_seen, *t.miss_answer, *t.miss_replied});
    const auto issue =
        ep.bound.at(plan.targets[o].wishbone_packet_outlet() ? "wb.issue" : "bus.issue");
    const auto complete =
        ep.bound.at(plan.targets[o].wishbone_packet_outlet() ? "wb.complete" : "bus.complete");
    c.bind(t.key + "/bus.acquire", issue);
    c.bind(t.key + "/bus.release", complete);
    c.out.storage.push_back({t.key + "/bus", c.clock, payload, control, issue, complete});
    register_tilelink_storage(ep, t.key, assigned);
    for (const auto &[name, value] : ep.states)
      if (!assigned.contains(name))
        throw std::logic_error("Unowned dedicated outlet state " + name + " at " + t.key);
  }

  // An AXI4 target: the burst outlet and its packet records.
  void attach_target_axi4(unsigned o, TargetSide &t) {
    const auto profile = axi4_outlet_profile(plan, o);
    const auto outlet = admitted(lower_axi4_outlet(profile));
    std::map<std::string, unsigned> target_ports;
    remove_one_way_ports(outlet, target_ports, profile.read_only, profile.write_only);
    const auto ep = import_outlet(o, t, outlet, target_ports);
    // Mark outlets whose steering offers requests in only one direction per cycle.
    if (profile.one_head)
      c.bind(t.key + "/pool_one_head", ep.bound.at("pool.read_ok"));
    if (refinement) {
      if (const auto r_cnt = ep.states.find("r.count"); r_cnt != ep.states.end())
        c.bind("refinement/context", r_cnt->second);
      else if (const auto r_pool = ep.states.find("pool.read_count"); r_pool != ep.states.end())
        c.bind("refinement/context", r_pool->second);
      else if (const auto pool = ep.states.find("pool.count"); pool != ep.states.end())
        c.bind("refinement/context", pool->second);
      if (const auto write = ep.states.find("w.busy"); write != ep.states.end())
        c.bind("refinement/write_context", write->second);
    }
    if (const auto seen = observed_reads.find(o); seen != observed_reads.end()) {
      c.drive(seen->second.first, ep.axi.at("rvalid"));
      c.drive(seen->second.second, ep.axi.at("rready"));
    }
    if (t.admit_ok) {
      c.drive((*t.admit_ok)[0], ep.bound.at("pool.write_ok"));
      c.drive((*t.admit_ok)[1], ep.bound.at("pool.read_ok"));
    }
    if (t.empty)
      c.drive(*t.empty, ep.bound.at("pool.empty"));
    if (t.write_held)
      c.drive(*t.write_held, c.or_(ep.states.at("w.head_pending"), ep.states.at("w.head_beat_in")));
    // The timer state of each direction (frozen address channel, held valids, count), the failed
    // flag (write side unless read-only) and the network monitor's reservations, which observe the
    // write channel, hold no transaction.
    std::set<std::string> assigned;
    for (bool read : {false, true}) {
      const std::string dir = read ? "r" : "w";
      Names words;
      for (const auto &[name, q] : ep.states) {
        (void)q;
        if (name.starts_with("timeout.") || name.starts_with("exclusive.")) {
          if ((name.starts_with("timeout.ar") || (name == "timeout.failed" && profile.read_only)) ==
              read)
            words.second.push_back(name);
        } else if (name.starts_with(dir + ".") || (!read && name.starts_with("pool."))) {
          // The shared in-flight pool states ride with the write engine.
          (axi4_outlet_control(name) ? words.second : words.first).push_back(name);
        }
      }
      std::vector<ValueId> payload, control;
      consume_states(ep, words, assigned, payload, control);
      // The read queue takes every accepted request; the write issue
      // stage every packet head (w.head).
      record(t, read, read ? c.transfer(t.rreq) : ep.bound.at("w.head"),
             read ? c.and_(c.transfer(t.rrsp), ep.states.contains("r.response_last")
                                                   ? ep.states.at("r.response_last")
                                                   : ep.bound.at("r.response_last"))
                  : c.transfer(t.wrsp),
             payload, control);
    }
    if (assigned.size() != ep.states.size())
      throw std::logic_error("Unowned AXI outlet state word at " + t.key);
  }

  // The response transport's exits split by direction into each source's response faces.
  void return_responses(const Channels &returns, const Channels &read_returns = {}) {
    for (unsigned si = 0; si < plan.sources.size(); ++si) {
      const auto &source = plan.sources[si].name;
      const Builder::Step step(b, "source/" + source);
      const auto &side = sides[si];
      const auto word = word_at(source);
      // The source slot names the direction (2i + 1 reads): the head packet's
      // side alone decides readiness, so an R the source does not take holds a B. With separate
      // read and write paths each direction arrives on its own.
      const auto &arriving = returns.at(source);
      c.consume(c.region("source/" + source), "source/" + source, arriving.valid);
      const auto read = read_returns.find(source);
      const bool split = read != read_returns.end();
      if (split)
        c.consume(c.region("source/" + source), "source/" + source, read->second.valid);
      const auto faces =
          split
              ? std::array{c.one_side(arriving, 0, c.bit(1), 0, true, word),
                           c.one_side(read->second, 1, c.bit(1), 0, true, word)}
              : c.steer(arriving,
                        c.eq(arriving.data[c.burst_field_index(true, word, "source")], 2 * si + 1),
                        {c.bit(1), c.bit(1)}, 0, true, word);
      c.deframe_burst_into(true, faces[0], side.wrsp_ep, word);
      c.deframe_burst_into(true, faces[1], side.rrsp_ep, word);
      // Formal-observation anchors (emitted into the map): the response packet as it reaches
      // this source's engines.
      for (const auto *dir : {"write", "read"}) {
        const auto &ep = *dir == 'w' ? side.wrsp_ep : side.rrsp_ep;
        const auto at = "source/" + source + "/" + dir;
        c.bind(at + ".return_valid", ep.valid);
        c.bind(at + ".return_result", ep.data[c.endpoint_field_index(true, "result")]);
        c.bind(at + ".return_error", ep.data[c.endpoint_field_index(true, "error")]);
      }
      c.bind("dep/source/" + source + "/return.write.ready", arriving.ready);
      c.bind("dep/source/" + source + "/return.write.valid", arriving.valid);
      if (split) {
        c.bind("dep/source/" + source + "/return.read.ready", read->second.ready);
        c.bind("dep/source/" + source + "/return.read.valid", read->second.valid);
      }
      c.bind("dep/source/" + source + "/return.wrsp.valid", side.wrsp_ep.valid);
      c.bind("dep/source/" + source + "/return.rrsp.valid", side.rrsp_ep.valid);
      // A response packet tail at the source answers its burst's unit of the pool.
      if (side.pool && split)
        c.pool_answers_split("source/" + source, *side.pool, {arriving, read->second}, word);
      else if (side.pool)
        c.pool_answers("source/" + source + "/request", *side.pool, arriving, word);
    }
  }
};
} // namespace

Result<ExchangeHardware> lower_axi4_exchange_composition(const NetworkPlan &plan,
                                                         RegisterReset register_reset,
                                                         bool refinement) {
  try {
    return Lowering(plan, register_reset, refinement).run();
  } catch (const std::logic_error &e) {
    return Result<ExchangeHardware>::failure(
        error("NCL_EXCHANGE_COMPOSE", "exchange.hardware", e.what()));
  }
}

} // namespace nocloom::detail
