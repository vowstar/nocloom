#include "cone_walk.hpp"
#include "diagnostic.hpp"
#include "exchange_composition.hpp"
#include "ir_cone.hpp"
#include "network_plan_profiles.hpp"
#include <algorithm>
#include <array>
#include <set>
#include <vector>

namespace nocloom::detail {
namespace {
// Arbitrary-width bit vector and cone evaluator for anchors and pipe payloads wider than 64 bits.
struct WideBits {
  unsigned width = 0;
  std::vector<std::uint64_t> words;
  static std::uint64_t top_mask(unsigned bits) {
    const unsigned rem = bits % 64;
    return rem == 0 ? ~std::uint64_t{0} : (std::uint64_t{1} << rem) - 1;
  }
  static WideBits from_u64(unsigned bits, std::uint64_t value) {
    WideBits out{bits, std::vector<std::uint64_t>((bits + 63) / 64, 0)};
    if (!out.words.empty()) {
      out.words[0] = value;
      out.trim();
    }
    return out;
  }
  static WideBits filled(unsigned bits, std::uint64_t pattern) {
    WideBits out{bits, std::vector<std::uint64_t>((bits + 63) / 64, pattern)};
    out.trim();
    return out;
  }
  void trim() {
    if (!words.empty())
      words.back() &= top_mask(width);
  }
  bool bit(unsigned idx) const {
    return idx < width && ((words[idx / 64] >> (idx % 64)) & 1ULL) != 0;
  }
  void set_bit(unsigned idx) {
    if (idx < width)
      words[idx / 64] |= std::uint64_t{1} << (idx % 64);
  }
  bool nonzero() const {
    return std::ranges::any_of(words, [](std::uint64_t w) { return w != 0; });
  }
  std::uint64_t low64() const { return words.empty() ? 0ULL : words[0]; }
  bool operator==(const WideBits &) const = default;
};

class WideConeEvaluator {
public:
  using Words = std::map<std::size_t, WideBits>;
  explicit WideConeEvaluator(const HardwareIR &hardware)
      : ir(hardware), stamp(hardware.values.size()), cache(stamp.size()) {}
  std::optional<WideBits> operator()(std::size_t root, const Words &state_words,
                                     const Words &input_words = {}, const Words &pinned = {}) {
    ++call;
    states = &state_words;
    inputs = &input_words;
    for (const auto &[index, value] : pinned)
      if (index < stamp.size())
        remember(index, value);
    if (const auto it = pinned.find(root); it != pinned.end())
      return it->second;
    return at(root);
  }

private:
  const HardwareIR &ir;
  std::vector<std::uint64_t> stamp;
  std::vector<std::optional<WideBits>> cache;
  std::uint64_t call = 0;
  const Words *states = nullptr, *inputs = nullptr;

