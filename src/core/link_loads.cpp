// The static link load report: the flows of a traffic matrix expanded into
// packets, their transfers at every position of every link they pass, and the capacity there.
#include "link_loads.hpp"
#include "diagnostic.hpp"
#include "exchange_composition.hpp"
#include "network_plan_profiles.hpp"
#include <algorithm>
#include <bit>
#include <iterator>
#include <numeric>
#include <set>
#include <span>
#include <sstream>
#include <tuple>

namespace nocloom::detail {
namespace {
constexpr std::uint64_t page = 4096;
constexpr const char *gaps_reason =
    "A read response can arrive with gaps or code changes, which end a transfer early";
// The flow has a recorded problem: its expansion stops.
struct FlowFault {};
const Rational zero{0, 1};
const Rational per_second_of_ps{1000000000000ULL, 1};

// The arithmetic of the packet tail rule of the packetizer on page offsets.
struct PageOffsets {
  using Value = std::uint64_t;
  static Value top() { return page; }
  static Value num(std::uint64_t n) { return n; }
  static Value both(Value a, Value b) { return a & b; }
  static Value either(Value a, Value b) { return a | b; }
  static Value plus(Value a, Value b) { return a + b; }
  static Value inc(Value a) { return a + 1; }
  static Value lesser(Value a, Value b) { return std::min(a, b); }
  static Value below(Value a, Value b) { return a < b; }
  static Value is_zero(Value a) { return a == 0 ? 1 : 0; }
  static Value pick(Value c, Value t, Value f) { return c != 0 ? t : f; }
};

std::uint64_t transfers_of(std::uint64_t offset, std::uint64_t bytes, unsigned word) {
  return (offset % word + bytes + word - 1) / word;
}
bool full_axi_port(Protocol protocol) {
  return protocol == Protocol::Axi4 || protocol == Protocol::Axi3 || protocol == Protocol::Axi5;
}
Rational period_of(const ClockPeriod &period) {
  return ratio(Wide{period.whole()} * period.denominator() + period.remainder(),
               period.denominator());
}

class Expansion {
public:
  explicit Expansion(LoadModel &model)
      : m_(model), plan_(model.plan), merged_(upsize_targets(model.plan)) {
    for (unsigned i = 0; i < plan_.links.size(); ++i)
      links_[plan_.links[i].name] = i;
    for (unsigned t = 0; t < plan_.targets.size(); ++t)
      for (unsigned f = 0; f < plan_.targets[t].flows; ++f)
        groups_.emplace_back(t, f);
  }
  void run() {
    const auto &traffic = m_.traffic;
    if (traffic.traffic_version != 1)
      fail("NCL_SCHEMA_VERSION", "traffic_version", "Only traffic version 1 is supported");
    if (plan_.has_marker())
      fail("NCL_TRAFFIC_UNSUPPORTED", "flows",
           "A network with a scheduling marker sends upgrade packets that no matrix describes");
    clocks();
    targets();
    std::set<std::string> used;
    for (unsigned i = 0; i < traffic.flows.size(); ++i) {
      at_ = "flows[" + std::to_string(i) + "]";
      m_.field = at_;
      const auto &flow = traffic.flows[i];
      if (flow.name.empty() || !used.insert(flow.name).second) {
        fail("NCL_TRAFFIC_NAME", at_ + ".name",
             flow.name.empty() ? "A flow needs a name"
                               : "The flow name " + flow.name + " is used twice");
        continue;
      }
      try {
        expand(i, flow);
      } catch (const FlowFault &) {
      }
    }
  }

private:
  void fail(std::string code, std::string field, std::string message) {
    m_.problems.push_back(error(std::move(code), std::move(field), std::move(message)));
  }
  [[noreturn]] void stop(std::string code, std::string field, std::string message) {
    fail(std::move(code), std::move(field), std::move(message));
    throw FlowFault{};
  }
  void clocks() {
    if (plan_.clocked())
      for (const auto &d : plan_.domains)
        m_.periods[d.name] =
            d.effective_period_ps ? std::optional{period_of(*d.effective_period_ps)} : std::nullopt;
    else
      m_.periods[plan_.domain.name] =
          plan_.domain.effective_period_ps
              ? std::optional{period_of(*plan_.domain.effective_period_ps)}
              : std::nullopt;
    std::map<std::string, std::string> given;
    for (unsigned i = 0; i < m_.traffic.clocks.size(); ++i) {
      const auto &clock = m_.traffic.clocks[i];
      const auto at = "clocks[" + std::to_string(i) + "]";
      const auto known = m_.periods.find(clock.clock_domain);
      if (known == m_.periods.end() || given.contains(clock.clock_domain))
        fail("NCL_TRAFFIC_NAME", at + ".clock_domain",
             known == m_.periods.end()
                 ? "The network has no clock domain " + clock.clock_domain
                 : "The clock domain " + clock.clock_domain + " is listed twice");
      else if (clock.period_ps == 0)
        fail("NCL_TRAFFIC_RANGE", at + ".period_ps", "A period is at least 1 ps");
      else {
        known->second = Rational{clock.period_ps, 1};
        given[clock.clock_domain] = at + ".period_ps";
      }
    }
    if (plan_.clocked())
      related_clocks(given);
  }
  // A listed fixed domain sets the root period. A qualified domain keeps its period promise
  // unless listed, and is bounded by its root and its qualified ancestors.
  void related_clocks(const std::map<std::string, std::string> &given) {
    std::map<std::string, std::pair<ClockPeriod, std::string>> overrides;
    const auto listed_period = [&](const DomainPlan &d, std::uint64_t division = 1) {
      return ClockPeriod{m_.periods.at(d.name)->numerator, division};
    };
    for (const auto &d : plan_.domains) {
      const auto listed = given.find(d.name);
      if (listed == given.end() || d.clock_root.empty() || d.qualified)
        continue;
      const auto root = listed_period(d, d.edge_ratio);
      const auto [at, fresh] = overrides.try_emplace(d.clock_root, root, d.name);
      if (!fresh && !(at->second.first == root))
        fail("NCL_TRAFFIC_RANGE", listed->second,
             "The clock domains " + at->second.second + " and " + d.name +
                 " divide one clock root. Their periods must keep the ratio of their division");
    }
    for (const auto &d : plan_.domains) {
      if (d.clock_root.empty())
        continue;
      const auto &roots = plan_.placement->roots;
      const auto root = std::ranges::find(roots, d.clock_root, &ClockRootPlan::name);
      const auto changed = overrides.find(d.clock_root);
      const auto root_period =
          changed != overrides.end() ? std::optional{changed->second.first} : root->period_ps;
      const auto least =
          clock_period_bound(plan_.domains, d, root_period, [&](const DomainPlan &parent) {
            if (given.contains(parent.name))
              return std::optional{listed_period(parent)};
            return parent.period_declared ? parent.effective_period_ps : std::nullopt;
          });
      if (!least)
        continue;
      const auto minimum = period_of(*least);
      auto &period = m_.periods.at(d.name);
      if (!d.qualified || (!d.period_declared && !given.contains(d.name))) {
        period = minimum;
      } else if (period && less(*period, minimum)) {
        const auto listed = given.find(d.name);
        auto field = listed != given.end() ? listed->second : "clock_domains." + d.name;
        if (listed == given.end() && changed != overrides.end())
          field = given.at(changed->second.second);
        fail("NCL_TRAFFIC_RANGE", std::move(field),
             "The qualified clock domain " + d.name + " needs a period of at least " +
                 least->text() + " ps");
      }
    }
  }
  void targets() {
    std::set<std::string> seen;
    for (unsigned i = 0; i < m_.traffic.targets.size(); ++i) {
      const auto &target = m_.traffic.targets[i];
      const auto at = "targets[" + std::to_string(i) + "]";
      const bool known =
          std::ranges::find(plan_.targets, target.name, &TargetPlan::name) != plan_.targets.end();
      if (!known || !seen.insert(target.name).second)
        fail("NCL_TRAFFIC_NAME", at + ".name",
             known ? "The target " + target.name + " is listed twice"
                   : "The network has no target " + target.name);
      else if (target.occupancy_ns && target.occupancy_ns->denominator == 0)
        fail("NCL_TRAFFIC_RANGE", at + ".occupancy_ns", "The denominator is zero");
    }
  }
  // The share of the flow that each route class of its initiator carries.
  std::vector<Rational> class_shares(const TrafficFlow &flow, const SourcePlan &source) {
    const auto classes = std::max<std::size_t>(1, source.flows.size());
    std::vector<Rational> shares(classes, zero);
    if (flow.route_class && *flow.route_class >= classes)
      stop("NCL_TRAFFIC_NAME", at_ + ".route_class",
           "The initiator " + source.name + " has " + std::to_string(classes) + " route classes");
    const std::uint64_t ids = std::uint64_t{1} << source.id_bits.value_or(0);
    const auto used = flow.ids.value_or(TrafficIds{0, ids - 1});
    if (used.first > used.last || used.last >= ids)
      stop("NCL_TRAFFIC_RANGE", at_ + ".ids",
           "The IDs must lie in 0 to " + std::to_string(ids - 1) + " with first at most last");
    if (!flow.ids && flow.route_class) {
      shares[*flow.route_class] = Rational{1, 1};
      return shares;
    }
    // The ID intervals of the classes cover every ID. Without intervals all IDs take class 0.
    std::vector<std::uint64_t> counts(classes, 0);
    for (const auto &interval : source.id_ranges) {
      const std::uint64_t low = std::max<std::uint64_t>(interval.first, used.first),
                          high = std::min<std::uint64_t>(interval.last, used.last);
      if (low <= high)
        counts[interval.path] += high - low + 1;
    }
    if (source.id_ranges.empty())
      counts[0] = used.last - used.first + 1;
    for (std::size_t c = 0; c < classes; ++c) {
      if (flow.route_class && counts[c] != 0 && c != *flow.route_class)
        stop("NCL_TRAFFIC_NAME", at_ + ".route_class",
             "Some of the listed IDs belong to route class " + std::to_string(c));
      shares[c] = ratio(counts[c], used.last - used.first + 1);
    }
    return shares;
  }
  unsigned link_index(const std::string &name) const {
    const auto at = links_.find(name);
    if (at == links_.end())
      throw std::logic_error("A route passes an unplanned link " + name);
    return at->second;
  }
  // The links of the route of one flow pair in one direction, in data flow order. A read takes
  // the read links of separate paths.
  std::vector<unsigned> route(bool response, bool read, const std::string &source, unsigned cls,
                              const std::string &target, unsigned target_flow) const {
    for (const auto *graph : plan_.exchange.graphs()) {
      const auto &g = graph->graph;
      if (g.response != response ||
          (g.carried != Carried::Both && (g.carried == Carried::Reads) != read))
        continue;
      const auto scope = graph->scope();
      for (const auto &r : graph->routes) {
        if ((response ? r.exit : r.entry) != source || (response ? r.entry : r.exit) != target ||
            (!r.flows.empty() && std::ranges::find(r.flows, cls) == r.flows.end()) ||
            (r.target_path && *r.target_path != target_flow))
          continue;
        std::vector<std::string> hops{scope + r.entry + ">" + r.nodes.front()};
        for (std::size_t i = 0; i + 1 < r.nodes.size(); ++i)
          hops.push_back(scope + r.nodes[i] + ">" + r.nodes[i + 1]);
        hops.push_back(scope + r.nodes.back() + ">" + r.exit);
        std::vector<unsigned> out;
        for (const auto &name : hops) {
          const auto index = link_index(name);
          out.push_back(read && plan_.links[index].split ? link_index(path_lane(name, true))
                                                         : index);
        }
        return out;
      }
    }
    throw std::logic_error("No route from " + source + " to " + target);
  }
  LoadVariant &variant(unsigned flow, unsigned source, unsigned group, unsigned cls, bool read) {
    const auto key = std::tuple{flow, group, cls};
    const auto known = variants_.find(key);
    if (known != variants_.end())
      return m_.variants[known->second];
    const auto [target, target_flow] = groups_.at(group);
    LoadVariant v;
    v.flow = flow;
    v.source = source;
    v.target = target;
    v.target_flow = target_flow;
    v.route_class = cls;
    v.read = read;
    const auto &s = plan_.sources[source].name, &t = plan_.targets[target].name;
    v.request = route(false, read, s, cls, t, target_flow);
    v.response = route(true, read, s, cls, t, target_flow);
    v.source_word = plan_.links[v.request.front()].from_bytes;
    v.target_word = plan_.links[v.response.front()].from_bytes;
    const auto declared = std::ranges::find(m_.traffic.targets, t, &TrafficTarget::name);
    v.contiguous =
        declared != m_.traffic.targets.end() && declared->responses == TrafficResponses::Contiguous;
    // The request adapters join whole beats narrower than the target word only for a target that
    // merges them or that is at most four bytes wide (the merge gate of the exchange).
    const auto word = endpoint_word(plan_, t);
    v.writes_join =
        read || plan_.sources[source].engine_bits / 8 >= word || word <= 4 || merged_.contains(t);
    variants_[key] = static_cast<unsigned>(m_.variants.size());
    return m_.variants.emplace_back(std::move(v));
  }
  // The bytes of the packet that starts at `address` with `left` bytes of its burst to send: up to
  // the end that the packetizer gives it (window_packet_end, read_block_end) or the burst end.
  static std::uint64_t packet_bytes(const Axi4PacketWindow &w, std::uint64_t address,
                                    std::uint64_t left, bool read) {
    PageOffsets offsets;
    const std::uint64_t offset = address % page;
    auto end = std::min(window_packet_end(offsets, w, offset), offset + left);
    if (read)
      end = std::min(end, read_block_end(offsets, w, offset));
    return end - offset;
  }
  void expand(unsigned index, const TrafficFlow &flow) {
    const auto found = std::ranges::find(plan_.sources, flow.initiator, &SourcePlan::name);
    if (found == plan_.sources.end())
      stop("NCL_TRAFFIC_NAME", at_ + ".initiator",
           "The network has no initiator " + flow.initiator);
    const auto &source = *found;
    const auto source_index = static_cast<unsigned>(found - plan_.sources.begin());
    const bool read = flow.direction == TrafficDirection::Read;
    if (!full_axi_port(source.external_protocol))
      stop("NCL_TRAFFIC_UNSUPPORTED", at_ + ".initiator",
           "Only AXI4, AXI3 and AXI5 initiators are supported");
    if (source.qos.shaper)
      stop("NCL_TRAFFIC_UNSUPPORTED", at_ + ".initiator",
           "An initiator with a shaper is not supported: the shaper limits its rate");
    if (read ? source.write_only : source.read_only)
      stop("NCL_TRAFFIC_UNSUPPORTED", at_ + ".direction",
           std::string("The initiator sends no ") + (read ? "reads" : "writes"));
    if (flow.burst != TrafficBurst::Incr)
      stop("NCL_TRAFFIC_UNSUPPORTED", at_ + ".burst", "Only INCR bursts are supported");
    if (flow.exclusive)
      stop("NCL_TRAFFIC_UNSUPPORTED", at_ + ".exclusive", "Exclusive accesses are not supported");
    const std::uint64_t beat = source.engine_bits / 8;
    if (flow.beat_bytes && *flow.beat_bytes != beat)
      stop("NCL_TRAFFIC_UNSUPPORTED", at_ + ".beat_bytes",
           "Only beats of the initiator data width, " + std::to_string(beat) +
               " bytes, are supported");
    if (flow.rate.denominator == 0)
      stop("NCL_TRAFFIC_RANGE", at_ + ".rate", "The denominator is zero");
    if (flow.bytes == 0 || flow.bytes > page)
      stop("NCL_TRAFFIC_RANGE", at_ + ".bytes", "A transaction has 1 to 4096 bytes");
    const std::uint64_t boundary = source.axi5 ? source.axi5->max_transaction_bytes : page;
    if (flow.bytes > boundary)
      stop("NCL_TRAFFIC_RANGE", at_ + ".bytes",
           "The initiator declares max_transaction_bytes of " + std::to_string(boundary));
    const std::uint64_t most = std::uint64_t{1} << source.axi_len_bits.value_or(8);
    const auto beats = flow.bytes / beat;
    if (flow.bytes % beat != 0 || beats > most)
      stop("NCL_TRAFFIC_UNSUPPORTED", at_ + ".bytes",
           "A transaction is 1 to " + std::to_string(most) + " whole beats of " +
               std::to_string(beat) + " bytes");
    const bool regular = source.axi5 && source.axi5->regular_only;
    if (regular && (beats > 16 || !std::has_single_bit(beats)))
      stop("NCL_TRAFFIC_UNSUPPORTED", at_ + ".bytes",
           "The initiator declares regular_only and requires 1, 2, 4, 8 or 16 beats");
    if (!std::has_single_bit(flow.alignment) || flow.alignment > page)
      stop("NCL_TRAFFIC_RANGE", at_ + ".alignment", "The alignment is a power of two up to 4096");
    if (flow.alignment < beat)
      stop("NCL_TRAFFIC_UNSUPPORTED", at_ + ".alignment",
           "A start address below the beat size of " + std::to_string(beat) +
               " bytes gives a narrow first beat");
    if (flow.addresses.empty())
      stop("NCL_TRAFFIC_ADDRESS", at_ + ".addresses", "A flow needs an address range");
    // A Regular INCR start aligns to the whole transaction as well as the declared alignment.
    const auto start_alignment = regular ? std::max(flow.alignment, flow.bytes) : flow.alignment;
    const auto shares = class_shares(flow, source);
    const Rational transactions =
        ratio(flow.rate.numerator, flow.rate.denominator) /
        Rational{flow.rate_unit == TrafficRateUnit::Bytes ? flow.bytes : 1, 1};
    const auto mmu = source.axi5 ? source.axi5->untranslated : Axi5Untranslated::None;
    const bool always_virtual = mmu == Axi5Untranslated::V1 || mmu == Axi5Untranslated::V2;
    const auto space = flow.address_space.value_or(always_virtual ? TrafficAddressSpace::Virtual
                                                                  : TrafficAddressSpace::Physical);
    const bool virtual_request = space == TrafficAddressSpace::Virtual;
    if ((virtual_request && mmu == Axi5Untranslated::None) || (!virtual_request && always_virtual))
      stop("NCL_TRAFFIC_UNSUPPORTED", at_ + ".address_space",
           "The initiator does not issue requests in this address space");
    const auto profile = packet_profile(plan_, source_index);
    const bool translate = virtual_request && profile.translation_window.has_value();
    if (!translate && plan_.decodes_modes(source_index))
      stop("NCL_TRAFFIC_UNSUPPORTED", at_ + ".initiator",
           "The initiator reaches mappings that an address selector chooses");
    const auto address_bits =
        virtual_request ? source.address_bits : std::min(source.address_bits, plan_.address_bits);
    const std::uint64_t space_top = std::uint64_t{1} << address_bits;
    auto windows = std::span<const Axi4PacketWindow>{profile.windows};
    auto translation = profile.translation_window;
    if (translate) {
      // The fixed translation target uses its planned flow and limits over the full initiator
      // address space. Physical mappings do not cut the window or subtract a local offset.
      translation->window = {0, space_top};
      windows = std::span{&*translation, 1};
    }
    const Wide weights =
        std::accumulate(flow.addresses.begin(), flow.addresses.end(), Wide{0},
                        [](Wide sum, const TrafficRange &range) { return sum + range.weight; });
    for (unsigned j = 0; j < flow.addresses.size(); ++j) {
      const auto &range = flow.addresses[j];
      const auto at = at_ + ".addresses[" + std::to_string(j) + "]";
      m_.field = at;
      if (range.weight == 0 || range.weight > (std::uint64_t{1} << 32))
        stop("NCL_TRAFFIC_RANGE", at + ".weight", "A weight is 1 to 4294967296");
      if (range.size == 0 || range.base > space_top || range.size > space_top - range.base)
        stop("NCL_TRAFFIC_ADDRESS", at,
             "The range is empty or leaves the address space of " + std::to_string(address_bits) +
                 " bits");
      if (range.base % flow.alignment != 0 || range.size % flow.alignment != 0)
        stop("NCL_TRAFFIC_ADDRESS", at, "The base and the size are multiples of the alignment");
      expand_range(index, flow, source_index, read, boundary, start_alignment, windows, shares,
                   transactions * ratio(range.weight, weights), range, at);
    }
    m_.field = at_;
  }
  struct Start {
    std::uint64_t address = 0, count = 0;
  };
  // Starts a page apart have the same packet cuts. Keep the member phase too when
  // a stripe cycle spans pages. Count repeated cycles, even for a multi-GiB member.
  static void add_starts(std::vector<Start> &starts, std::uint64_t start, std::uint64_t count,
                         const Axi4PacketWindow *window) {
    if (!window || window->stripe_groups.empty()) {
      starts.push_back({start, count});
      return;
    }
    const auto grain = std::uint64_t{1} << window->stripe_bits;
    const auto period = std::max<std::uint64_t>(1, grain * window->stripe_groups.size() / page);
    const auto run = std::max<std::uint64_t>(1, grain / page);
    const auto limit = std::min(count, period);
    for (std::uint64_t i = 0; i < limit;) {
      const auto address = start + i * page;
      const auto n = std::min(limit - i, run - address / page % run);
      const auto tail = count % period;
      starts.push_back({address, n * (count / period) + (tail > i ? std::min(n, tail - i) : 0)});
      i += n;
    }
  }
  // Group aligned starts within each interval of the window table.
  void expand_range(unsigned index, const TrafficFlow &flow, unsigned source, bool read,
                    std::uint64_t boundary, std::uint64_t start_alignment,
                    std::span<const Axi4PacketWindow> windows, const std::vector<Rational> &shares,
                    const Rational &rate, const TrafficRange &range, const std::string &at) {
    const std::uint64_t first = range.base, top = range.base + range.size, bytes = flow.bytes;
    std::set<std::uint64_t> edges{first, top};
    for (const auto &w : windows)
      for (const auto edge : {w.window.base, w.window.base + w.window.size})
        if (edge > first && edge < top)
          edges.insert(edge);
    std::vector<Start> starts;
    std::uint64_t total = 0;
    for (auto low = edges.begin(), high = std::next(low); high != edges.end(); ++low, ++high) {
      if (top - *low < bytes)
        break;
      const std::uint64_t last = std::min(*high - 1, top - bytes);
      const auto window = std::ranges::find_if(windows, [&](const Axi4PacketWindow &w) {
        return *low >= w.window.base && *low - w.window.base < w.window.size;
      });
      for (std::uint64_t offset = 0; offset + bytes <= page; offset += start_alignment) {
        if (offset % boundary + bytes > boundary)
          continue;
        const std::uint64_t start = *low + (offset + page - *low % page) % page;
        if (start > last)
          continue;
        const std::uint64_t count = (last - start) / page + 1;
        const std::uint64_t final_start = start + (count - 1) * page;
        // Only the last start of an offset can leave the window.
        const bool leaves = final_start + bytes > *high;
        if (count > (leaves ? 1U : 0U))
          add_starts(starts, start, leaves ? count - 1 : count,
                     window == windows.end() ? nullptr : &*window);
        if (leaves)
          starts.push_back({final_start, 1});
        total += count;
      }
    }
    if (total == 0)
      stop("NCL_TRAFFIC_ADDRESS", at,
           "The range holds no aligned start for the burst within a " + std::to_string(boundary) +
               "-byte boundary");
    for (const auto &start : starts) {
      const Rational share = rate * ratio(start.count, total);
      std::uint64_t address = start.address, left = bytes;
      bool head = true;
      std::vector<std::set<unsigned>> taken(shares.size());
      while (left != 0) {
        const auto w = std::ranges::find_if(windows, [&](const Axi4PacketWindow &x) {
          return address >= x.window.base && address - x.window.base < x.window.size;
        });
        std::ostringstream hex;
        hex << "0x" << std::hex << address;
        if (w == windows.end() || w->miss || (!read && w->refused))
          stop("NCL_TRAFFIC_ADDRESS", at,
               "The address " + hex.str() + " decodes to no target that takes the access");
        const auto group =
            w->stripe_groups.empty()
                ? w->group
                : w->stripe_groups[(address >> w->stripe_bits) % w->stripe_groups.size()];
        const auto [target, target_flow] = groups_.at(group);
        const auto &t = plan_.targets[target];
        if (read && t.write_only)
          stop("NCL_TRAFFIC_ADDRESS", at,
               "The address " + hex.str() + " decodes to the write-only target " + t.name);
        if (!full_axi_port(t.external_protocol) || w->exact || w->physical_words != 0)
          stop("NCL_TRAFFIC_UNSUPPORTED", at,
               "The address " + hex.str() + " decodes to the target " + t.name +
                   ". Only AXI4, AXI3 and AXI5 targets without read_side_effects are supported");
        const auto size = packet_bytes(*w, address, left, read);
        const auto reached = reaching_flows(plan_, plan_.sources[source].name, t.name, target_flow);
        for (unsigned c = 0; c < shares.size(); ++c) {
          if (shares[c].numerator == 0)
            continue;
          if (((reached >> c) & 1) == 0)
            stop("NCL_TRAFFIC_ADDRESS", at,
                 "The address " + hex.str() + " decodes to the target " + t.name +
                     ", which route class " + std::to_string(c) + " does not reach");
          auto &v = variant(index, source, group, c, read);
          taken[c].insert(static_cast<unsigned>(&v - m_.variants.data()));
          const Rational packets = share * shares[c];
          auto &slot = v.packets.try_emplace({static_cast<unsigned>(address % 128), size}, zero)
                           .first->second;
          slot += packets;
          if (head)
            v.starts += packets;
        }
        head = false;
        address += size;
        left -= size;
      }
      for (unsigned c = 0; c < shares.size(); ++c)
        if (!taken[c].empty())
          m_.bursts.try_emplace(std::vector<unsigned>(taken[c].begin(), taken[c].end()), zero)
              .first->second += share * shares[c];
    }
  }