  std::optional<WideBits> remember(std::size_t index, std::optional<WideBits> value) {
    stamp[index] = call;
    return cache[index] = std::move(value);
  }
  static WideBits leaf(const Words &words, std::size_t index, unsigned width) {
    if (const auto it = words.find(index); it != words.end()) {
      auto out = it->second;
      out.width = width;
      out.words.resize((width + 63) / 64, 0);
      out.trim();
      return out;
    }
    return WideBits::from_u64(width, 0);
  }
  std::optional<WideBits> at(std::size_t index) {
    if (stamp.at(index) == call)
      return cache[index];
    const auto &v = ir.values[index];
    auto operand = [&](unsigned k) { return at(v.operands[k].index); };
    std::optional<WideBits> result;
    switch (v.op) {
    case Op::Input:
      result = leaf(*inputs, v.input_port.index, v.width);
      break;
    case Op::Constant:
      result = WideBits::from_u64(v.width, v.literal);
      break;
    case Op::State:
      result = leaf(*states, v.state.index, v.width);
      break;
    case Op::ZeroExtend:
    case Op::Keep:
      if (auto a = operand(0)) {
        a->width = v.width;
        a->words.resize((v.width + 63) / 64, 0);
        a->trim();
        result = std::move(a);
      }
      break;
    case Op::BitNot:
      if (auto a = operand(0)) {
        std::ranges::transform(a->words, a->words.begin(),
                               [](std::uint64_t word) { return ~word; });
        a->width = v.width;
        a->trim();
        result = std::move(a);
      }
      break;
    case Op::Select:
      if (const auto c = operand(0))
        result = c->nonzero() ? operand(1) : operand(2);
      break;
    case Op::BitAnd:
    case Op::BitOr:
    case Op::BitXor:
      if (auto a = operand(0), b = operand(1); a && b) {
        WideBits out = WideBits::from_u64(v.width, 0);
        for (std::size_t i = 0; i < out.words.size(); ++i) {
          const auto wa = i < a->words.size() ? a->words[i] : 0ULL;
          const auto wb = i < b->words.size() ? b->words[i] : 0ULL;
          out.words[i] = v.op == Op::BitAnd ? (wa & wb) : v.op == Op::BitOr ? (wa | wb) : (wa ^ wb);
        }
        out.trim();
        result = std::move(out);
      }
      break;
    case Op::Equal:
      if (const auto a = operand(0), b = operand(1); a && b)
        result = WideBits::from_u64(v.width, *a == *b ? 1ULL : 0ULL);
      break;
    case Op::UnsignedLess:
      if (const auto a = operand(0), b = operand(1); a && b) {
        const auto n = std::max(a->words.size(), b->words.size());
        bool less = false;
        for (std::size_t i = n; i-- > 0;) {
          const auto wa = i < a->words.size() ? a->words[i] : 0ULL;
          const auto wb = i < b->words.size() ? b->words[i] : 0ULL;
          if (wa != wb) {
            less = wa < wb;
            break;
          }
        }
        result = WideBits::from_u64(v.width, less ? 1ULL : 0ULL);
      }
      break;
    case Op::Subtract:
      if (const auto a = operand(0), b = operand(1); a && b) {
        WideBits out = WideBits::from_u64(v.width, 0);
        std::uint64_t borrow = 0;
        for (std::size_t i = 0; i < out.words.size(); ++i) {
          const auto wa = i < a->words.size() ? a->words[i] : 0ULL;
          const auto wb = i < b->words.size() ? b->words[i] : 0ULL;
          const auto d1 = wa - wb;
          const auto b1 = wa < wb ? 1ULL : 0ULL;
          const auto d2 = d1 - borrow;
          const auto b2 = d1 < borrow ? 1ULL : 0ULL;
          out.words[i] = d2;
          borrow = b1 | b2;
        }
        out.trim();
        result = std::move(out);
      }
      break;
    case Op::Slice:
      if (const auto a = operand(0), off = operand(1); a && off) {
        WideBits out = WideBits::from_u64(v.width, 0);
        const auto base = off->low64();
        if (base < a->width)
          for (unsigned bit = 0; bit < v.width && base + bit < a->width; ++bit)
            if (a->bit(static_cast<unsigned>(base + bit)))
              out.set_bit(bit);
        result = std::move(out);
      }
      break;
    case Op::Concat:
      if (const auto hi = operand(0), lo = operand(1); hi && lo) {
        WideBits out = WideBits::from_u64(v.width, 0);
        for (unsigned bit = 0; bit < lo->width; ++bit)
          if (lo->bit(bit))
            out.set_bit(bit);
        for (unsigned bit = 0; bit < hi->width; ++bit)
          if (hi->bit(bit))
            out.set_bit(lo->width + bit);
        result = std::move(out);
      }
      break;
    case Op::ClockGate:
      break;
    }
    if (result)
      result->trim();
    return remember(index, std::move(result));
  }
};

// Binding suffix of a switch arbiter's state word: the grant owner and held
// flag, a round robin or rotating cursor (".pointer" in imported switches),
// or a FIFO order bit ".order<i>_<j>".
bool arbiter_state_binding(std::string_view suffix) {
  // A cascade group arbiter ".group<g>" belongs to its output.
  if (const auto dot = suffix.find('.', 1); suffix.starts_with(".group") && dot != suffix.npos)
    suffix.remove_prefix(dot);
  if (suffix == ".cursor" || suffix == ".owner" || suffix == ".held" || suffix == ".pointer")
    return true;
  const auto digits = [](std::string_view text) {
    return !text.empty() && text.find_first_not_of("0123456789") == std::string_view::npos;
  };
  constexpr std::string_view level_next = ".level_next";
  if (suffix.starts_with(level_next))
    return digits(suffix.substr(level_next.size()));
  if (!suffix.starts_with(".order"))
    return false;
  suffix.remove_prefix(6);
  const auto split = suffix.find('_');
  return split != std::string_view::npos && digits(suffix.substr(0, split)) &&
         digits(suffix.substr(split + 1));
}
Diagnostic binding_error(std::string message) {
  return error("NCL_EXCHANGE_BINDING", "exchange.hardware", std::move(message));
}
// The target of each destination index of a source: a routing window in target order
// (initiator_profile), then local completion (target index targets.size()).
std::vector<unsigned> route_owners(const NetworkPlan &plan) {
  std::vector<unsigned> owner;
  for (unsigned i = 0; i < plan.targets.size(); ++i)
    owner.insert(owner.end(), plan.targets[i].routes().size(), i);
  for (const auto &s : plan.stripes)
    std::ranges::transform(s.members, std::back_inserter(owner),
                           [](const StripeMemberPlan &m) { return m.target; });
  owner.push_back(static_cast<unsigned>(plan.targets.size()));
  return owner;
}
// The target of a decoded destination index, by the owner of each index.
std::optional<unsigned> owning(const std::vector<unsigned> &owner,
                               std::optional<std::uint64_t> index) {
  return index && *index < owner.size() ? std::optional{owner[*index]} : std::nullopt;
}
// The network's decision for one address of a source's flow, from the target index its entry
// decodes (message.hpp point 16) and the switches' own logic on that index.
std::optional<unsigned> decision(const ExchangeHardware &h, ConeEvaluator &evaluate,
                                 const SwitchGraphPlan &g, const std::string &source,
                                 std::uint64_t address, unsigned flow, bool read,
                                 std::uint64_t mmu_valid = 0) {
  const auto entry = std::ranges::find(g.graph.entries, source, &SwitchAttachment::endpoint);
  if (entry == g.graph.entries.end())
    return std::nullopt;
  std::uint64_t route = 0;
  if (h.plan.target_bits) {
    // The write face's decode, the read face's on the read paths.
    const auto at = "source/" + source + (read ? "/read.route_" : "/write.route_");
    const auto t = h.bindings.find(at + "target"), a = h.bindings.find(at + "address");
    if (t == h.bindings.end() || a == h.bindings.end())
      return std::nullopt;
    ConeEvaluator::Words pinned{{a->second.index, address}};
    if (const auto mv = h.bindings.find(at + "mmu_valid"); mv != h.bindings.end())
      pinned[mv->second.index] = mmu_valid;
    const auto index = evaluate(t->second.index, {}, {}, pinned);
    if (!index)
      return std::nullopt;
    route = *index;
  }
  std::string node = entry->node, key = "endpoint/" + source;
  for (std::size_t hop = 0; hop <= g.graph.nodes.size(); ++hop) {
    const SwitchOutputPlan *chosen = nullptr;
    unsigned selected = 0;
    for (const auto &o : g.outputs) {
      if (o.node != node || std::ranges::find(o.inputs, key) == o.inputs.end())
        continue;
      const auto at = path_lane("decode/graph/" + g.scope() + node + ">" +
                                    (o.endpoint ? "endpoint/" : "node/") + o.output,
                                read && g.graph.separate_nodes.contains(node));
      const auto s = h.bindings.find(at + ".select/" + key),
                 r = h.bindings.find(at + ".route/" + key),
                 from = h.bindings.find(at + ".source/" + key),
                 path = h.bindings.find(at + ".path/" + key);
      if (s == h.bindings.end() || r == h.bindings.end())
        return std::nullopt;
      // A switch input whose routes toward one target split also compares the source write flow
      // and, with a route path, the route class.
      ConeEvaluator::Words pinned{{r->second.index, route}};
      if (from != h.bindings.end())
        pinned[from->second.index] =
            2 * static_cast<std::uint64_t>(
                    std::ranges::find(h.plan.sources, source, &SourcePlan::name) -
                    h.plan.sources.begin()) +
            read;
      if (path != h.bindings.end())
        pinned[path->second.index] = flow;
      const auto hit = evaluate(s->second.index, {}, {}, pinned);
      if (!hit)
        return std::nullopt;
      if (*hit) {
        chosen = &o;
        ++selected;
      }
    }
    if (selected != 1)
      return std::nullopt;
    if (chosen->endpoint)
      return h.plan.target_index(chosen->output);
    key = "node/" + node;
    node = chosen->output;
  }
  return std::nullopt;
}
// The target the request switches select for an address, alike for both directions and every
// flow of a mask (all of a source's flows outside a window: a miss takes one route); none when
// they differ.
struct Decisions {
  const ExchangeHardware &h;
  ConeEvaluator &select;
  const SourcePlan &sp;
  std::map<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>, std::optional<unsigned>>
      decided = {};
  std::optional<unsigned> operator()(std::uint64_t address, std::uint64_t flows,
                                     std::uint64_t mmu_valid = 0) {
    const auto [it, fresh] = decided.try_emplace({address, flows, mmu_valid});
    if (!fresh)
      return it->second;
    std::optional<std::optional<unsigned>> out;
    // Separate read and write paths decide alike on both request graphs.
    for (const auto *g : h.plan.exchange.graphs())
      for (unsigned flow = 0;
           !g->graph.response && flow < std::max<std::size_t>(1, sp.flows.size()); ++flow)
        if (flows >> flow & 1) {
          const auto here = decision(h, select, *g, sp.name, address, flow,
                                     g->graph.carried == Carried::Reads, mmu_valid);
          out = !out || *out == here ? here : std::nullopt;
          if (h.plan.exchange.mixed &&
              decision(h, select, *g, sp.name, address, flow, true, mmu_valid) != here)
            out = std::nullopt;
        }
    return it->second = out.value_or(std::nullopt);
  }
};
// The windows a source reaches, each with its flows that reach it.
std::vector<std::pair<AddressWindow, std::uint64_t>> reached_windows(const NetworkPlan &plan,
                                                                     const SourcePlan &sp) {
  std::vector<std::pair<AddressWindow, std::uint64_t>> out;
  for (const auto &r : plan.exchange.request.routes)
    if (r.entry == sp.name && admits_target(sp, plan.target(r.exit))) {
      const auto flows = reaching_flows(plan, sp.name, r.exit, r.target_path.value_or(0));
      std::ranges::transform(plan.target(r.exit).routes(r.target_path), std::back_inserter(out),
                             [&](const AddressWindow &w) { return std::pair{w, flows}; });
    }
  for (const auto &s : plan.stripes)
    if (const auto flows = stripe_reaches(plan, sp.name, s))
      out.emplace_back(s.window, flows);
  return out;
}
// Where a source's misses go: the default target when the switches take its miss window (and,
// when an error log observes miss addresses, its kept-bits steering bounds) on the miss route,
// the local destination (targets) without one.
std::optional<unsigned> miss_destination(const NetworkPlan &plan, const SourcePlan &sp,
                                         Decisions &network) {
  const auto at = miss_route(plan, sp.name);
  if (!at)
    return static_cast<unsigned>(plan.targets.size());
  const auto path = std::uint64_t{1} << at->source_path;
  if (network(at->window.base, path) != at->target)
    return std::nullopt;
  if (plan.observes_miss_address) {
    const auto mask =
        sp.address_bits >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << sp.address_bits) - 1;
    const auto lo = at->kept_base & ~at->kept_bits;
    const auto hi = lo | (at->kept_bits & mask);
    if (network(lo, path) != at->target || network(hi, path) != at->target)
      return std::nullopt;
  }
  return at->target;
}
// Entry route-target self-check when no queued source exists and switch selection probes are
// not bound: evaluate source/<name>/{write,read}.route_target directly on the lowered IR.
bool miss_route_target_ok(const ExchangeHardware &h, ConeEvaluator &select, const SourcePlan &sp) {
  const auto &plan = h.plan;
  const auto at = miss_route(plan, sp.name);
  if (!at)
    return true;
  if (!plan.target_bits)
    return at->target == 0 && at->target_path == 0;
  const std::uint64_t expected = plan.flow_group(at->target, at->target_path);
  const auto check_addr = [&](std::uint64_t address) {
    for (const bool read : {false, true}) {
      if ((read && sp.write_only) || (!read && sp.read_only))
        continue;
      const auto prefix = "source/" + sp.name + (read ? "/read.route_" : "/write.route_");
      const auto t = h.bindings.find(prefix + "target"), a = h.bindings.find(prefix + "address");
      if (t == h.bindings.end() || a == h.bindings.end())
        return false;
      ConeEvaluator::Words pinned{{a->second.index, address}};
      if (const auto mv = h.bindings.find(prefix + "mmu_valid"); mv != h.bindings.end())
        pinned[mv->second.index] = 0;
      if (select(t->second.index, {}, {}, pinned) != expected)
        return false;
    }
    return true;
  };
  if (!check_addr(at->window.base))
    return false;
  if (plan.observes_miss_address) {
    const auto mask =
        sp.address_bits >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << sp.address_bits) - 1;
    const auto lo = at->kept_base & ~at->kept_bits;
    const auto hi = lo | (at->kept_bits & mask);
    if (!check_addr(lo) || !check_addr(hi))
      return false;
  }
  return true;
}
} // namespace

// Self-check over the composed hardware of every tracked source: for each
// probe start address, the source's destination decode (evaluated on its
// descriptor registers) equals the target the request switches select when
// their own selection logic is evaluated with that address on their route
// operand. Admission failures (exclusive, a 4 KiB crossing, an illegal
// WRAP, an illegal AxDOMAIN and AxSNOOP pair) decode to the local
// destination and never reach a switch.
Status verify_network_decode(const ExchangeHardware &h) {
  const auto &plan = h.plan;
  auto fail = [](std::string message) {
    return Status::failure(
        error("NCL_EXCHANGE_DESTINATION_DECODE", "exchange.sources", std::move(message)));
  };
  const auto owner = route_owners(plan);
  ConeEvaluator evaluate(h.ir), select(h.ir);
  WideConeEvaluator wide_eval(h.ir);
  WideConeEvaluator::Words domain_reset_pins;
  for (const auto &[key, vid] : h.bindings)
    if (key.starts_with("domain/") && (key.ends_with(".reset") || key.ends_with(".reset_port")))
      domain_reset_pins[vid.index] = WideBits::from_u64(h.ir.values.at(vid.index).width, 1);
  const std::uint64_t local_destination = owner.size() - 1;
  const std::uint64_t limit = std::uint64_t{1} << plan.burst_address_bits;
  std::set<std::uint64_t> probes{0, limit - 1};
  for (const auto &entry : plan.decode) {
    const auto &w = entry.route;
    probes.insert(w.base);
    probes.insert(w.base + w.size - 1);
    if (w.base)
      probes.insert(w.base - 1);
    if (w.base + w.size < limit)
      probes.insert(w.base + w.size);
  }
  for (const auto &s : plan.stripes) {
    const auto &w = s.window;
    probes.insert(w.base);
    probes.insert(w.base + w.size - 1);
    if (w.base)
      probes.insert(w.base - 1);
    if (w.base + w.size < limit)
      probes.insert(w.base + w.size);
    const auto n = static_cast<unsigned>(s.members.size());
    const auto stride = s.stripe_bytes * n;
    std::set<unsigned> sample{0U, n / 2, n - 1};
    for (unsigned m = 0; m < std::min(n, 8U); ++m)
      sample.insert(m);
    for (const auto m : sample) {
      const auto start = w.base + std::uint64_t{m} * s.stripe_bytes;
      probes.insert(start);
      probes.insert(start + s.stripe_bytes - 1);
      if (w.size >= 2 * stride)
        probes.insert(start + stride);
    }
  }
  auto bound = [&](const std::string &key) -> std::optional<std::size_t> {
    const auto it = h.bindings.find(key);
    return it == h.bindings.end() ? std::nullopt : std::optional{it->second.index};
  };
  auto state_of = [&](const std::string &key) -> std::optional<std::size_t> {
    const auto v = bound(key);
    if (!v || h.ir.values.at(*v).op != Op::State)
      return std::nullopt;
    return h.ir.values.at(*v).state.index;
  };
  const bool any_queued =
      std::ranges::any_of(plan.sources, [](const SourcePlan &s) { return s.outstanding > 1; });
  for (const auto &sp : plan.sources) {
    const auto &source = sp.name;
    if (sp.outstanding < 2) {
      const bool trans_always = sp.translation_target && !axi5_request_ports(sp.axi5).mmu_valid;
      const bool one_dir_split = plan.exchange.read_request && (sp.read_only || sp.write_only);
      if (!trans_always && !one_dir_split && miss_route(plan, source).has_value()) {
        if (any_queued) {
          Decisions network{h, select, sp};
          if (!miss_destination(plan, sp, network))
            return fail("Source " + source +
                        ": the miss route window differs from the switches' selection");
        } else if (!miss_route_target_ok(h, select, sp)) {
          return fail("Source " + source +
                      ": the miss route window differs from the switches' selection");
        }
      }
      continue;
    }
    Decisions network{h, select, sp};
    const auto reached = reached_windows(plan, sp);
    // Flows differ in what they reach: the decode takes the flow of a pinned AxID.
    const bool by_flow =
        std::ranges::any_of(reached, [&](const auto &x) { return x.second != all_flows(sp); });
    std::optional<std::optional<unsigned>> missed;
    // A one-direction or AXI4-Lite (no AxLOCK) source issues no exclusive access.
    const auto windows = sp.read_only || sp.write_only || sp.protocol == Protocol::Axi4Lite
                             ? std::vector<ExclusiveWindow>{}
                             : exclusive_windows(plan, source);
    for (const bool write : {true, false}) {
      const std::string p = write ? "wr" : "rr";
      const auto base = "source/" + source + "/";
      const auto dest = bound(base + p + ".dest");
      const auto addr = bound(base + p + ".desc.addr"), burst = bound(base + p + ".desc.burst");
      const auto len = bound(base + p + ".desc.len"), lock = bound(base + p + ".desc.lock");
      const auto size = bound(base + p + ".desc.size"), engine = state_of(base + p + ".state");
      const auto id = bound(base + p + ".desc.id");
      // A source with AxDOMAIN or AxSNOOP ports holds whether the pair was admitted.
      const auto coherent = bound(base + p + ".desc.coherent");
      const auto user_state = bound(base + p + ".desc.user");
      if (!dest || !addr || !burst || !len || !lock || !size || !engine || (by_flow && !id))
        return fail("Source " + source + ": missing the " + p + " destination decode anchors");
      // When a held source leaves descriptor fields in its port pipe (or directly on its held AXI
      // port), prove through real handshake transitions that every non-state anchor (of any width)
      // is stall-stable across cycles and feeds the destination decoder consistently without
      // pinning.
      const std::string want_ep = "initiator:" + source;
      const std::string want_ch = write ? "aw" : "ar";
      const std::string pipe_name = base + "pipe/" + want_ch;
      const auto pipe_it = std::ranges::find(h.storage, pipe_name, &CrossStorageBinding::resource);
      std::map<std::string, std::size_t> axi_ports;
      for (std::size_t pidx = 0; pidx < h.ir.ports.size(); ++pidx) {
        const auto &port = h.ir.ports[pidx];
        if (port.endpoint == want_ep && port.signal.starts_with(want_ch))
          axi_ports[port.signal] = pidx;
      }
      bool check_real_decode = false;
      std::set<std::size_t> pipe_states;
      WideConeEvaluator::Words pipe_reset_pins = domain_reset_pins;
      ValueId pipe_ready_out{};
      auto state_width = [&](std::size_t sidx) {
        return h.ir.values.at(h.ir.states.at(sidx).output.index).width;
      };
      auto is_held_anchor = [&](std::size_t idx) {
        const auto &v = h.ir.values.at(idx);
        return v.op != Op::State || pipe_states.contains(v.state.index);
      };
      auto build_pattern_inputs = [&](std::uint64_t pattern, std::uint64_t valid_bit,
                                      std::uint64_t bypass_bit) {
        WideConeEvaluator::Words ins;
        for (std::size_t pidx = 0; pidx < h.ir.ports.size(); ++pidx) {
          const auto &port = h.ir.ports[pidx];
          if (port.signal == "reset_n" || port.endpoint.starts_with("reset:"))
            ins[pidx] = WideBits::from_u64(port.width, 1);
          else if (port.endpoint.starts_with("bypass:"))
            ins[pidx] = WideBits::from_u64(port.width, bypass_bit);
          else if (port.endpoint == want_ep && port.signal == want_ch + "valid")
            ins[pidx] = WideBits::from_u64(port.width, valid_bit);
          else
            ins[pidx] = WideBits::filled(port.width, pattern);
        }
        return ins;
      };
      const auto user_matches = [&](const WideBits &anchor,
                                    const WideConeEvaluator::Words &sample) {
        // User flags occupy the low bits. Protocol extensions may carry other metadata above them.
        if (anchor.width < sp.user_flags.size())
          return false;
        const auto bit = [&](const char *suffix, unsigned index) {
          const auto port = axi_ports.find(want_ch + suffix);
          return port != axi_ports.end() && sample.at(port->second).bit(index);
        };
        const bool has_prot = axi_ports.contains(want_ch + "prot");
        const std::array flags{false,
                               true,
                               bit("cache", 0),
                               bit("cache", 1),
                               bit("cache", write ? 3 : 2),
                               bit("cache", 2) || bit("cache", 3),
                               has_prot ? bit("prot", 0) : bit("priv", 0),
                               has_prot ? bit("prot", 1) : bit("pas", 0),
                               has_prot ? bit("prot", 2) : bit("inst", 0)};
        for (unsigned i = 0; i < sp.user_flags.size(); ++i) {
          const auto &mapping = sp.user_flags[i];
          const bool value = mapping.source == AttributeSource::User
                                 ? bit("user", mapping.index)
                                 : flags.at(static_cast<unsigned>(mapping.source));
          if (anchor.bit(i) != (value != mapping.invert))
            return false;
        }
        return true;
      };
      auto step_pipe =
          [&](const WideConeEvaluator::Words &cur, const WideConeEvaluator::Words &ins,
              std::uint64_t downstream_ready) -> std::optional<WideConeEvaluator::Words> {
        auto pins = pipe_reset_pins;
        pins[pipe_ready_out.index] = WideBits::from_u64(1, downstream_ready);
        WideConeEvaluator::Words next;
        for (const auto sidx : pipe_states) {
          const auto v = wide_eval(h.ir.states.at(sidx).next.index, cur, ins, pins);
          if (!v)
            return std::nullopt;
          next[sidx] = *v;
        }
        return next;
      };
      if (!(write ? sp.read_only : sp.write_only)) {
        std::vector<std::size_t> anchors{*addr, *burst, *len, *lock, *size};
        if (coherent)
          anchors.push_back(*coherent);
        if (by_flow)
          anchors.push_back(*id);
        if (user_state)
          anchors.push_back(*user_state);
        WideConeEvaluator::Words empty_pipe;
        if (pipe_it != h.storage.end()) {
          for (const auto q : pipe_it->control) {
            const auto &v = h.ir.values.at(q.index);
            pipe_states.insert(v.state.index);
            empty_pipe[v.state.index] = WideBits::from_u64(v.width, 0);
            if (const auto &r = h.ir.states.at(v.state.index).reset)
              pipe_reset_pins[r->signal.index] =
                  WideBits::from_u64(h.ir.values.at(r->signal.index).width, 1);
          }
          for (const auto q : pipe_it->payload) {
            const auto &v = h.ir.values.at(q.index);
            pipe_states.insert(v.state.index);
            empty_pipe[v.state.index] = WideBits::from_u64(v.width, 0);
            if (const auto &r = h.ir.states.at(v.state.index).reset)
              pipe_reset_pins[r->signal.index] =
                  WideBits::from_u64(h.ir.values.at(r->signal.index).width, 1);
          }
        }
        const bool any_held = std::ranges::any_of(anchors, is_held_anchor);
        if (any_held) {
          check_real_decode = true;
          if (pipe_it != h.storage.end()) {
            ValueId pipe_valid_out{};
            const auto ov = bound(pipe_name + ".output.valid");
            const auto ordy = bound(pipe_name + ".output.ready");
            if (ov && ordy) {
              pipe_valid_out = ValueId{*ov};
              pipe_ready_out = ValueId{*ordy};
            } else {
              const auto &rel_val = h.ir.values.at(pipe_it->release.index);
              if (rel_val.op != Op::BitAnd)
                return fail("Source " + source + ": " + pipe_name +
                            " release binding is not a valid/ready handshake");
              pipe_valid_out = rel_val.operands[0];
              pipe_ready_out = rel_val.operands[1];
            }
            bool has_bypass = false;
            for (const auto idx : anchors) {
              if (!is_held_anchor(idx))
                continue;
              bool foreign_state = false;
              bool foreign_input_on_bypass = false;
              walk_cone(
                  h.ir, ValueId{idx},
                  [&](ValueId v) {
                    if (!pipe_states.contains(h.ir.values.at(v.index).state.index))
                      foreign_state = true;
                  },
                  [&](ValueId v) {
                    const auto &port = h.ir.ports.at(h.ir.values.at(v.index).input_port.index);
                    if (port.endpoint.starts_with("bypass:"))
                      has_bypass = true;
                    else if (port.endpoint != want_ep || !port.signal.starts_with(want_ch))
                      foreign_input_on_bypass = true;
                  });
              if (foreign_state)
                return fail("Source " + source + ": " + p +
                            " descriptor anchor reads state outside " + pipe_name);
              if (foreign_input_on_bypass)
                return fail("Source " + source + ": " + p +
                            " descriptor anchor reads foreign input outside " + want_ch);
            }
            auto stalled_pins = pipe_reset_pins;
            stalled_pins[pipe_ready_out.index] = WideBits::from_u64(1, 0);
            const std::array<std::uint64_t, 2> capture_pats{0x5555555555555555ULL,
                                                            0xAAAAAAAAAAAAAAAAULL};
            const std::array<std::pair<std::uint64_t, std::uint64_t>, 4> scramble_cases{
                {{0ULL, 0ULL},
                 {~std::uint64_t{0}, 1ULL},
                 {0x3333333333333333ULL, 1ULL},
                 {0xCCCCCCCCCCCCCCCCULL, 0ULL}}};
            std::vector<WideBits> captured_addrs;
            for (const auto pat : capture_pats) {
              const auto cap_ins = build_pattern_inputs(pat, 1, 0);
              const auto pushed =
                  wide_eval(pipe_it->acquire.index, empty_pipe, cap_ins, stalled_pins);
              if (!pushed || !pushed->nonzero())
                return fail("Source " + source + ": " + pipe_name +
                            " did not accept a stalled capture handshake");
              const auto s1 = step_pipe(empty_pipe, cap_ins, 0);
              if (!s1)
                return fail("Source " + source + ": " + pipe_name +
                            " failed to advance stalled capture state");
              const auto vout1 =
                  wide_eval(pipe_valid_out.index, *s1, build_pattern_inputs(0, 0, 0), stalled_pins);
              if (!vout1 || !vout1->nonzero())
                return fail("Source " + source + ": " + pipe_name +
                            " dropped valid after stalled capture");
              std::map<std::size_t, WideBits> expected;
              for (const auto idx : anchors) {
                if (!is_held_anchor(idx))
                  continue;
                const auto val = wide_eval(idx, *s1, cap_ins, stalled_pins);
                if (!val)
                  return fail("Source " + source + ": " + p +
                              " descriptor anchor could not be evaluated after capture");
                if (user_state == idx && !user_matches(*val, cap_ins))
                  return fail("Source " + source + ": " + p +
                              " user flags do not match the captured " + want_ch + " handshake");
                expected[idx] = *val;
                for (const auto &[spat, svalid] : scramble_cases) {
                  const auto got =
                      wide_eval(idx, *s1, build_pattern_inputs(spat, svalid, 0), stalled_pins);
                  if (!got || *got != *val)
                    return fail("Source " + source + ": " + p +
                                " descriptor anchor is not stall-stable behind " + pipe_name);
                }
              }
              if (expected.contains(*addr))
                captured_addrs.push_back(expected.at(*addr));
              // Hold for a second stalled cycle with a conflicting valid input (fills Full spare).
              const auto s2 = step_pipe(*s1, build_pattern_inputs(~pat, 1, 0), 0);
              if (!s2)
                return fail("Source " + source + ": " + pipe_name +
                            " failed to hold state across a second stalled cycle");
              const auto vout2 =
                  wide_eval(pipe_valid_out.index, *s2, build_pattern_inputs(0, 0, 0), stalled_pins);
              if (!vout2 || !vout2->nonzero())
                return fail("Source " + source + ": " + pipe_name +
                            " dropped valid during multi-cycle stall");
              for (const auto &[idx, want_val] : expected) {
                for (const auto &[spat, svalid] :
                     std::array<std::pair<std::uint64_t, std::uint64_t>, 2>{
                         {{0ULL, 0ULL}, {~std::uint64_t{0}, 1ULL}}}) {
                  const auto got =
                      wide_eval(idx, *s2, build_pattern_inputs(spat, svalid, 0), stalled_pins);
                  if (!got || *got != want_val)
                    return fail("Source " + source + ": " + p +
                                " descriptor anchor drifted during multi-cycle stall behind " +
                                pipe_name);
                }
              }
            }
            if (captured_addrs.size() == 2 && captured_addrs[0] == captured_addrs[1])
              return fail("Source " + source + ": " + p + " address anchor is not driven by " +
                          pipe_name + " payload");
            if (has_bypass) {
              const auto b0 =
                  wide_eval(*addr, empty_pipe, build_pattern_inputs(0x5555555555555555ULL, 1, 1),
                            pipe_reset_pins);
              const auto b1 =
                  wide_eval(*addr, empty_pipe, build_pattern_inputs(0xAAAAAAAAAAAAAAAAULL, 1, 1),
                            pipe_reset_pins);
              if (!b0 || !b1 || *b0 == *b1)
                return fail("Source " + source + ": bypassed " + p +
                            " address anchor does not follow " + want_ch + "addr");
            }
          } else {
            for (const auto idx : anchors) {
              if (h.ir.values.at(idx).op == Op::State)
                continue;
              bool has_state = false, foreign_input = false;
              walk_cone(
                  h.ir, ValueId{idx}, [&](ValueId) { has_state = true; },
                  [&](ValueId v) {
                    const auto pidx = h.ir.values.at(v.index).input_port.index;
                    const auto &port = h.ir.ports.at(pidx);
                    if (port.endpoint != want_ep || !port.signal.starts_with(want_ch))
                      foreign_input = true;
                  });
              if (has_state || foreign_input)
                return fail("Source " + source + ": unpiped " + p +
                            " descriptor anchor is not driven solely by its " + want_ch + " port");
            }
            const auto a0 = wide_eval(*addr, {}, build_pattern_inputs(0x5555555555555555ULL, 1, 0),
                                      pipe_reset_pins);
            const auto a1 = wide_eval(*addr, {}, build_pattern_inputs(0xAAAAAAAAAAAAAAAAULL, 1, 0),
                                      pipe_reset_pins);
            if (user_state && is_held_anchor(*user_state) && !sp.user_flags.empty()) {
              for (const auto pat : {0x5555555555555555ULL, 0xAAAAAAAAAAAAAAAAULL}) {
                const auto sample = build_pattern_inputs(pat, 1, 0);
                const auto user = wide_eval(*user_state, {}, sample, pipe_reset_pins);
                if (!user || !user_matches(*user, sample))
                  return fail("Source " + source + ": " + p + " user flags do not match the held " +
                              want_ch + " inputs");
              }
            }
            if (!axi_ports.contains(want_ch + "addr") || !a0 || !a1 || *a0 == *a1)
              return fail("Source " + source + ": unpiped " + p +
                          " address anchor does not follow " + want_ch + "addr");
          }
        }
      }
      // A decode with conditional mappings takes the plane of the transport address (mode_planes).
      const auto plane = bound(base + p + ".plane_now");
      const bool trans_always =
          sp.translation_target.has_value() && !axi5_request_ports(sp.axi5).mmu_valid;
      const bool trans_by_valid =
          sp.translation_target.has_value() && axi5_request_ports(sp.axi5).mmu_valid;
      const unsigned mmu_valid_bit = trans_by_valid
                                         ? plan.burst_user_bits - plan.axi5_attributes.bits() +
                                               plan.axi5_attributes.mmu_valid_offset()
                                         : 0U;
      const unsigned trans_target =
          sp.translation_target ? plan.target_index(*sp.translation_target) : 0U;
      std::uint64_t ident = 0;
      auto decode = [&](std::uint64_t address, std::uint64_t length, std::uint64_t kind,
                        std::uint64_t locked, std::uint64_t pair = 1, bool untranslated = false) {
        ConeEvaluator::Words words{{*engine, 1}}, pinned;
        auto set_anchor = [&](std::size_t idx, std::uint64_t val) {
          if (h.ir.values.at(idx).op == Op::State)
            words[h.ir.values.at(idx).state.index] = val;
          else
            pinned[idx] = val;
        };
        set_anchor(*addr, address);
        set_anchor(*burst, kind);
        set_anchor(*len, length);
        set_anchor(*lock, locked);
        set_anchor(*size, 2);
        if (coherent)
          set_anchor(*coherent, pair);
        if (user_state && trans_by_valid)
          set_anchor(*user_state, untranslated ? (std::uint64_t{1} << mmu_valid_bit) : 0ULL);
        if (by_flow)
          set_anchor(*id, ident);
        if (plane) {
          pinned[*plane] = address >> plan.plane_shift;
          set_anchor(*addr, address & ((std::uint64_t{1} << plan.plane_shift) - 1));
        }
        return evaluate(*dest, words, {}, pinned);
      };
      // Unpinned real-handshake descriptor-to-decode consistency check for non-state anchors.
      auto verify_real_decode = [&](std::uint64_t address, std::uint64_t length, std::uint64_t kind,
                                    std::uint64_t locked,
                                    std::optional<std::uint64_t> expected) -> Status {
        if (!check_real_decode || plane || trans_by_valid || !expected)
          return Status::success({});
        const auto fits_port = [&](const std::string &sig, std::uint64_t val) {
          const auto it = axi_ports.find(want_ch + sig);
          if (it == axi_ports.end())
            return val == 0;
          const unsigned w = h.ir.ports.at(it->second).width;
          return w >= 64 || val < (std::uint64_t{1} << w);
        };
        if (!fits_port("addr", address) || !fits_port("len", length) || !fits_port("size", 2) ||
            !fits_port("burst", kind) || !fits_port("lock", locked) ||
            (by_flow && !fits_port("id", ident)))
          return Status::success({});
        WideConeEvaluator::Words axi_ins = build_pattern_inputs(0, 1, 0);
        auto set_port = [&](const std::string &sig, std::uint64_t val) {
          if (const auto it = axi_ports.find(want_ch + sig); it != axi_ports.end())
            axi_ins[it->second] = WideBits::from_u64(h.ir.ports.at(it->second).width, val);
        };
        set_port("addr", address);
        set_port("len", length);
        set_port("size", 2);
        set_port("burst", kind);
        set_port("lock", locked);
        if (by_flow)
          set_port("id", ident);
        WideConeEvaluator::Words state_words;
        WideConeEvaluator::Words eval_ins = axi_ins;
        if (pipe_it != h.storage.end()) {
          WideConeEvaluator::Words empty_pipe;
          for (const auto sidx : pipe_states)
            empty_pipe[sidx] = WideBits::from_u64(state_width(sidx), 0);
          const auto s1 = step_pipe(empty_pipe, axi_ins, 0);
          if (!s1)
            return fail("Source " + source + ": " + pipe_name +
                        " failed to capture probe descriptor");
          state_words = *s1;
          // Scramble external AXI inputs while evaluating the held pipe state.
          eval_ins = build_pattern_inputs(~std::uint64_t{0}, 1, 0);
        }
        state_words[*engine] = WideBits::from_u64(state_width(*engine), 1);
        auto set_state_anchor = [&](std::size_t idx, std::uint64_t val) {
          if (!is_held_anchor(idx))
            state_words[h.ir.values.at(idx).state.index] =
                WideBits::from_u64(h.ir.values.at(idx).width, val);
        };
        set_state_anchor(*addr, address);
        set_state_anchor(*burst, kind);
        set_state_anchor(*len, length);
        set_state_anchor(*lock, locked);
        set_state_anchor(*size, 2);
        if (coherent)
          set_state_anchor(*coherent, 1);
        if (by_flow)
          set_state_anchor(*id, ident);
        auto check_anchor = [&](std::size_t idx, std::uint64_t want_val) {
          if (!is_held_anchor(idx))
            return true;
          const auto got = wide_eval(idx, state_words, eval_ins, pipe_reset_pins);
          return got && *got == WideBits::from_u64(h.ir.values.at(idx).width, want_val);
        };
        if (!check_anchor(*addr, address) || !check_anchor(*burst, kind) ||
            !check_anchor(*len, length) || !check_anchor(*lock, locked) ||
            !check_anchor(*size, 2) || (by_flow && !check_anchor(*id, ident)) ||
            (coherent && !check_anchor(*coherent, 1)))
          return fail("Source " + source + ": " + p +
                      " held descriptor anchors do not match the captured " + want_ch +
                      " handshake");
        const auto real_dest = wide_eval(*dest, state_words, eval_ins, pipe_reset_pins);
        if (!real_dest || real_dest->low64() != *expected)
          return fail("Source " + source + ": unpinned " + p +
                      " destination decode disagrees with held " + want_ch + " descriptor");
        return Status::success({});
      };
      for (unsigned flow = 0; flow < (by_flow ? sp.flows.size() : 1); ++flow) {
        // An AxID of the flow.
        while (by_flow && id_flow(sp, ident) != flow)
          ++ident;
        for (const auto address : probes) {
          const auto value = decode(address, 0, 1, 0);
          std::optional<unsigned> want;
          if (trans_always) {
            want = network(address, by_flow ? std::uint64_t{1} << flow : all_flows(sp), 1);
            if (!want || *want != trans_target)
              return fail("Source " + source + ": untranslated switches did not select " +
                          *sp.translation_target);
          } else {
            const auto held = std::ranges::find_if(reached, [&](const auto &x) {
              return address >= x.first.base && address < x.first.base + x.first.size &&
                     (!by_flow || x.second >> flow & 1);
            });
            const bool admitted = held != reached.end();
            // An unlisted pair or a miss goes to the default target at its miss window, where the
            // switches must take it on its miss route; otherwise the switches decide.
            if (!admitted && !missed)
              missed = miss_destination(plan, sp, network);
            want = admitted ? network(address, by_flow ? std::uint64_t{1} << flow : held->second)
                            : *missed;
          }
          const auto got = owning(owner, value);
          if (!got || !want || *got != *want)
            return fail("Source " + source + ": the " + p + " destination decode of address " +
                        decimal(address) + " differs from the switches' selection");
          if (auto real_status = verify_real_decode(address, 0, 1, 0, value); !real_status)
            return real_status;
          if (trans_by_valid) {
            const auto tgot = owning(owner, decode(address, 0, 1, 0, 1, true));
            const auto twant =
                network(address, by_flow ? std::uint64_t{1} << flow : all_flows(sp), 1);
            if (!tgot || !twant || *tgot != trans_target || *twant != trans_target)
              return fail("Source " + source + ": untranslated " + p + " decode of address " +
                          decimal(address) + " differs from translation target " +
                          *sp.translation_target);
          }
          // Admission failures complete locally whatever the address: an INCR
          // crossing 4 KiB, an illegal WRAP length, an illegal AxDOMAIN and AxSNOOP pair.
          const auto page_end = (address | 4095) - 3;
          const auto cross_local = decode(page_end, 1, 1, 0);
          const auto wrap_local = decode(address & ~std::uint64_t{3}, 2, 2, 0);
          std::vector locals{cross_local, wrap_local};
          if (coherent)
            locals.push_back(decode(address, 0, 1, 0, 0));
          if (std::ranges::any_of(locals, [&](const std::optional<std::uint64_t> &local) {
                return !local || *local != local_destination;
              }))
            return fail("Source " + source + ": an admission failure at address " +
                        decimal(address) + " does not decode to local completion");
          if (auto s = verify_real_decode(page_end, 1, 1, 0, cross_local); !s)
            return s;
          if (auto s = verify_real_decode(address & ~std::uint64_t{3}, 2, 2, 0, wrap_local); !s)
            return s;
          // A FIXED exclusive access fails admission inside an exclusive
          // window; elsewhere AxLOCK is ignored and it decodes as a normal one.
          const bool exclusive =
              trans_always
                  ? plan.targets[trans_target].exclusive.mode != ExclusiveAccess::None
                  : std::ranges::any_of(windows, [&](const ExclusiveWindow &w) {
                      return address >= w.window.base && address < w.window.base + w.window.size;
                    });
          const auto locked = decode(address, 0, 0, 1), plain = decode(address, 0, 0, 0);
          if (!locked || !plain || *locked != (exclusive ? local_destination : *plain))
            return fail("Source " + source + ": an exclusive access at address " +
                        decimal(address) + " does not decode as its window requires");
          if (auto s = verify_real_decode(address, 0, 0, 1, locked); !s)
            return s;
          if (auto s = verify_real_decode(address, 0, 0, 0, plain); !s)
            return s;
        }
      }
    }
  }
  return Status::success({});
}