  LoadModel &m_;
  const NetworkPlan &plan_;
  // The targets that merge narrow bursts into their words (upsize_targets).
  const std::set<std::string> merged_;
  std::string at_;
  std::map<std::string, unsigned> links_;
  std::vector<std::pair<unsigned, unsigned>> groups_;
  std::map<std::tuple<unsigned, unsigned, unsigned>, unsigned> variants_;
};

// The demand of one position: reads and writes apart, and by flow.
struct PositionDemand {
  Demand reads, writes;
  Rational useful;
  std::map<std::string, Demand> flows;
};
struct LinkDemand {
  std::vector<PositionDemand> sender, receiver;
  // The demand at the first sender position by the link that feeds it.
  std::map<std::string, Demand> inputs;
};
enum class PipeRate { Full, BypassableHalf, Half };
// A fixed half-rate pipe limits its position even if another pipe can bypass.
auto position_rates(const LinkPlan &link) {
  std::vector<PipeRate> sender(link.sender_words.size()), receiver(link.receiver_words.size());
  std::size_t s = 0, r = 0;
  for (const auto &stage : link.stages) {
    if (stage.kind == StageKind::Adapter)
      ++(stage.receiver ? r : s);
    else if (stage.kind == StageKind::Pipe && stage.pipe.slice == PipeSlice::Half) {
      auto &rate = (stage.receiver ? receiver : sender).at(stage.receiver ? r : s);
      rate = std::max(rate,
                      stage.pipe.bypass_port.empty() ? PipeRate::Half : PipeRate::BypassableHalf);
    }
  }
  return std::pair{std::move(sender), std::move(receiver)};
}
LoadValue position_capacity(const LoadModel &model, const std::string &domain, PipeRate rate) {
  const auto &period = model.periods.at(domain);
  if (!period)
    return unknown_value("The period of clock domain " + domain + " is not known");
  const auto full = per_second_of_ps / *period;
  if (rate == PipeRate::Full)
    return exact_value(full);
  const auto half = full / Rational{2, 1};
  if (rate == PipeRate::Half)
    return exact_value(half);
  return range_value(half, full, "The half-rate pipe has a bypass port");
}
CrossingLoad crossing_capacity(const LoadModel &model, const ClockCut &cut) {
  const auto &from = model.periods.at(cut.from_domain), &to = model.periods.at(cut.to_domain);
  CrossingLoad crossing;
  if (const auto *fifo = std::get_if<AsyncClockCut>(&cut.options)) {
    crossing.kind = "async";
    crossing.depth = fifo->depth.depth;
  } else if (const auto *related = std::get_if<RelatedClockCut>(&cut.options)) {
    crossing.kind = "related";
    crossing.depth = related->depth.depth;
  } else {
    crossing.kind = "edge_aligned";
  }
  if (!from || !to) {
    crossing.capacity = unknown_value("The period of clock domain " +
                                      (!from ? cut.from_domain : cut.to_domain) + " is not known");
  } else {
    const auto slower = per_second_of_ps / (less(*from, *to) ? *to : *from);
    // Each side can transfer at most one word per edge. The return of credits may limit this.
    crossing.capacity = crossing.depth == 0
                            ? exact_value(slower)
                            : range_value(std::nullopt, slower,
                                          "The rate depends on when the crossing returns credits");
  }
  return crossing;
}
const ClockCut *crossing_of(const NetworkPlan &plan, const LinkPlan &link) {
  if (link.from_domain == link.to_domain)
    return nullptr;
  const auto cut = std::ranges::find(plan.cuts, "cut/" + link.name, &ClockCut::name);
  return cut == plan.cuts.end() ? nullptr : &*cut;
}
std::pair<std::string, std::string> end_of(const NetworkPlan &plan, const std::string &object) {
  const auto slash = object.find('/');
  const auto kind = object.substr(0, slash), name = object.substr(slash + 1);
  if (kind == "source")
    return {name, "initiator"};
  if (kind == "target")
    return {name, "target"};
  return {plan.node(name).name, "switch"};
}
// Whether a known load is the larger peak: a higher upper bound, then a higher lower bound.
bool higher(const LoadValue &a, const LoadValue &b) {
  if (a.high != b.high)
    return !a.high || (b.high && less(*b.high, *a.high));
  return less(*b.low, *a.low);
}
// The largest of two loads. A known lower bound still applies if another load is unknown.
LoadValue widest(const LoadValue &a, const LoadValue &b) {
  const auto &low = !a.low || (b.low && less(*a.low, *b.low)) ? b.low : a.low;
  if (!low)
    return a;
  const auto high =
      a.high && b.high ? std::optional{less(*a.high, *b.high) ? *b.high : *a.high} : std::nullopt;
  const auto &reason = !a.high || (b.high && !higher(b, a)) ? a.reason : b.reason;
  return range_value(low, high, reason);
}
std::vector<LoadContributor> ordered(const std::map<std::string, Demand> &by_name) {
  std::vector<std::pair<std::string, Demand>> rows(by_name.begin(), by_name.end());
  std::ranges::stable_sort(rows, [](const auto &a, const auto &b) {
    if (!(a.second.high == b.second.high))
      return less(b.second.high, a.second.high);
    return less(b.second.low, a.second.low);
  });
  std::vector<LoadContributor> out;
  for (const auto &[name, demand] : rows)
    out.push_back({name, demand_value(demand, gaps_reason)});
  return out;
}
void link_rows(LoadModel &model, LoadReport &report) {
  const auto &plan = model.plan;
  std::vector<LinkDemand> demand(plan.links.size());
  for (unsigned i = 0; i < plan.links.size(); ++i) {
    demand[i].sender.resize(plan.links[i].sender_words.size());
    demand[i].receiver.resize(plan.links[i].receiver_words.size());
  }
  for (const auto &v : model.variants) {
    const auto &flow = model.traffic.flows[v.flow].name;
    for (const bool response : {false, true}) {
      std::map<unsigned, WordDemand> by_word;
      const auto at_word = [&](unsigned word) -> const WordDemand & {
        const auto known = by_word.find(word);
        return known != by_word.end()
                   ? known->second
                   : by_word.emplace(word, word_demand(v, response, word)).first->second;
      };
      const auto add = [&](PositionDemand &position, unsigned word) {
        const auto &d = at_word(word);
        (v.read ? position.reads : position.writes) += d.transfers;
        position.useful += d.useful;
        // A flow of rate zero is no contributor.
        if (d.transfers.high.numerator != 0)
          position.flows.try_emplace(flow, Demand{zero, zero}).first->second += d.transfers;
      };
      const auto &route = response ? v.response : v.request;
      for (std::size_t k = 0; k < route.size(); ++k) {
        const auto &link = plan.links[route[k]];
        auto &d = demand[route[k]];
        for (std::size_t p = 0; p < d.sender.size(); ++p)
          add(d.sender[p], link.sender_words[p]);
        for (std::size_t p = 0; p < d.receiver.size(); ++p)
          add(d.receiver[p], link.receiver_words[p]);
        if (const auto &in = at_word(link.sender_words.front()).transfers;
            k != 0 && in.high.numerator != 0)
          d.inputs.try_emplace(plan.links[route[k - 1]].name, Demand{zero, zero}).first->second +=
              in;
      }
    }
  }
  std::optional<LoadValue> peak;
  for (unsigned i = 0; i < plan.links.size(); ++i) {
    const auto &link = plan.links[i];
    const auto [from, from_kind] = end_of(plan, link.from);
    const auto [to, to_kind] = end_of(plan, link.to);
    LinkLoad row{link.name,
                 link.response ? "response" : "request",
                 link_carries(link),
                 from_kind == "switch" && to_kind == "switch" ? "switch_link" : "attachment",
                 from,
                 from_kind,
                 to,
                 to_kind,
                 {},
                 std::nullopt,
                 {},
                 {},
                 {}};
    const auto [sender_rates, receiver_rates] = position_rates(link);
    std::optional<LoadValue> worst;
    const auto take = [&](const LoadValue &load, const std::string &place) {
      if (load.low && (row.peak.empty() || higher(load, row.peak_load))) {
        row.peak_load = load;
        row.peak = place;
      }
      worst = worst ? widest(*worst, load) : load;
    };
    const auto side = [&](const std::vector<PositionDemand> &positions,
                          const std::vector<unsigned> &words, const std::vector<PipeRate> &rates,
                          const std::string &domain, const char *name) {
      for (unsigned p = 0; p < positions.size(); ++p) {
        const auto &d = positions[p];
        const Rational word{words[p], 1};
        Demand total = d.reads;
        total += d.writes;
        PositionLoad out;
        out.side = name;
        out.index = p;
        out.word_bytes = words[p];
        out.clock_domain = domain;
        out.half_rate = rates[p] != PipeRate::Full;
        out.transfers = demand_value(total, gaps_reason);
        out.read_transfers = demand_value(d.reads, gaps_reason);
        out.write_transfers = demand_value(d.writes, gaps_reason);
        out.useful_bytes = exact_value(d.useful);
        out.wasted_bytes = demand_value(
            {difference(total.low * word, d.useful), difference(total.high * word, d.useful)},
            gaps_reason);
        out.capacity = position_capacity(model, domain, rates[p]);
        out.byte_capacity = out.capacity.high
                                ? range_value(*out.capacity.low * word, *out.capacity.high * word,
                                              out.capacity.reason)
                                : out.capacity;
        out.load = ratio_value(out.transfers, out.capacity);
        out.contributors = ordered(d.flows);
        take(out.load, std::string(name) + "/" + std::to_string(p));
        row.positions.push_back(std::move(out));
      }
    };
    side(demand[i].sender, link.sender_words, sender_rates, link.from_domain, "sender");
    if (const auto *cut = crossing_of(plan, link)) {
      auto crossing = crossing_capacity(model, *cut);
      crossing.load = ratio_value(row.positions.back().transfers, crossing.capacity);
      take(crossing.load, "crossing");
      row.crossing = std::move(crossing);
    }
    side(demand[i].receiver, link.receiver_words, receiver_rates, link.to_domain, "receiver");
    row.load = worst.value_or(exact_value(zero));
    if (row.load.low && (report.peak_link.empty() || higher(row.load, report.peak_link_load))) {
      report.peak_link = row.link;
      report.peak_link_load = row.load;
      report.peak_position = row.peak;
      report.peak_position_load = row.peak_load;
    }
    peak = peak ? widest(*peak, row.load) : row.load;
    if (from_kind == "switch") {
      Demand total{zero, zero};
      for (const auto &[name, d] : demand[i].inputs)
        total += d;
      report.outputs.push_back({row.graph, from, link.name, demand[i].inputs.size() > 1,
                                demand_value(total, gaps_reason), ordered(demand[i].inputs)});
    }
    report.links.push_back(std::move(row));
  }
  report.peak_load = peak && peak->low ? *peak : unknown_value("No link has a known capacity");
}
void flow_rows(const LoadModel &model, LoadReport &report) {
  for (unsigned i = 0; i < model.traffic.flows.size(); ++i) {
    const auto &flow = model.traffic.flows[i];
    Rational starts = zero, packets = zero;
    for (const auto &v : model.variants)
      if (v.flow == i) {
        starts += v.starts;
        for (const auto &[key, rate] : v.packets)
          packets += rate;
      }
    report.flows.push_back(
        {flow.name, flow.initiator, flow.direction == TrafficDirection::Read ? "read" : "write",
         exact_value(starts), exact_value(starts * Rational{flow.bytes, 1}), exact_value(packets)});
  }
  // In name order, so that the order of the flows in the matrix changes no text.
  std::ranges::sort(report.flows, {}, &FlowLoad::name);
}
} // namespace

WordDemand word_demand(const LoadVariant &variant, bool response, unsigned word) {
  WordDemand out{{zero, zero}, zero};
  for (const auto &[key, rate] : variant.packets) {
    const auto [offset, bytes] = key;
    // A packet with data fills each word it reaches. One without data is one transfer.
    const bool data = variant.read == response;
    Rational low{data ? transfers_of(offset, bytes, word) : 1, 1}, high = low;
    // A target wider than the initiator answers each initiator beat with its own transfer, and
    // the write beats to a target that does not merge them travel alone. No link gathers these
    // beats, and a narrower word splits each of them.
    const bool apart = response ? variant.source_word < variant.target_word : !variant.writes_join;
    if (data && apart) {
      low = high = Rational{bytes / std::min(variant.source_word, word), 1};
    } else if (data && response && !variant.contiguous && variant.target_word < word) {
      // Gaps can end a transfer after each target word, where a link gathers target words.
      high = Rational{transfers_of(offset, bytes, variant.target_word), 1};
    }
    out.transfers += Demand{rate * low, rate * high};
    if (data)
      out.useful += rate * Rational{bytes, 1};
  }
  return out;
}
const char *link_carries(const LinkPlan &link) {
  if (link.name.starts_with(graph_scope(link.response, Carried::Reads)) ||
      (link.split && link.read_lane))
    return "reads";
  if (link.name.starts_with(graph_scope(link.response, Carried::Writes)) ||
      (link.split && !link.read_lane))
    return "writes";
  return "both";
}
LoadValue exact_value(const Rational &value) { return {LoadStatus::Exact, value, value, {}}; }
LoadValue demand_value(const Demand &demand, const char *reason) {
  return range_value(demand.low, demand.high, reason);
}
LoadValue range_value(std::optional<Rational> low, std::optional<Rational> high,
                      std::string reason) {
  if (low && low == high)
    return exact_value(*low);
  return {LoadStatus::Bounded, low, high, std::move(reason)};
}
LoadValue unknown_value(std::string reason) {
  return {LoadStatus::Unknown, std::nullopt, std::nullopt, std::move(reason)};
}
LoadValue ratio_value(const LoadValue &demand, const LoadValue &capacity) {
  if (demand.high->numerator == 0)
    return exact_value(zero);
  if (!capacity.high)
    return unknown_value(capacity.reason);
  return range_value(*demand.low / *capacity.high,
                     capacity.low ? std::optional{*demand.high / *capacity.low} : std::nullopt,
                     capacity.reason.empty() ? demand.reason : capacity.reason);
}
LoadValue link_capacity(const LoadModel &model, const LinkPlan &link) {
  const auto [sender, receiver] = position_rates(link);
  std::vector<LoadValue> all;
  std::ranges::transform(sender, std::back_inserter(all), [&](PipeRate rate) {
    return position_capacity(model, link.from_domain, rate);
  });
  std::ranges::transform(receiver, std::back_inserter(all), [&](PipeRate rate) {
    return position_capacity(model, link.to_domain, rate);
  });
  if (const auto *cut = crossing_of(model.plan, link))
    all.push_back(crossing_capacity(model, *cut).capacity);
  if (const auto unknown = std::ranges::find(all, LoadStatus::Unknown, &LoadValue::status);
      unknown != all.end())
    return *unknown;
  const auto high = std::ranges::min_element(
      all, [](const auto &a, const auto &b) { return less(*a.high, *b.high); });
  const auto low = std::ranges::min_element(all, [](const auto &a, const auto &b) {
    return a.low != b.low && (!a.low || (b.low && less(*a.low, *b.low)));
  });
  return range_value(low->low, high->high, low->reason.empty() ? high->reason : low->reason);
}
} // namespace nocloom::detail