namespace {
// A binding violation of composed hardware.
struct BindingFault {
  std::string message;
};
void fault(bool violated, std::string message) {
  if (violated)
    throw BindingFault{std::move(message)};
}
// The ownership checks of composed hardware, in order: domain clocks and resets, physical
// storage, packet grant control, lowered adapters, the owner and reset of every state word, and
// the lifecycle of each source's response readiness. A violation throws BindingFault.
class CompositionAudit {
public:
  explicit CompositionAudit(const ExchangeHardware &hardware) : h(hardware), ir(hardware.ir) {}
  void run() {
    domain_clocks();
    storage();
    packet_grants();
    for (const auto &a : h.plan.adapters())
      fault(!h.bindings.contains(a.name + (a.serializer ? "/ser.started" : "/des.have_low")),
            "Planned adapter was not lowered");
    state_owners = words;
    control_owners();
    arbitration_owners();
    port_pipes();
    for (const auto &q : ir.states) {
      const auto it = clocks.find(root_clock(ir, q.clock).index);
      fault(it == clocks.end() || (q.reset && !it->second.local.contains(q.reset->signal.index) &&
                                   !it->second.port.contains(q.reset->signal.index)),
            "All state must belong to a domain clock and its reset");
    }
    fault(state_owners.size() != ir.states.size(), "Unaccounted state or hidden capacity");
    response_faces();
  }

private:
  const ExchangeHardware &h;
  const HardwareIR &ir;
  // Each domain root clock with the resets of its state and reset release registers.
  struct DomainResets {
    std::set<std::size_t> local, port;
  };
  std::map<std::size_t, DomainResets> clocks;
  std::map<std::string, const CrossStorageBinding *> stores;
  std::set<std::size_t> words, state_owners;
  std::string claim_failure;

  void domain_clocks() {
    for (const auto &[key, id] : h.bindings)
      if (key.starts_with("domain/") && key.ends_with(".clock")) {
        const auto domain = key.substr(0, key.size() - 6);
        fault(!h.bindings.contains(domain + ".reset") ||
                  !h.bindings.contains(domain + ".reset_port"),
              "Missing domain reset binding");
        auto &resets = clocks[root_clock(ir, id).index];
        resets.local.insert(h.bindings.at(domain + ".reset").index);
        resets.port.insert(h.bindings.at(domain + ".reset_port").index);
      }
    fault(clocks.empty() || (!h.plan.clocked() &&
                             !h.bindings.contains("domain/" + h.plan.domain.name + ".clock")),
          "Missing domain clock binding");
  }
  // Each storage record owns its payload words, matches its planned resource and sits in the
  // resource's domain; every planned payload has a record.
  void storage() {
    for (const auto &s : h.storage) {
      fault(!stores.emplace(s.resource, &s).second, "Duplicate physical storage binding");
      unsigned bits = 0;
      for (auto q : s.payload) {
        fault(q.index >= ir.values.size() || ir.values[q.index].op != Op::State ||
                  !words.insert(q.index).second,
              "Payload storage must have one owner: " + s.resource + " value " + decimal(q.index) +
                  " previous " + previous_payload_owner(s, q) + " local copies " +
                  decimal(std::ranges::count_if(s.payload,
                                                [&](ValueId x) { return x.index == q.index; })) +
                  (q.index < ir.values.size()
                       ? " op " + decimal(static_cast<unsigned>(ir.values[q.index].op))
                       : ""));
        bits += ir.values[q.index].width;
      }
      auto resource = std::ranges::find_if(h.plan.graph.resources,
                                           [&](const auto &r) { return r.id == s.resource; });
      // A resource stores payload_bits per word for each of its capacity words.
      fault(resource == h.plan.graph.resources.end() ||
                bits != resource->payload_bits * resource->capacity,
            "Payload storage does not match the planned resource: " + s.resource + " has " +
                decimal(bits) + " bits, expected " +
                decimal(resource == h.plan.graph.resources.end()
                            ? 0
                            : resource->payload_bits * resource->capacity));
      const auto assigned_clock = h.bindings.find("domain/" + resource->domain + ".clock");
      // Reset release and division counters use the root clock.
      fault(assigned_clock == h.bindings.end() ||
                (s.clock.index != assigned_clock->second.index &&
                 s.clock.index != root_clock(ir, assigned_clock->second).index),
            "Storage clock does not match its resource domain");
      auto wrong_clock = [&](ValueId id) {
        return id.index >= ir.values.size() || ir.values[id.index].op != Op::State ||
               root_clock(ir, ir.states[ir.values[id.index].state.index].clock).index !=
                   root_clock(ir, s.clock).index;
      };
      fault(std::ranges::any_of(s.payload, wrong_clock) ||
                std::ranges::any_of(s.control, wrong_clock),
            "A storage member belongs to a different clock domain");
      if (resource->pipe && resource->pipe->ungated) {
        const auto gated = [&](ValueId id) {
          return ir.states.at(ir.values.at(id.index).state.index).clock.index != s.clock.index;
        };
        fault(std::ranges::any_of(s.payload, gated) || std::ranges::any_of(s.control, gated),
              "An ungated pipeline storage member belongs to a region clock");
      }
    }
    for (const auto &r : h.plan.graph.resources)
      fault(r.payload_bits && !stores.contains(r.id), "Missing physical payload storage");
  }
  // The control words of a packet grant are exactly the arbiter's bound state: owner and held,
  // plus the policy state (a cursor or the FIFO order bits).
  void packet_grants() const {
    for (const auto &resource : h.plan.graph.resources) {
      if (resource.role != "packet_grant")
        continue;
      const auto it = stores.find(resource.id);
      fault(it == stores.end() || !it->second->payload.empty(),
            "Missing packet grant ownership storage");
      const auto &store = *it->second;
      std::set<std::size_t> bound, control;
      for (const auto &[name, id] : h.bindings)
        if (name.starts_with(resource.id) &&
            arbiter_state_binding(std::string_view(name).substr(resource.id.size())))
          bound.insert(id.index);
      for (auto q : store.control)
        control.insert(q.index);
      fault(!h.bindings.contains(resource.id + ".owner") ||
                !h.bindings.contains(resource.id + ".held") || bound != control ||
                control.size() != store.control.size(),
            "Packet grant control binding mismatch");
      const auto release = h.bindings.find(resource.id + ".release");
      fault(release == h.bindings.end() || release->second.index != store.release.index,
            "Packet grant release binding mismatch");
    }
  }
  // Claims the state word id once, in a domain clock with that domain's reset (1: the reset port
  // of a release chain) at value. value is none for a state without reset.
  bool claim(ValueId id, unsigned release = 0, std::optional<std::uint64_t> value = 0,
             const std::string &domain_name = {}) {
    if (id.index >= ir.values.size() || ir.values[id.index].op != Op::State) {
      claim_failure = "not a state";
      return false;
    }
    const auto &q = ir.states[ir.values[id.index].state.index];
    if (q.reset.has_value() != value.has_value() ||
        !clocks.contains(root_clock(ir, q.clock).index)) {
      claim_failure = "reset presence or clock ownership";
      return false;
    }
    const auto &domain = clocks.at(root_clock(ir, q.clock).index);
    auto expected = release == 1 ? domain.port : domain.local;
    if (!domain_name.empty()) {
      const auto key = "domain/" + domain_name + (release == 1 ? ".reset_port" : ".reset");
      expected = {h.bindings.at(key).index};
    }
    if (q.reset && (!expected.contains(q.reset->signal.index) || q.reset->value != *value)) {
      claim_failure = "unexpected reset " + decimal(q.reset->signal.index) + " value " +
                      decimal(q.reset->value) + " expected set size " + decimal(expected.size()) +
                      (expected.empty() ? std::string{} : " first " + decimal(*expected.begin()));
      return false;
    }
    if (!state_owners.insert(id.index).second) {
      claim_failure = "duplicate claim";
      return false;
    }
    claim_failure.clear();
    return true;
  }
  // With the reset handshake a crossing count (control word 1) has no reset and the wait counter
  // (after the count chain, announce and on) resets to all ones. A division counter
  // restarts at ratio - 1.
  std::optional<std::uint64_t> reset_value(const std::string &store, std::size_t i) const {
    for (const auto &source : h.plan.sources) {
      if (!source.wishbone_pipelined || !store.starts_with("source/" + source.name + "/"))
        continue;
      const auto stall = h.bindings.find("source/" + source.name + "/wb.stall");
      if (stall != h.bindings.end() && stall->second.index == stores.at(store)->control[i].index)
        return 1;
    }
    const auto cut_name = store.ends_with("/receive") ? store.substr(0, store.size() - 8) : store;
    if (const auto admission = h.bindings.find(cut_name + "/admission_open");
        admission != h.bindings.end() &&
        admission->second.index == stores.at(store)->control[i].index)
      return 1;
    if (store.ends_with("/divider")) {
      const auto name = store.substr(7, store.size() - 7 - 8);
      const auto &list = h.plan.clocked() ? h.plan.domains : std::vector{h.plan.domain};
      const auto domain = std::ranges::find(list, name, &DomainPlan::name);
      return domain == list.end() ? std::nullopt : std::optional<std::uint64_t>{domain->ratio - 1};
    }
    const auto cut = std::ranges::find_if(h.plan.cuts, [&](const auto &c) {
      const auto *async = std::get_if<AsyncClockCut>(&c.options);
      return async && async->reset_handshake && (store == c.name || store == c.name + "/receive");
    });
    if (cut == h.plan.cuts.end() || i == 1)
      return cut == h.plan.cuts.end() ? std::optional<std::uint64_t>{0} : std::nullopt;
    const auto n = std::get<AsyncClockCut>(cut->options).synchronizer_stages;
    return i == (store == cut->name ? 4 : 5) + n ? (1U << n) - 1 : 0;
  }
  void control_owners() {
    std::set<std::size_t> bus_reset;
    for (const auto &source : h.plan.sources)
      if (source.ahb)
        bus_reset.insert(h.bindings.at("source/" + source.name + "/ahb.phase").index);
    for (const auto &store : h.storage)
      for (std::size_t i = 0; i < store.control.size(); ++i) {
        const auto resource =
            std::ranges::find(h.plan.graph.resources, store.resource, &CrossResource::id);
        const auto domain = h.plan.clocked() ? resource->domain : h.plan.domain.name;
        const bool valid = claim(
            store.control[i],
            store.resource.ends_with("/init") || bus_reset.contains(store.control[i].index) ? 1 : 0,
            reset_value(store.resource, i), domain);
        fault(!valid, "Control state must have one owner and the reset of its domain: " +
                          store.resource + " index " + decimal(i) + " value " +
                          decimal(store.control[i].index) + " " + claim_failure);
      }
  }
  // The service face grant (svc.turn/busy/owner) is already owned by its storage record; the
  // switch grants are claimed here.
  void arbitration_owners() {
    std::map<std::string, std::string> related_resets;
    for (const auto &cut : h.plan.cuts)
      if (const auto *log = std::get_if<RelatedLogCut>(&cut.options)) {
        related_resets.emplace(log->probe_scope(), cut.to_domain);
        related_resets.emplace("observe/" + log->log + "/logger.", cut.to_domain);
      }
    for (const auto &[name, id] : h.bindings) {
      fault(id.index >= ir.values.size(), "Undefined object binding");
      // The open-edge deadline of a region's clock gate (clock_gating.hpp).
      if (name.starts_with("gate/") && name.ends_with(".remaining"))
        fault(ir.values[id.index].width != 2 || !claim(id, 0, 3),
              "A gate deadline must have two bits, one owner and its domain reset loading three");
      // The registers of the inherited level sideband (message.hpp point 15).
      if (name.starts_with("inherited_level/") && ir.values[id.index].op == Op::State)
        fault(!claim(id),
              "An inherited level register must have one owner and the reset of its domain");
      // A link parity checker's block register and a domain's parity error register.
      if (name.starts_with("parity/") &&
          (name.ends_with(".blocked") || name.ends_with(".reported") || name.ends_with(".error")))
        fault(ir.values[id.index].op != Op::State || !claim(id),
              "A parity register must have one owner and the reset of its domain");
      if (name.starts_with("axi5_check/")) {
        const auto object = name.substr(11, name.find('.') - 11);
        const auto &domain =
            h.plan.clocked() ? h.plan.object_domains.at(object) : h.plan.domain.name;
        fault(!claim(id, 1, 0, domain) ||
                  ir.states.at(ir.values[id.index].state.index).clock.index !=
                      h.bindings.at("domain/" + domain + ".clock").index,
              "An AXI5 check register needs its port domain clock and reset");
      }
      // The registers of an error logger (error_logger.hpp).
      if (name.starts_with("observe/") && ir.values[id.index].op == Op::State) {
        const auto owner = related_resets.find(name.substr(0, name.find('.') + 1));
        const bool raw =
            owner != related_resets.end() &&
            ((owner->first.find("/probe") != std::string::npos && !name.ends_with(".tracking")) ||
             name.ends_with("/logger.probe_started"));
        fault(!(raw ? claim(id, 1, 0, owner->second) : claim(id)),
              "An error logger register needs one owner and its domain reset");
      }
      // The registers of a bank of another clock domain than its target.
      if (name.starts_with("log_bank/bank/") && ir.values[id.index].op == Op::State)
        fault(!claim(id), "A bank register must have one owner and the reset of its domain");
      if (const auto dot = name.rfind('.');
          dot != std::string::npos && arbiter_state_binding(std::string_view(name).substr(dot)) &&
          !state_owners.contains(id.index))
        fault(!claim(id), "Arbitration state must have one owner and the reset of its domain");
    }
  }
  std::vector<std::size_t> state_leaves_of(std::size_t root,
                                           std::span<const ValueId> stops = {}) const {
    std::vector<std::size_t> out;
    walk_cone(
        ir, ValueId{root}, [&](ValueId id) { out.push_back(id.index); }, [](ValueId) {},
        [&](ValueId id) {
          return std::ranges::any_of(stops, [&](ValueId s) { return s.index == id.index; });
        });
    return out;
  }
  std::string previous_payload_owner(const CrossStorageBinding &store, ValueId id) const {
    for (const auto &candidate : h.storage) {
      if (&candidate == &store)
        break;
      if (std::ranges::any_of(candidate.payload, [&](ValueId q) { return q.index == id.index; }))
        return candidate.resource;
    }
    return {};
  }
  std::string state_owner_of(std::size_t index) const {
    for (const auto &s : h.storage) {
      auto in = [&](const auto &v) {
        return std::ranges::any_of(v, [&](auto q) { return q.index == index; });
      };
      if (in(s.payload) || in(s.control))
        return s.resource;
    }
    return {};
  }
  // An AXI port pipe (aw, w, ar, r or b) carries every port of its channel but VALID and READY: a
  // field that passes beside the slot belongs to another request, unless it is a constant.
  // Interface parity checks the port itself.
  void port_pipes() const {
    const auto endpoint_pipes = [&](const std::vector<EndpointPipe> &pipes, bool source,
                                    const std::string &name) {
      const auto endpoint = (source ? "initiator:" : "target:") + name;
      for (const auto &pipe : pipes) {
        const auto channel = pipe.name.substr(pipe.name.rfind('/') + 1);
        const bool request = channel == "aw" || channel == "w" || channel == "ar";
        if (!request && channel != "r" && channel != "b")
          continue;
        // The ports of the channel are inputs of the network on one side of the pipe.
        const bool inward = source == request;
        std::set<std::size_t> carried;
        for (unsigned i = 0;; ++i) {
          const auto field =
              h.bindings.find(pipe.name + (inward ? ".input.field" : ".output.field") + decimal(i));
          if (field == h.bindings.end())
            break;
          if (inward)
            walk_cone(
                ir, field->second, [](ValueId) {},
                [&](ValueId id) { carried.insert(ir.values[id.index].input_port.index); });
          else
            carried.insert(field->second.index);
        }
        const auto left_out = [&](std::size_t port) {
          fault(true, "The pipe " + pipe.name + " does not carry " + ir.ports[port].name);
        };
        const auto of_channel = [&](const Port &port) {
          return port.endpoint == endpoint && port.input == inward &&
                 port.signal.starts_with(channel) && port.signal != channel + "valid" &&
                 port.signal != channel + "ready" && port.signal.find("chk") == std::string::npos;
        };
        if (inward) {
          for (std::size_t i = 0; i < ir.ports.size(); ++i)
            if (of_channel(ir.ports[i]) && !carried.contains(i))
              left_out(i);
          continue;
        }
        for (const auto &driver : ir.drivers) {
          if (!of_channel(ir.ports.at(driver.port.index)))
            continue;
          // A narrower port takes the low bits of the field.
          auto value = driver.value;
          if (ir.values.at(value.index).op == Op::Constant)
            continue;
          while (!carried.contains(value.index) && ir.values.at(value.index).op == Op::Slice)
            value = ir.values[value.index].operands[0];
          if (!carried.contains(value.index))
            left_out(driver.port.index);
        }
      }
    };
    for (const auto &source : h.plan.sources)
      endpoint_pipes(source.pipes, true, source.name);
    for (const auto &target : h.plan.targets)
      endpoint_pipes(target.pipes, false, target.name);
  }
  // The lifecycle anchor behind the reserved return write: each source engine's response-face
  // readiness is a function of the flow's own storage and the environment, never of another
  // flow's state.
  void response_faces() const {
    for (const auto &source : names(h.plan.sources))
      for (const auto *operation : {"write", "read"}) {
        const auto id = flow_id(source, operation);
        const auto face = h.bindings.find(id + ".response_ready");
        fault(face == h.bindings.end(), "Missing the response-face readiness anchor for " + id);
        // A clamp gathering per tag reads the fragment in front of it: its tag names the read among
        // this flow's own, its address where that read's beat ends, its last where a held word
        // ends. A decode packet's word (message.hpp point 19) is told by its mark. The
        // transport holds the fragment until this readiness takes it, so neither may read this
        // readiness.
        std::vector<ValueId> head;
        for (const auto *field : {".response_tag", ".response_head_address", ".response_head_last",
                                  ".response_head_count", ".response_head_result",
                                  ".response_head_error", ".response_head_valid"})
          if (const auto at = h.bindings.find(id + field); at != h.bindings.end()) {
            head.push_back(at->second);
            walk_cone(
                ir, at->second, [](ValueId) {}, [](ValueId) {},
                [&](ValueId value) {
                  fault(value.index == face->second.index,
                        "The response head of " + id + " depends on its readiness");
                  return false;
                });
          }
        for (const auto leaf : state_leaves_of(face->second.index, head)) {
          const auto owner = state_owner_of(leaf);
          // The domain's reset release registers gate every handshake.
          const auto release = "domain/" +
                               (h.plan.clocked() ? h.plan.object_domains.at("source/" + source)
                                                 : h.plan.domain.name) +
                               "/init";
          fault(owner != id && owner != id + "/return" && owner != release &&
                    owner != "source/" + source + "/tilelink" &&
                    !owner.starts_with("source/" + source + "/pipe/"),
                "The response-face readiness of " + id +
                    " depends on state outside its own lifecycle");
        }
      }
  }
};
} // namespace

Status verify_axi4_exchange_composition(const ExchangeHardware &h) {
  if (auto status = verify_structure(h.ir); !status)
    return status;
  if (auto status = verify_axi4_exchange_obligations(h.plan, h.plan.clocked()); !status)
    return status;
  if (h.plan.clocked())
    if (auto status = verify_exchange_clock_hardware(h); !status)
      return status;
  try {
    CompositionAudit(h).run();
  } catch (const BindingFault &f) {
    return Status::failure(binding_error(f.message));
  }
  return Status::success({});
}
} // namespace nocloom::detail