namespace nocloom {
Result<LoadReport> link_loads(const Plan &plan, const TrafficMatrix &traffic,
                              const SourceMap *sources) {
  using Out = Result<LoadReport>;
  if (!plan.data_)
    return Out::failure(detail::error("NCL_INTERNAL_PLAN", "plan", "Plan has been moved from"));
  detail::LoadModel model{*plan.data_, *plan.definition_, traffic, {}, {}, {}, {}, {}};
  LoadReport report;
  report.module = "nocloom_" + plan.data_->name;
  try {
    detail::Expansion(model).run();
    if (model.problems.empty()) {
      model.field = "flows";
      detail::flow_rows(model, report);
      detail::link_rows(model, report);
      detail::resource_loads(model, report);
    }
  } catch (const detail::RationalRange &) {
    model.problems.push_back(
        detail::error("NCL_TRAFFIC_RANGE", model.field, "A value does not fit a 128-bit fraction"));
  } catch (const std::logic_error &e) {
    return Out::failure(
        detail::error("NCL_INTERNAL_PLAN", "flows", std::string("Link load fault: ") + e.what()));
  }
  if (!model.problems.empty())
    return Out::failure(detail::locate(std::move(model.problems), sources));
  return Out::success(std::move(report));
}
} // namespace nocloom
