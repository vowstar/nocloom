#include "network_plan_profiles.hpp"
#include "capability.hpp"
#include "diagnostic.hpp"
#include "link_parity.hpp"
#include "piece_count.hpp"
#include "shareable.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <functional>
#include <iterator>
#include <map>
#include <numeric>
#include <ranges>
#include <set>
#include <string>
#include <tuple>

namespace nocloom::detail {
namespace {
std::optional<unsigned> source_index(const NetworkPlan &plan, std::string_view source) {
  const auto at = std::ranges::lower_bound(plan.sources, source, {}, &SourcePlan::name);
  if (at == plan.sources.end() || at->name != source)
    return std::nullopt;
  return static_cast<unsigned>(at - plan.sources.begin());
}
std::optional<unsigned> target_position(const NetworkPlan &plan, std::string_view target) {
  const auto at = std::ranges::lower_bound(plan.targets, target, {}, &TargetPlan::name);
  if (at == plan.targets.end() || at->name != target)
    return std::nullopt;
  return static_cast<unsigned>(at - plan.targets.begin());
}
} // namespace
bool admits_target(const SourcePlan &source, const TargetPlan &target) {
  const bool v12 = source.axi5 && (source.axi5->untranslated == Axi5Untranslated::V1 ||
                                   source.axi5->untranslated == Axi5Untranslated::V2);
  if (v12 && !source.translation_target)
    return target.axi5 && target.axi5->untranslated != Axi5Untranslated::None;
  return true;
}
bool reaches(const NetworkPlan &plan, const std::string &source, const std::string &target) {
  const auto si = source_index(plan, source);
  const auto ti = target_position(plan, target);
  if (!si || !ti)
    return false;
  return plan.route_index.reaching[*si][*ti].reached;
}
std::uint64_t all_flows(const SourcePlan &source) {
  return (std::uint64_t{1} << std::max<std::size_t>(1, source.flows.size())) - 1;
}
std::uint64_t reaching_flows(const NetworkPlan &plan, const std::string &source,
                             const std::string &target, unsigned target_path) {
  const auto si = source_index(plan, source);
  const auto ti = target_position(plan, target);
  if (!si || !ti)
    return 0;
  const auto &reached = plan.route_index.reaching[*si][*ti];
  return target_path < reached.flows.size() ? reached.flows[target_path] : 0;
}
std::uint64_t stripe_reaches(const NetworkPlan &plan, const std::string &source,
                             const StripePlan &stripe) {
  const auto &m = stripe.members.front();
  return reaching_flows(plan, source, plan.targets[m.target].name, m.flow);
}
namespace {
AddressWindow stripe_miss_window(const TargetStripePlan &ts) {
  return stripe_first_window(ts.window.base, ts.stripe_bytes, ts.member_index);
}
// Number of distinct (target, target_flow) destinations a source reaches.
unsigned reached_destination_count(const NetworkPlan &plan, unsigned si) {
  return std::transform_reduce(plan.route_index.reaching[si].begin(),
                               plan.route_index.reaching[si].end(), 0U, std::plus<>{},
                               [](const auto &reached) {
                                 return static_cast<unsigned>(std::ranges::count_if(
                                     reached.flows, [](std::uint64_t mask) { return mask != 0; }));
                               });
}
} // namespace
// The boundary of a target's protocol: AXI min(4 KiB, local space), AHB min(1 KiB, local space),
// APB and AXI4-Lite the local space.
static std::uint64_t protocol_boundary(const TargetPlan &t) {
  const std::uint64_t space = std::uint64_t{1} << t.local_bits;
  return t.protocol == Protocol::Axi4      ? std::min<std::uint64_t>(4096, space)
         : t.protocol == Protocol::AhbLite ? std::min<std::uint64_t>(1024, space)
                                           : space;
}
// The naturally aligned power-of-two blocks of a window: a target mapping of one base and mask.
std::vector<AddressWindow> aligned_blocks(const AddressWindow &window) {
  std::vector<AddressWindow> blocks;
  for (auto at = window.base, end = at + window.size; at < end; at += blocks.back().size) {
    auto size = std::bit_floor(end - at);
    if (at)
      size = std::min(size, at & (~at + 1));
    blocks.push_back({at, size});
  }
  return blocks;
}
// Decode misses use the smallest reached aligned block, then its lowest global address.
std::optional<DecodeEntry> select_default_mapping(std::span<const DecodeEntry> mappings,
                                                  unsigned address_bits) {
  using Key = std::tuple<std::uint64_t, std::uint64_t, unsigned>;
  std::optional<std::pair<Key, DecodeEntry>> best;
  for (const auto &m : mappings)
    for (const auto &[at, size] : aligned_blocks(m.route))
      if (address_bits >= 64 || at >> address_bits == 0) {
        const Key key{size, at, m.target};
        if (!best || key < best->first)
          best = {key, m};
      }
  return best ? std::optional{best->second} : std::nullopt;
}
void append_live_blocks(std::vector<LiveBlock> &out, const AddressWindow &mapping_window,
                        std::span<const AddressWindow> live_routes, std::uint64_t plane_offset,
                        unsigned target, unsigned mapping) {
  if (live_routes.empty())
    return;
  const AddressWindow global{mapping_window.base - plane_offset, mapping_window.size};
  for (const auto &b : aligned_blocks(global)) {
    std::optional<std::uint64_t> live_lo;
    const auto b_end = b.base + b.size;
    for (const auto &r : live_routes) {
      const auto r_base = r.base - plane_offset;
      const auto r_end = r_base + r.size;
      if (r_base < b_end && r_end > b.base) {
        const auto lo = std::max(b.base, r_base);
        live_lo = live_lo ? std::min(*live_lo, lo) : lo;
      }
    }
    if (live_lo)
      out.push_back({DecodeEntry{b, target, mapping}, *live_lo});
  }
}
static std::optional<DecodeEntry> select_live_default(std::span<const LiveBlock> blocks,
                                                      unsigned address_bits) {
  using Key = std::tuple<std::uint64_t, std::uint64_t, unsigned>;
  std::optional<std::pair<Key, DecodeEntry>> best;
  for (const auto &b : blocks)
    if (address_bits >= 64 || b.live_base >> address_bits == 0) {
      const Key key{b.entry.route.size, b.entry.route.base, b.entry.target};
      if (!best || key < best->first)
        best = {key, b.entry};
    }
  return best ? std::optional{best->second} : std::nullopt;
}
std::optional<AutoDefaultChoice> select_auto_default(std::span<const LiveBlock> ordinary_candidates,
                                                     std::span<const DecodeEntry> stripe_candidates,
                                                     unsigned source_address_bits) {
  if (const auto best = select_live_default(ordinary_candidates, source_address_bits))
    return AutoDefaultChoice{best->target, best->mapping, false};
  if (!stripe_candidates.empty())
    if (const auto best = select_default_mapping(stripe_candidates, source_address_bits))
      return AutoDefaultChoice{best->target, best->mapping, true};
  if (source_address_bits < 64) {
    if (const auto best = select_live_default(ordinary_candidates, 64))
      return AutoDefaultChoice{best->target, best->mapping, false};
    if (!stripe_candidates.empty())
      if (const auto best = select_default_mapping(stripe_candidates, 64))
        return AutoDefaultChoice{best->target, best->mapping, true};
  }
  return std::nullopt;
}

// A whole burst can complete at its source when the admission window cannot hold a hole.
// A local response uses the issue stage, and the error logger observes packets at the target.
static bool can_answer_miss_locally(const NetworkPlan &plan, unsigned index) {
  const auto &source = plan.sources[index];
  // Shaped requests use the network packet admission and completion events for accounting.
  if (source.default_target || source.engine_slots != 1 || source.qos.shaper ||
      plan.observes_miss_address || !plan.address_selectors.empty())
    return false;
  if (std::ranges::any_of(plan.stripes, [&](const StripePlan &s) {
        return stripe_reaches(plan, source.name, s) &&
               (s.window.base % 4096 || s.window.size % 4096);
      }))
    return false;
  return std::ranges::none_of(plan.targets, [&](const TargetPlan &target) {
    return std::ranges::any_of(target.mappings, [&](const MappingPlan &mapping) {
      return reaching_flows(plan, source.name, target.name, mapping.flow) &&
             std::ranges::any_of(mapping.routes, [](const AddressWindow &window) {
               return window.base % 4096 || window.size % 4096;
             });
    });
  });
}

// The error-log steering block and kept-bits mask for a routed miss. A source reaching only one
// (target, flow) destination needs no address bits to steer it and keeps all of its address.
// Otherwise choose the smallest naturally aligned power-of-two block inside the candidate live
// windows (below source.address_bits first, then full-width fallback), preserving any mode plane
// offset.
static std::pair<std::uint64_t, std::uint64_t>
miss_kept_block(const NetworkPlan &plan, unsigned si, std::span<const AddressWindow> windows,
                unsigned plane) {
  if (reached_destination_count(plan, si) == 1)
    return {0, ~std::uint64_t{0}};
  const std::uint64_t plane_offset = std::uint64_t{plane} << plan.plane_shift;
  std::vector<AddressWindow> all;
  for (const auto &w : windows)
    std::ranges::copy(aligned_blocks({w.base - plane_offset, w.size}), std::back_inserter(all));
  const unsigned bits = plan.sources[si].address_bits;
  const auto pick_min = [](const std::vector<AddressWindow> &blocks) -> const AddressWindow * {
    if (blocks.empty())
      return nullptr;
    return &*std::ranges::min_element(
        blocks, {}, [](const AddressWindow &b) { return std::pair{b.size, b.base}; });
  };
  std::vector<AddressWindow> in_range;
  std::ranges::copy_if(all, std::back_inserter(in_range), [bits](const AddressWindow &b) {
    return bits >= 64 || b.base >> bits == 0;
  });
  const auto *best = !in_range.empty() ? pick_min(in_range) : pick_min(all);
  if (!best)
    return {windows.empty() ? 0 : windows.front().base, 0};
  return {best->base + plane_offset, best->size - 1};
}

SourceMissPlan plan_source_miss(const NetworkPlan &plan, unsigned index) {
  const auto &source = plan.sources[index];
  if (can_answer_miss_locally(plan, index))
    return SourceMissPlan{.local = true, .route = std::nullopt};

  std::optional<AutoDefaultChoice> chosen;
  if (source.default_target) {
    const unsigned ti = plan.target_index(*source.default_target);
    const auto &tp = plan.targets[ti];
    const auto named_ordinary = [&](unsigned max_bits) -> std::optional<std::size_t> {
      std::optional<std::size_t> best;
      const auto key = [&](const MappingPlan &m) {
        return std::tuple_cat(
            std::pair{m.window.size, m.window.base - (std::uint64_t{m.plane} << plan.plane_shift)},
            std::tie(m.when));
      };
      for (std::size_t m = 0; m < tp.mappings.size(); ++m) {
        const auto &mp = tp.mappings[m];
        if (mp.routes.empty() || !reaching_flows(plan, source.name, tp.name, mp.flow))
          continue;
        const std::uint64_t plane_offset = std::uint64_t{mp.plane} << plan.plane_shift;
        const bool in_range =
            max_bits >= 64 || std::ranges::any_of(mp.routes, [&](const AddressWindow &r) {
              return (r.base - plane_offset) >> max_bits == 0;
            });
        if (in_range && (!best || key(mp) < key(tp.mappings[*best])))
          best = m;
      }
      return best;
    };
    const auto named_stripe = [&](unsigned max_bits) -> std::optional<std::size_t> {
      std::vector<DecodeEntry> candidates;
      for (unsigned s = 0; s < tp.stripes.size(); ++s)
        if (reaching_flows(plan, source.name, tp.name, tp.stripes[s].flow))
          candidates.push_back({stripe_miss_window(tp.stripes[s]), ti, s});
      const auto best = select_default_mapping(candidates, max_bits);
      return best ? std::optional<std::size_t>{best->mapping} : std::nullopt;
    };
    if (const auto m = named_ordinary(source.address_bits))
      chosen = AutoDefaultChoice{ti, *m, false};
    else if (const auto s = named_stripe(source.address_bits))
      chosen = AutoDefaultChoice{ti, *s, true};
    else if (source.address_bits < 64) {
      if (const auto m = named_ordinary(64))
        chosen = AutoDefaultChoice{ti, *m, false};
      else if (const auto s = named_stripe(64))
        chosen = AutoDefaultChoice{ti, *s, true};
    }
  } else {
    std::vector<LiveBlock> ordinary;
    for (const auto &pair : plan.pairs)
      if (pair.source == index)
        for (unsigned m = 0; m < plan.targets[pair.target].mappings.size(); ++m) {
          const auto &t = plan.targets[pair.target];
          const auto &mp = t.mappings[m];
          if (mp.routes.empty() || !reaching_flows(plan, source.name, t.name, mp.flow))
            continue;
          append_live_blocks(ordinary, mp.window, mp.routes,
                             std::uint64_t{mp.plane} << plan.plane_shift, pair.target, m);
        }
    // Equal physical blocks of one target retain their condition order for decode misses.
    if (plan.plane_bits)
      std::ranges::stable_sort(ordinary, {}, [&](const LiveBlock &b) -> const auto & {
        return plan.targets[b.entry.target].mappings[b.entry.mapping].when;
      });
    std::vector<DecodeEntry> stripes;
    if (!plan.stripes.empty()) {
      for (const auto &pair : plan.pairs)
        if (pair.source == index) {
          const auto &t = plan.targets[pair.target];
          for (unsigned s = 0; s < t.stripes.size(); ++s)
            if (reaching_flows(plan, source.name, t.name, t.stripes[s].flow))
              stripes.push_back({stripe_miss_window(t.stripes[s]), pair.target, s});
        }
    }
    chosen = select_auto_default(ordinary, stripes, source.address_bits);
  }
  if (!chosen)
    return SourceMissPlan{.local = false, .route = std::nullopt};

  const auto &tp = plan.targets[chosen->target];
  const unsigned flow =
      chosen->stripe ? tp.stripes[chosen->entry].flow : tp.mappings[chosen->entry].flow;
  const auto flows = reaching_flows(plan, source.name, tp.name, flow);
  if (!flows)
    return SourceMissPlan{.local = false, .route = std::nullopt};

  AddressWindow window{};
  unsigned plane = 0;
  std::pair<std::uint64_t, std::uint64_t> kept{};
  if (chosen->stripe) {
    window = stripe_miss_window(tp.stripes[chosen->entry]);
    const std::array single{window};
    kept = miss_kept_block(plan, index, single, 0);
  } else {
    auto mapped = tp.mappings | std::views::filter([&](const MappingPlan &m) {
                    return (tp.flows == 1 || m.flow == flow) && !m.routes.empty();
                  });
    const auto it = std::ranges::min_element(
        mapped, {}, [](const MappingPlan &m) { return std::tie(m.when, m.routes.front().base); });
    if (it == mapped.end())
      return SourceMissPlan{.local = false, .route = std::nullopt};
    window = it->routes.front();
    plane = it->plane;
    if (!source.default_target) {
      const auto &winner = tp.mappings[chosen->entry];
      kept = miss_kept_block(plan, index, winner.routes, winner.plane);
      if (kept.second != ~std::uint64_t{0} &&
          ((window.base & kept.second) != 0 || kept.second >= window.size)) {
        window = winner.routes.front();
        plane = winner.plane;
      }
    } else {
      const std::array single{window};
      kept = miss_kept_block(plan, index, single, plane);
    }
  }
  return SourceMissPlan{.local = false,
                        .route =
                            MissRoute{chosen->target, window, flow,
                                      static_cast<unsigned>(std::countr_zero(flows)), chosen->entry,
                                      chosen->stripe, plane, kept.first, kept.second}};
}

bool local_decode_miss(const NetworkPlan &plan, unsigned index) {
  return plan.route_index.miss_plans[index].local;
}
// log2 of a count, rounded up: the bits of a number below it.
static unsigned number_bits(std::uint64_t count) {
  return count < 2 ? 0U : static_cast<unsigned>(std::bit_width(count - 1));
}
// Name order gives every endpoint a contiguous interval without padding.
static unsigned index_flows(const std::map<std::string, unsigned> &flows,
                            std::map<std::string, unsigned> &numbers) {
  unsigned next = 0;
  for (const auto &[name, count] : flows) {
    numbers[name] = next;
    next += count;
  }
  return next;
}
// The aligned blocks of a mapping a source decodes, at the mapping's own address: a block above the
// source's address space is none of its windows.
static std::vector<AddressWindow> source_blocks(const NetworkPlan &plan, const MappingPlan &m,
                                                unsigned source_bits) {
  auto blocks =
      aligned_blocks({m.window.base - (std::uint64_t{m.plane} << plan.plane_shift), m.window.size});
  std::erase_if(blocks, [&](const AddressWindow &b) { return b.base >> source_bits != 0; });
  return blocks;
}
// Keep the entry numbers of the declared blocks, but decode only the intervals they own.
static std::vector<ObservedBlock> observed_blocks(const NetworkPlan &plan, unsigned si, unsigned ti,
                                                  const std::vector<AddressWindow> &entries,
                                                  const std::vector<unsigned> &reachable,
                                                  bool overlaps) {
  const auto &mappings = plan.targets[ti].mappings;
  std::vector<ObservedBlock> blocks;
  if (!overlaps) {
    std::ranges::transform(reachable, std::back_inserter(blocks), [&](unsigned idx) {
      return ObservedBlock{entries[idx].base, entries[idx].size, idx};
    });
    return blocks;
  }
  const auto space = std::uint64_t{1} << plan.sources[si].address_bits;
  for (const auto &m : mappings) {
    if (!plan.route_index.reaching[si][ti].flows[m.flow])
      continue;
    const auto declared = source_blocks(plan, m, plan.sources[si].address_bits);
    for (const auto idx : reachable) {
      const auto &entry = entries[idx];
      if (std::ranges::find(declared, entry) == declared.end())
        continue;
      for (const auto &route : m.routes) {
        const auto lo = std::max(entry.base, route.base);
        const auto hi = std::min({entry.base + entry.size, route.base + route.size, space});
        if (lo < hi)
          std::ranges::transform(aligned_blocks({lo, hi - lo}), std::back_inserter(blocks),
                                 [&](const AddressWindow &block) {
                                   return ObservedBlock{block.base, block.size, idx};
                                 });
      }
    }
  }
  std::set<unsigned> stripe_seen;
  for (const auto &ts : plan.targets[ti].stripes) {
    if (!plan.route_index.reaching[si][ti].flows[ts.flow])
      continue;
    auto declared = aligned_blocks(ts.window);
    std::erase_if(declared, [&](const AddressWindow &b) {
      return b.base >> plan.sources[si].address_bits != 0;
    });
    for (const auto idx : reachable) {
      if (stripe_seen.contains(idx))
        continue;
      const auto &entry = entries[idx];
      if (std::ranges::find(declared, entry) == declared.end())
        continue;
      stripe_seen.insert(idx);
      const auto hi = std::min(entry.base + entry.size, space);
      if (entry.base < hi)
        std::ranges::transform(
            aligned_blocks({entry.base, hi - entry.base}), std::back_inserter(blocks),
            [&](const AddressWindow &block) { return ObservedBlock{block.base, block.size, idx}; });
    }
  }
  return blocks;
}
// The base-sorted blocks must cover the space without a gap between visible blocks.
static bool leaves_hole(const std::vector<WindowBlock> &blocks, unsigned bits,
                        const auto &visible) {
  const auto top = std::uint64_t{1} << bits;
  std::uint64_t reached = 0;
  for (std::size_t i = 0; i < blocks.size() && reached < top; ++i)
    if (visible(i)) {
      const auto &w = blocks[i].window;
      if (w.base > reached)
        break;
      reached = std::max(reached, w.base + w.size);
    }
  return reached < top;
}

// Equal conditions always show or hide the same blocks, so one state bit represents them all.
AddressHoles address_gaps(std::vector<WindowBlock> blocks, unsigned bits, WindowQuery query) {
  std::ranges::sort(blocks, {}, [](const WindowBlock &b) { return b.window.base; });
  const bool presence_only = query == WindowQuery::Presence;
  if (presence_only) {
    if (!leaves_hole(blocks, bits,
                     [&](auto i) { return !(blocks[i].required | blocks[i].excluded); }))
      return {};
    // The all-false assignment often supplies a witness without building any states.
    if (leaves_hole(blocks, bits, [&](auto i) { return !blocks[i].required; }))
      return {1};
  }
  if (blocks.empty())
    return {};
  using Condition = std::pair<std::uint32_t, std::uint32_t>;
  std::map<Condition, std::size_t> indices;
  std::vector<std::size_t> block_conditions;
  block_conditions.reserve(blocks.size());
  std::uint32_t flags = 0;
  for (const auto &block : blocks) {
    const auto [it, fresh] = indices.try_emplace({block.required, block.excluded}, indices.size());
    block_conditions.push_back(it->second);
    if (fresh && !(block.required & block.excluded))
      flags |= block.required | block.excluded;
  }
  std::vector<bool> possible(indices.size(), true);
  for (const auto &[condition, index] : indices)
    if (condition.first & condition.second)
      possible[index] = false;

  // For F selectors, C conditions, B blocks and at most S states per step, worst-case time
  // is O(B log B + F S C log(S + 1) + S B), with O(B + C) storage and O(S C) packed bits.
  constexpr std::size_t state_limit = 65536;
  constexpr std::size_t packed_bits_limit = 32 * 1024 * 1024 * 8;
  const auto limit =
      presence_only ? std::min(state_limit, packed_bits_limit / possible.size()) : state_limit;
  // A conservative hole reserves one more region value for a single-target miss, at most one
  // more bit. It cannot alias or omit a reported block. The observer keeps enough address bits.
  constexpr AddressHoles conservative_hole{1, false};
  if (!limit)
    return conservative_hole;
  std::set<std::vector<bool>> states;
  states.insert(std::move(possible));
  while (flags) {
    const auto bit = std::uint32_t{1} << std::countr_zero(flags);
    flags &= ~bit;
    std::array<std::vector<std::size_t>, 2> hidden;
    for (const auto &[condition, index] : indices) {
      if (condition.first & bit)
        hidden[0].push_back(index);
      if (condition.second & bit)
        hidden[1].push_back(index);
    }

    // Each bit still set has met every condition term processed so far.
    std::set<std::vector<bool>> next;
    for (const auto &state : states)
      for (const auto &hides : hidden) {
        auto child = state;
        for (const auto index : hides)
          child[index] = false;
        next.insert(std::move(child));
        if (next.size() > limit)
          return conservative_hole;
      }
    states.swap(next);
  }

  const auto has_hole = [&](const auto &state) {
    return leaves_hole(blocks, bits, [&](auto i) { return state[block_conditions[i]]; });
  };
  if (presence_only)
    return {static_cast<unsigned>(std::ranges::any_of(states, has_hole))};
  return {static_cast<unsigned>(std::ranges::count_if(states, has_hole))};
}

static std::uint32_t selector_bit(const NetworkPlan &plan, const std::string &name) {
  const auto at = std::ranges::find(plan.address_selectors, name, &AddressSelector::name);
  return std::uint32_t{1} << (at - plan.address_selectors.begin());
}

static AddressHoles address_gaps(const NetworkPlan &plan,
                                 const std::vector<const MappingPlan *> &mappings, unsigned bits,
                                 WindowQuery query, std::vector<WindowBlock> blocks = {}) {
  for (const auto *m : mappings) {
    std::uint32_t required = 0, excluded = 0;
    for (const auto &[flag, value] : m->when)
      (value ? required : excluded) |= selector_bit(plan, flag);
    std::ranges::transform(
        source_blocks(plan, *m, bits), std::back_inserter(blocks),
        [&](const AddressWindow &block) { return WindowBlock{block, required, excluded}; });
  }
  return address_gaps(std::move(blocks), bits, query);
}

static TargetIdNumbering derive_target_ids(const NetworkPlan &plan) {
  TargetIdNumbering out;
  const bool wide_selectors = plan.address_selectors.size() > 16;
  for (unsigned si = 0; si < plan.sources.size(); ++si) {
    const auto &source = plan.sources[si];
    std::uint64_t used_flows = 0;
    std::map<std::pair<unsigned, unsigned>, std::vector<const MappingPlan *>> domains;
    for (unsigned ti = 0; ti < plan.targets.size(); ++ti) {
      const auto &target = plan.targets[ti];
      const auto &reach = plan.route_index.reaching[si][ti];
      if (!reach.reached)
        continue;
      for (unsigned g = 0; g < reach.flows.size(); ++g) {
        used_flows |= reach.flows[g];
        if (reach.flows[g])
          out.target_paths[target.name] = std::max(out.target_paths[target.name], g + 1);
      }
      if (wide_selectors)
        for (const auto &mapping : target.mappings)
          if (reach.flows[mapping.flow])
            domains[{ti, mapping.flow}].push_back(&mapping);
    }
    if (!used_flows)
      continue;
    out.source_paths[source.name] = static_cast<unsigned>(std::bit_width(used_flows));
    out.sequence_bits = std::max(out.sequence_bits, source.ahb ? 0U : source.id_bits.value_or(0));
    out.direction_bits = std::max(out.direction_bits, source.apb ? 0U : 1U);
    if (wide_selectors) {
      AddressHoles source_holes;
      for (unsigned f = 0; f < out.source_paths.at(source.name); ++f) {
        if (!(used_flows & (std::uint64_t{1} << f)))
          continue;
        std::vector<const MappingPlan *> visible;
        for (const auto &[domain, mappings] : domains) {
          const auto [ti, g] = domain;
          if (!((plan.route_index.reaching[si][ti].flows[g] >> f) & 1))
            continue;
          visible.insert(visible.end(), mappings.begin(), mappings.end());
        }
        std::vector<WindowBlock> stripes;
        for (const auto &s : plan.stripes)
          if ((stripe_reaches(plan, source.name, s) >> f) & 1U)
            stripes.push_back({s.window, 0, 0});
        const auto holes = address_gaps(plan, visible, source.address_bits, WindowQuery::Presence,
                                        std::move(stripes));
        if (holes.count)
          source_holes = holes;
        if (source_holes.count && source_holes.exact)
          break;
      }
      out.source_holes.emplace(source.name, source_holes);
    }
  }
  out.initiator_bits = number_bits(index_flows(out.source_paths, out.initiators));
  out.target_bits = number_bits(index_flows(out.target_paths, out.targets));
  return out;
}
// The routing windows of the target flows a source reaches.
static std::vector<AddressWindow> reached_windows_of(const NetworkPlan &plan, unsigned si) {
  std::vector<AddressWindow> out;
  const auto &source = plan.sources[si];
  for (const auto &target : plan.targets)
    if (admits_target(source, target))
      for (const auto &mapping : target.mappings)
        if (reaching_flows(plan, source.name, target.name, mapping.flow))
          std::ranges::copy(mapping.routes, std::back_inserter(out));
  return out;
}
// A packet's length field holds the longest burst of a source's word.
unsigned record_last_offset_bits(const NetworkPlan &plan) {
  unsigned bits = 2;
  for (const auto &source : plan.sources)
    if (source.axi_len_bits)
      bits = std::max(bits, source.axi_len_bits.value_or(0) +
                                static_cast<unsigned>(std::countr_zero(source.engine_bits / 8)));
  return bits;
}
// Transfer only the fields present in the stored record.
static ErrorLogPlan plan_parity_log(const NetworkPlan &plan, const ErrorLogRequest &request) {
  ErrorLogPlan out;
  out.log_bank = plan.target_index(request.log_bank);
  auto &logger = out.logger;
  logger.name = request.name;
  logger.excluded_classes = request.excluded_classes;
  logger.pass_all = request.pass_all;
  for (const auto &next : request.chain)
    logger.chain.push_back({next.excluded_classes, {}, {}, next.pass_all});
  std::set<std::string> domains;
  unsigned checkers = 0, lanes = 1;
  for (const auto &link : plan.links) {
    const auto check = [&](const std::string &domain, unsigned word) {
      domains.insert(domain);
      ++checkers;
      if (plan.link_parity.payload)
        lanes = std::max(lanes, word / parity_lane_bytes);
    };
    for (const auto &stage : link.stages)
      if (stage.kind == StageKind::Adapter)
        check(stage.domain, stage.serializer ? stage.wide_bytes : stage.narrow_bytes);
    check(link.to_domain, link.to_bytes);
  }
  out.parity_domains.assign(domains.begin(), domains.end());
  logger.targets = static_cast<unsigned>(out.parity_domains.size());
  logger.shape.class_bits = parity_class_bits;
  logger.shape.checker_bits = std::max(1U, static_cast<unsigned>(std::bit_width(checkers - 1)));
  logger.shape.parity_group_bits = lanes;
  return out;
}

Result<ErrorLogPlan> plan_error_log(const NetworkPlan &plan, const ErrorLogRequest &request,
                                    std::size_t log_index) {
  if (request.watch_parity)
    return Result<ErrorLogPlan>::success(plan_parity_log(plan, request));
  constexpr unsigned least_address_bits = 8;
  const auto length_bits = record_last_offset_bits(plan);
  ErrorLogPlan out;
  out.logger.name = request.name;
  out.logger.targets = static_cast<unsigned>(request.targets.size());
  out.logger.excluded_classes = request.excluded_classes;
  out.log_bank = plan.target_index(request.log_bank);
  out.whole_record = request.whole_record;
  out.target_address_bits = request.target_address_bits;
  if (request.target_address_bits && *request.target_address_bits > plan.address_bits)
    return Result<ErrorLogPlan>::failure(
        error("NCL_UNSUPPORTED_TOPOLOGY",
              "error_logging.logs[" + std::to_string(log_index) + "].target_address_bits",
              "target_address_bits must be between 0 and address_width"));
  const auto query =
      plan.address_selectors.size() > 16 ? WindowQuery::Presence : WindowQuery::Count;
  // Number only the endpoints observed by this log, each side from 0 in ascending name order.
  std::set<unsigned> watched_set;
  for (const auto &name : request.targets)
    watched_set.insert(plan.target_index(name));
  unsigned next_tgt = 0;
  for (const unsigned ti : watched_set)
    out.targets[plan.targets[ti].name] = next_tgt++;
  unsigned next_init = 0;
  for (unsigned si = 0; si < plan.sources.size(); ++si)
    if (std::ranges::any_of(watched_set,
                            [&](unsigned ti) { return plan.route_index.reaching[si][ti].reached; }))
      out.initiators[plan.sources[si].name] = next_init++;
  const unsigned initiator_bits = number_bits(out.initiators.size());
  const unsigned target_bits = number_bits(out.targets.size());
  // Per-log address width, per-target entries (in mapping declaration order), and per-log AxID.
  unsigned address_bits = least_address_bits;
  if (request.target_address_bits)
    address_bits = std::max(address_bits, *request.target_address_bits);
  unsigned id_bits = 0;
  std::size_t max_entries = 1;
  std::map<unsigned, bool> source_has_full_miss;
  for (const unsigned ti : watched_set) {
    std::vector<const MappingPlan *> ordered;
    ordered.reserve(plan.targets[ti].mappings.size());
    std::ranges::transform(plan.targets[ti].mappings, std::back_inserter(ordered),
                           [](const MappingPlan &m) { return &m; });
    std::ranges::sort(ordered, {}, &MappingPlan::declared);
    std::vector<AddressWindow> entries;
    std::set<std::pair<std::uint64_t, std::uint64_t>> seen_blocks;
    for (const auto *mp : ordered) {
      const auto &m = *mp;
      unsigned max_flow_bits = 0;
      bool any_flow = false;
      for (unsigned si = 0; si < plan.sources.size(); ++si)
        if (plan.route_index.reaching[si][ti].flows[m.flow]) {
          any_flow = true;
          max_flow_bits = std::max(max_flow_bits, plan.sources[si].address_bits);
        }
      if (!any_flow)
        continue;
      const auto own = aligned_blocks(
          {m.window.base - (std::uint64_t{m.plane} << plan.plane_shift), m.window.size});
      std::ranges::copy_if(own, std::back_inserter(entries), [&](const AddressWindow &block) {
        return (max_flow_bits >= 64 || block.base >> max_flow_bits == 0) &&
               seen_blocks.insert({block.base, block.size}).second;
      });
    }
    for (const auto &ts : plan.targets[ti].stripes) {
      unsigned max_flow_bits = 0;
      bool any_flow = false;
      for (unsigned si = 0; si < plan.sources.size(); ++si)
        if (plan.route_index.reaching[si][ti].flows[ts.flow]) {
          any_flow = true;
          max_flow_bits = std::max(max_flow_bits, plan.sources[si].address_bits);
        }
      if (!any_flow)
        continue;
      const auto own = aligned_blocks(ts.window);
      std::ranges::copy_if(own, std::back_inserter(entries), [&](const AddressWindow &block) {
        return (max_flow_bits >= 64 || block.base >> max_flow_bits == 0) &&
               seen_blocks.insert({block.base, block.size}).second;
      });
    }
    for (unsigned si = 0; si < plan.sources.size(); ++si) {
      const auto &source = plan.sources[si];
      if (!plan.route_index.reaching[si][ti].reached)
        continue;
      id_bits = std::max(id_bits, source.ahb ? 0U : source.id_bits.value_or(0));
      for (const auto &m : plan.targets[ti].mappings) {
        if (!plan.route_index.reaching[si][ti].flows[m.flow])
          continue;
        const auto blocks = source_blocks(plan, m, source.address_bits);
        address_bits = std::accumulate(
            blocks.begin(), blocks.end(), address_bits,
            [&](unsigned bits, const AddressWindow &block) {
              return std::max(bits, std::min(static_cast<unsigned>(std::countr_zero(block.size)),
                                             source.address_bits));
            });
      }
      for (const auto &ts : plan.targets[ti].stripes) {
        if (!plan.route_index.reaching[si][ti].flows[ts.flow])
          continue;
        auto blocks = aligned_blocks(ts.window);
        std::erase_if(blocks,
                      [&](const AddressWindow &b) { return b.base >> source.address_bits != 0; });
        address_bits = std::accumulate(
            blocks.begin(), blocks.end(), address_bits,
            [&](unsigned bits, const AddressWindow &block) {
              return std::max(bits, std::min(static_cast<unsigned>(std::countr_zero(block.size)),
                                             source.address_bits));
            });
      }
      const auto miss = miss_route(plan, source.name);
      if (miss && miss->target == ti && miss->kept_bits == ~std::uint64_t{0}) {
        std::vector<const MappingPlan *> all;
        std::vector<WindowBlock> stripes;
        for (unsigned other = 0; other < plan.targets.size(); ++other)
          if (plan.route_index.reaching[si][other].reached)
            for (const auto &m : plan.targets[other].mappings)
              if (plan.route_index.reaching[si][other].flows[m.flow])
                all.push_back(&m);
        for (const auto &s : plan.stripes)
          if (stripe_reaches(plan, source.name, s))
            stripes.push_back({s.window, 0, 0});
        if (address_gaps(plan, all, source.address_bits, query, std::move(stripes)).count) {
          address_bits = std::max(address_bits, source.address_bits);
          source_has_full_miss[si] = true;
        }
      }
    }
    max_entries = std::max(max_entries, entries.size());
    out.entries.emplace(plan.targets[ti].name, std::move(entries));
  }
  const auto source_reachable_entries = [&](unsigned si, unsigned ti,
                                            const std::vector<AddressWindow> &entries) {
    std::set<std::pair<std::uint64_t, std::uint64_t>> visible;
    for (const auto &m : plan.targets[ti].mappings)
      if (plan.route_index.reaching[si][ti].flows[m.flow])
        for (const auto &block : source_blocks(plan, m, plan.sources[si].address_bits))
          visible.insert({block.base, block.size});
    for (const auto &ts : plan.targets[ti].stripes)
      if (plan.route_index.reaching[si][ti].flows[ts.flow])
        for (const auto &block : aligned_blocks(ts.window))
          if (block.base >> plan.sources[si].address_bits == 0)
            visible.insert({block.base, block.size});
    std::vector<unsigned> indices;
    for (std::size_t idx = 0; idx < entries.size(); ++idx)
      if (visible.contains({entries[idx].base, entries[idx].size}))
        indices.push_back(static_cast<unsigned>(idx));
    return indices;
  };
  unsigned entry_bits = number_bits(max_entries);
  const auto base_entry_cap = std::uint64_t{1} << entry_bits;
  const auto target_cap = std::uint64_t{1} << target_bits;
  bool needs_reserved_entry = false;
  for (const auto &[si, has_miss] : source_has_full_miss) {
    if (!has_miss)
      continue;
    const auto ti = miss_route(plan, plan.sources[si].name)->target;
    const auto &entries = out.entries.at(plan.targets[ti].name);
    const auto reachable_count = source_reachable_entries(si, ti, entries).size();
    if (reachable_count >= target_cap * base_entry_cap) {
      needs_reserved_entry = true;
      break;
    }
  }
  if (needs_reserved_entry)
    entry_bits = number_bits(base_entry_cap + 1);
  const auto entry_cap = std::uint64_t{1} << entry_bits;
  const unsigned route_bits = id_bits + initiator_bits + target_bits + entry_bits;
  for (const auto &name : request.targets) {
    const auto ti = plan.target_index(name);
    ObservedTarget seen;
    seen.target = ti;
    const auto target_idx = out.targets.at(name);
    const auto &entries = out.entries.at(name);
    const auto &mappings = plan.targets[ti].mappings;
    const bool overlaps = std::ranges::adjacent_find(mappings, [](const auto &a, const auto &b) {
                            return b.window.base < a.window.base + a.window.size;
                          }) != mappings.end();
    // A physical hit has already selected this target. Decode only the bits that vary across its
    // windows. A fixed translation path can deliver an address outside those windows.
    if (overlaps && !plan.targets[ti].translation_target) {
      auto bottom = mappings.front().window.base;
      auto top = std::ranges::max(mappings | std::views::transform([](const auto &m) {
                                    return m.window.base + m.window.size - 1;
                                  }));
      for (const auto &ts : plan.targets[ti].stripes) {
        bottom = std::min(bottom, ts.window.base);
        top = std::max(top, ts.window.base + ts.window.size - 1);
      }
      seen.entry_address_bits = static_cast<unsigned>(std::bit_width(bottom ^ top));
    }
    for (unsigned si = 0; si < plan.sources.size(); ++si) {
      const auto &source = plan.sources[si];
      if (!plan.route_index.reaching[si][ti].reached)
        continue;
      ObservedSource row;
      row.source = si;
      row.keeps_id = !source.apb;
      row.miss_target = target_idx;
      row.miss_entry = 0;
      const auto reachable_indices = source_reachable_entries(si, ti, entries);
      row.blocks = observed_blocks(plan, si, ti, entries, reachable_indices, overlaps);
      out.reachable_entries[source.name][name] = reachable_indices;
      if (const auto missed = miss_route(plan, source.name)) {
        row.miss_mask = missed->kept_bits;
        if (source_has_full_miss[si]) {
          std::uint64_t miss_e = 0;
          for (const unsigned idx : reachable_indices) {
            if (idx != miss_e)
              break;
            ++miss_e;
          }
          unsigned miss_t = target_idx;
          unsigned chosen_e = 0;
          if (miss_e < entry_cap) {
            chosen_e = static_cast<unsigned>(miss_e);
          } else {
            miss_t = out.targets.size() < target_cap ? static_cast<unsigned>(out.targets.size())
                                                     : (target_idx ^ 1U);
            chosen_e = 0;
          }
          row.miss_target = miss_t;
          row.miss_entry = chosen_e;
          out.miss_values[source.name] = {miss_t, chosen_e};
        }
      }
      seen.sources.push_back(std::move(row));
    }
    out.observed.push_back(std::move(seen));
  }
  const auto class_bits =
      request.capture_class ? (plan.extended_result ? extended_error_class_bits : error_class_bits)
                            : 0U;
  // A record has room for every user flag either way (without whole_record only a miss fills it).
  const auto user_bits = plan.burst_user_bits - plan.axi5_attributes.bits();
  std::vector<std::string> filtered_users;
  if (request.whole_record)
    filtered_users = plan.user_flags;
  // A logger's filter compares bits of a record: a flag's bit is its place in its declaration.
  const auto filter_bits = [&](const std::map<std::string, bool> &wanted,
                               const std::vector<std::string> &names) {
    std::vector<RecordFilterBit> bits;
    for (const auto &[flag, value] : wanted) {
      const auto at = std::ranges::find(names, flag);
      if (at == names.end())
        return std::optional<std::vector<RecordFilterBit>>{};
      bits.push_back({static_cast<unsigned>(at - names.begin()), value});
    }
    return std::optional{std::move(bits)};
  };
  const auto user_filters = filter_bits(request.user_filters, filtered_users);
  const auto audit_filters = filter_bits(request.audit_filters, plan.audit_flags);
  if (!user_filters || !audit_filters)
    return Result<ErrorLogPlan>::failure(
        error("NCL_UNSUPPORTED_TOPOLOGY", "error_logging." + request.name,
              "A filter names flags a record keeps: audit flags, and user flags when it keeps "
              "its fields"));
  out.logger.user_filters = *user_filters;
  out.logger.audit_filters = *audit_filters;
  out.logger.pass_all = request.pass_all;
  for (const auto &next : request.chain) {
    const auto users = filter_bits(next.user_filters, filtered_users);
    const auto flags = filter_bits(next.audit_filters, plan.audit_flags);
    if (!users || !flags)
      return Result<ErrorLogPlan>::failure(
          error("NCL_UNSUPPORTED_TOPOLOGY", "error_logging." + request.name,
                "A filter names flags a record keeps: audit flags, and user flags when it keeps "
                "its fields"));
    out.logger.chain.push_back({next.excluded_classes, *users, *flags, next.pass_all});
  }
  const auto audit_bits = plan.burst_audit_bits;
  out.logger.shape = {route_bits, address_bits, user_bits,   audit_bits,     length_bits,
                      class_bits, entry_bits,   target_bits, initiator_bits, id_bits};
  out.logger.fixed_length = length_bits == 2 ? 3 : 0;
  out.logger.serial_word_bits = request.serial_word_bits;
  if (request.serial_word_bits != 8 && request.serial_word_bits != 16 &&
      request.serial_word_bits != 32)
    return Result<ErrorLogPlan>::failure(
        error("NCL_INTERNAL_PLAN", "error_logging." + request.name, "Expected 8, 16 or 32 bits"));
  out.logger.serial_words = error_record_layout(out.logger).words(request.serial_word_bits);
  return Result<ErrorLogPlan>::success(std::move(out));
}
// The route classes that reach a target, numbered for its AxID port, and the three field widths.
// The plan keeps its sources in name order.
static TargetIdLayout derive_target_id_layout(const NetworkPlan &plan, unsigned ti) {
  TargetIdLayout out;
  out.flow_bits = plan.targets[ti].flow_bits();
  for (unsigned si = 0; si < plan.sources.size(); ++si) {
    const auto &reach = plan.route_index.reaching[si][ti];
    const auto reaching =
        std::accumulate(reach.flows.begin(), reach.flows.end(), std::uint64_t{0}, std::bit_or{});
    if (!reaching)
      continue;
    const auto &source = plan.sources[si];
    out.id_bits = std::max(out.id_bits, source.ahb ? 0U : source.id_bits.value_or(0));
    for (unsigned f = 0; f < std::max<std::size_t>(1, source.flows.size()); ++f)
      if ((reaching >> f) & 1)
        out.flows.push_back({si, f});
  }
  out.index_bits = number_bits(out.flows.size());
  return out;
}
void build_route_index(NetworkPlan &plan) {
  auto &index = plan.route_index;
  index.reaching.resize(plan.sources.size());
  for (std::size_t si = 0; si < plan.sources.size(); ++si) {
    index.reaching[si].resize(plan.targets.size());
    for (std::size_t ti = 0; ti < plan.targets.size(); ++ti)
      index.reaching[si][ti].flows.resize(plan.targets[ti].flows);
  }
  for (const auto &route : plan.exchange.request.routes) {
    const auto si = *source_index(plan, route.entry);
    const auto ti = plan.target_index(route.exit);
    auto &reached = index.reaching[si][ti];
    reached.reached = true;
    reached.flows[route.target_path.value_or(0)] |=
        route.flows.empty()
            ? all_flows(plan.sources[si])
            : std::accumulate(route.flows.begin(), route.flows.end(), std::uint64_t{0},
                              [](std::uint64_t mask, unsigned flow) {
                                return mask | std::uint64_t{1} << flow;
                              });
  }
  index.miss_plans.resize(plan.sources.size());
  for (unsigned si = 0; si < plan.sources.size(); ++si)
    index.miss_plans[si] = plan_source_miss(plan, si);
  index.target_ids = derive_target_ids(plan);
  for (unsigned ti = 0; ti < plan.targets.size(); ++ti)
    index.target_id_layouts.push_back(derive_target_id_layout(plan, ti));
}
// The target that answers a source's decode misses, if they travel to a target.
std::optional<unsigned> default_target(const NetworkPlan &plan, const std::string &source) {
  const auto route = miss_route(plan, source);
  return route ? std::optional{route->target} : std::nullopt;
}
std::optional<MissRoute> miss_route(const NetworkPlan &plan, const std::string &source) {
  const auto index = source_index(plan, source);
  return index ? plan.route_index.miss_plans[*index].route : std::nullopt;
}
// Indices of sources with a request route to this target, in ascending source order.
std::vector<unsigned> reaching_sources(const NetworkPlan &plan, const std::string &target) {
  std::vector<unsigned> out;
  const auto ti = plan.target_index(target);
  for (unsigned si = 0; si < plan.sources.size(); ++si)
    if (plan.route_index.reaching[si][ti].reached)
      out.push_back(si);
  return out;
}
void set_ahb5_domain_sources(Axi4OutletProfile &profile, const NetworkPlan &plan,
                             std::span<const unsigned> sources) {
  if (!profile.axi5_ports.domain || !plan.ahb5)
    return;
  for (const auto si : sources)
    if (plan.sources[si].ahb5 && plan.sources[si].hprot_bits == 7)
      profile.ahb5_domain_sources.push_back(si);
  // HPROT[6] is the last bit before HMASTER and the AXI5 attributes.
  profile.ahb5_shareable_offset =
      plan.burst_user_bits - plan.axi5_attributes.bits() - plan.hmaster_bits - 1;
}
// The exclusive windows of one source (axi4_initiator.hpp): the own window of every mapping of a
// target with exclusive support it reaches, with that target's byte limit. An exclusive access
// never exceeds 128 bytes nor 2^len target words (an AXI4 target's AxLEN, else the network length
// field), and at an AHB target not 16 target words (the AHB packet limit: an exclusive burst is
// never cut, and a burst past the limit would have to be). A target without write strobes (APB3,
// APB2) takes no exclusive beat narrower than its word, whose write would fail as a partial word.
static std::optional<ExclusiveWindow>
target_exclusive_window(const NetworkPlan &plan, const std::string &source, const TargetPlan &t) {
  if (t.exclusive.mode == ExclusiveAccess::None || !reaches(plan, source, t.name))
    return std::nullopt;
  const unsigned word = dedicated_protocol(t.protocol) && t.protocol != Protocol::AhbLite &&
                                t.protocol != Protocol::Axi4Lite
                            ? 4U
                            : endpoint_word(plan, t.name);
  unsigned limit = std::min(128U, (1U << t.axi_len_bits.value_or(plan.packet_len_bits)) * word);
  if (t.protocol == Protocol::AhbLite || t.exclusive.mode == ExclusiveAccess::Target)
    limit = std::min(limit, 16 * word);
  // An AHB5 target with its own monitor takes an exclusive access as one transfer of a word.
  const bool single = t.ahb5 && t.exclusive.mode == ExclusiveAccess::Target;
  if (single)
    limit = std::min(limit, word);
  // Pair overrides constrain the whole exclusive burst, including WRAP accesses.
  const auto si = source_index(plan, source);
  for (const auto &pair : plan.pairs)
    if (si && pair.source == *si && pair.target == plan.target_index(t.name)) {
      if (pair.max_bytes)
        limit = std::min<std::uint64_t>(limit, pair.max_bytes);
      if (pair.boundary_bytes)
        limit = std::min<std::uint64_t>(limit, pair.boundary_bytes);
    }
  const bool strobeless = t.protocol == Protocol::Apb3 || t.protocol == Protocol::Apb2;
  return ExclusiveWindow{{}, limit, strobeless ? 2U : 0U, single};
}
std::vector<ExclusiveWindow> exclusive_windows(const NetworkPlan &plan, const std::string &source) {
  std::vector<ExclusiveWindow> out;
  const auto si = source_index(plan, source);
  for (const auto &t : plan.targets) {
    if (si && !admits_target(plan.sources[*si], t))
      continue;
    const auto base = target_exclusive_window(plan, source, t);
    if (!base)
      continue;
    std::ranges::transform(t.routes(), std::back_inserter(out), [&](const AddressWindow &w) {
      return ExclusiveWindow{
          w, static_cast<unsigned>(std::min<std::uint64_t>(base->max_bytes, w.size)),
          base->min_size, base->single_beat};
    });
  }
  for (const auto &stripe : plan.stripes) {
    if (!stripe_reaches(plan, source, stripe))
      continue;
    if (plan.targets[stripe.members.front().target].exclusive.mode == ExclusiveAccess::None)
      continue;
    std::uint64_t limit = std::min<std::uint64_t>(128U, stripe.stripe_bytes);
    for (const auto &m : stripe.members) {
      const auto &t = plan.targets[m.target];
      const unsigned word = endpoint_word(plan, t.name);
      limit = std::min<std::uint64_t>(
          limit, (std::uint64_t{1} << t.axi_len_bits.value_or(plan.packet_len_bits)) * word);
      if (t.exclusive.mode == ExclusiveAccess::Target)
        limit = std::min<std::uint64_t>(limit, std::uint64_t{16} * word);
      for (const auto &pair : plan.pairs)
        if (si && pair.source == *si && pair.target == m.target) {
          if (pair.max_bytes)
            limit = std::min(limit, pair.max_bytes);
          if (pair.boundary_bytes)
            limit = std::min(limit, pair.boundary_bytes);
        }
    }
    out.push_back(ExclusiveWindow{stripe.window, static_cast<unsigned>(limit), 0U, false});
  }
  return out;
}
// The atomic windows of one source (axi4_initiator.hpp): every reached routing window of a target
// with atomic support, bounded by the 32-byte AXI5 container maximum, the target's single-packet
// limit, Max_Transaction_Bytes, mapping block boundaries and pair limits.
std::vector<AtomicWindow> atomic_windows(const NetworkPlan &plan, unsigned index) {
  std::vector<AtomicWindow> out;
  const auto &source = plan.sources[index];
  for (const auto &pair : plan.pairs) {
    if (pair.source != index)
      continue;
    const auto &t = plan.targets[pair.target];
    if (t.atomic == AtomicAccess::None)
      continue;
    const std::uint64_t word = endpoint_word(plan, t.name);
    std::uint64_t target_max =
        std::min<std::uint64_t>(32, word << t.axi_len_bits.value_or(plan.packet_len_bits));
    if (t.axi5 && t.axi5->max_transaction_bytes < 4096)
      target_max = std::min<std::uint64_t>(target_max, t.axi5->max_transaction_bytes);
    if (pair.max_bytes)
      target_max = std::min(target_max, pair.max_bytes);
    // A TileLink atomic message holds at most 8 bytes.
    const bool tilelink = t.external_protocol == Protocol::TlUh;
    if (tilelink)
      target_max = std::min<std::uint64_t>(target_max, 8);
    for (const auto &m : t.mappings) {
      const auto flows = reaching_flows(plan, source.name, t.name, m.flow);
      if (!flows)
        continue;
      for (const auto &w : m.routes) {
        std::uint64_t boundary = std::min<std::uint64_t>(4096, w.size);
        for (const auto &[block, bnd] : m.boundaries)
          if (w.base >= block.base && w.base + w.size <= block.base + block.size)
            boundary = std::min(boundary, bnd);
        if (pair.boundary_bytes)
          boundary = std::min(boundary, pair.boundary_bytes);
        if (t.axi5 && t.axi5->max_transaction_bytes < 4096)
          boundary = std::min<std::uint64_t>(boundary, t.axi5->max_transaction_bytes);
        const std::uint64_t max_bytes = std::min(target_max, boundary);
        out.push_back({w, max_bytes, boundary,
                       flows == all_flows(source) ? std::uint64_t{0} : flows, tilelink});
      }
    }
  }
  return out;
}
bool ahb_target(const NetworkPlan &plan, const std::string &target) {
  return plan.target(target).protocol == Protocol::AhbLite;
}
bool apb_target(const NetworkPlan &plan, const std::string &target) {
  return protocol_caps(plan.target(target).protocol).apb;
}
// Per-endpoint attachment takes a source's engine width and a target's data width.
unsigned endpoint_word(const NetworkPlan &plan, const std::string &endpoint) {
  const auto source = std::ranges::find(plan.sources, endpoint, &SourcePlan::name);
  return !plan.per_endpoint             ? plan.burst_data_bits / 8
         : source != plan.sources.end() ? source->engine_bits / 8
                                        : plan.target(endpoint).data_bits / 8;
}
// The burst fields a profile of one endpoint takes from the plan.
template <typename Profile>
static Profile burst_fields(const NetworkPlan &plan, const std::string &name) {
  Profile profile;
  profile.name = name;
  profile.id_bits = plan.burst_id_bits;
  profile.packet_len_bits = plan.packet_len_bits;
  profile.address_bits = plan.burst_address_bits;
  profile.source_bits = plan.source_bits;
  profile.user_bits = plan.burst_user_bits;
  profile.response_user_bits = plan.burst_response_user_bits;
  profile.data_user_bits_per_byte = plan.data_user_bits_per_byte;
  profile.result_bits = plan.result_bits();
  profile.extended_read_ok = plan.extended_read_ok;
  profile.memory_tags = plan.memory_tags;
  profile.tag_match = plan.tag_match;
  return profile;
}
// Width clamp of one source: every routing window carries its target's width, capped at the source
// width (a wider target passes the burst unchanged). With fixed_reject, a FIXED burst wider than
// its target that starts in the target's own window answers SLVERR instead of being cut, whatever
// the target protocol and fixed_bursts; a start in a sub-page remainder is cut, so the per-word
// decode answers DECERR without access. The refusals add no state, so budgets may omit them.
static bool reassembles_given(const NetworkPlan &plan, unsigned index,
                              const std::vector<bool> &interleaved) {
  const auto &source = plan.sources[index];
  // A target that keeps several bursts in flight may alternate this source's reads of different
  // IDs, whatever its width (a clamped source reaches a wider target through its merge). A narrower
  // one-burst target returns one read at a time, but its segments of a response run (message.hpp
  // point 18) interleave with those of other targets. With several bursts of its own, the source
  // takes a one-burst target's segments between the words of its other reads.
  if (source.write_only || source.outstanding_ids <= 1)
    return false;
  for (unsigned i = 0; i < plan.targets.size(); ++i) {
    const auto &t = plan.targets[i];
    if ((source.outstanding > 1 || t.outstanding > 1 ||
         (plan.response_runs && t.data_bits < source.engine_bits)) &&
        interleaved[i] && plan.route_index.reaching[index][i].reached)
      return true;
  }
  return false;
}
std::vector<bool> interleaved_targets(const NetworkPlan &plan) {
  std::vector<bool> out;
  std::ranges::transform(plan.targets, std::back_inserter(out),
                         [&](const auto &t) { return interleaved_target(plan, t); });
  return out;
}
bool clamp_reassembles(const NetworkPlan &plan, unsigned index) {
  return reassembles_given(plan, index, interleaved_targets(plan));
}
std::vector<bool> reassembling_sources(const NetworkPlan &plan,
                                       const std::vector<bool> &interleaved) {
  std::vector<bool> out;
  for (unsigned i = 0; i < plan.sources.size(); ++i)
    out.push_back(reassembles_given(plan, i, interleaved));
  return out;
}

bool reaches_narrower(const NetworkPlan &plan, unsigned index) {
  const auto &source = plan.sources[index];
  const auto narrower = [&](const TargetPlan &t) { return t.data_bits < source.engine_bits; };
  return (source.translation_target && narrower(plan.target(*source.translation_target))) ||
         std::ranges::any_of(plan.targets,
                             [&](const TargetPlan &t) {
                               return narrower(t) &&
                                      std::ranges::any_of(t.mappings, [&](const auto &m) {
                                        return !m.routes.empty() &&
                                               reaching_flows(plan, source.name, t.name, m.flow);
                                      });
                             }) ||
         std::ranges::any_of(plan.stripes, [&](const StripePlan &stripe) {
           return narrower(plan.targets[stripe.members.front().target]) &&
                  stripe_reaches(plan, source.name, stripe);
         });
}

Axi4WidthClampProfile clamp_profile(const NetworkPlan &plan, unsigned index, bool fixed_reject) {
  const auto &source = plan.sources[index];
  auto profile = burst_fields<Axi4WidthClampProfile>(plan, "s" + std::to_string(index));
  profile.data_bits = source.engine_bits;
  const unsigned source_log = std::bit_width(profile.data_bits / 8) - 1;
  // Only the windows this source reaches: targets of other sources can share their addresses.
  for (const auto &t : plan.targets) {
    const auto width = std::min(
        source_log, static_cast<unsigned>(std::bit_width(endpoint_word(plan, t.name)) - 1));
    for (const auto &m : t.mappings) {
      if (!reaching_flows(plan, source.name, t.name, m.flow))
        continue;
      for (const auto &route : m.routes) {
        profile.windows.emplace_back(route, width);
        if (t.axi_len_bits && *t.axi_len_bits < profile.packet_len_bits)
          profile.piece_len_bits.emplace_back(route, *t.axi_len_bits);
        if (fixed_reject && width < source_log)
          profile.fixed_reject.push_back(route);
      }
    }
  }
  if (source.translation_target) {
    const auto &tt = plan.target(*source.translation_target);
    const auto width = std::min(
        source_log, static_cast<unsigned>(std::bit_width(endpoint_word(plan, tt.name)) - 1));
    Axi4WidthCutProfile::TranslationOverride tr;
    tr.width_log2 = width;
    if (tt.axi_len_bits && *tt.axi_len_bits < profile.packet_len_bits)
      tr.piece_len_bits = *tt.axi_len_bits;
    tr.fixed_reject = fixed_reject && width < source_log;
    if (axi5_request_ports(source.axi5).mmu_valid)
      tr.valid_bit = plan.burst_user_bits - plan.axi5_attributes.bits() +
                     plan.axi5_attributes.mmu_valid_offset();
    profile.translation = tr;
  }
  for (const auto &stripe : plan.stripes) {
    const auto &t0 = plan.targets[stripe.members.front().target];
    if (!stripe_reaches(plan, source.name, stripe))
      continue;
    const auto width = std::min(
        source_log, static_cast<unsigned>(std::bit_width(endpoint_word(plan, t0.name)) - 1));
    profile.windows.emplace_back(stripe.window, width);
    std::optional<unsigned> min_len;
    for (const auto &m : stripe.members)
      if (const auto len = plan.targets[m.target].axi_len_bits;
          len && *len < profile.packet_len_bits)
        min_len = min_len ? std::min(*min_len, *len) : *len;
    if (min_len)
      profile.piece_len_bits.emplace_back(stripe.window, *min_len);
    if (fixed_reject && width < source_log)
      profile.fixed_reject.push_back(stripe.window);
  }
  // A wide read beat with a failed part returns zero data as a whole.
  profile.zero_failed_beats = true;
  profile.carry_groups = moves_groups(plan, source);
  if (profile.carry_groups && plan.byte_groups.trace && source.axi5)
    profile.group_trace_bit = plan.byte_groups.trace_bit();
  profile.response_runs = plan.response_runs;
  profile.decode_packets = plan.failure_classes;
  profile.decode_flag = decode_flag(plan);
  // Every narrower target refuses wide FIXED reads here, whatever its protocol.
  profile.local_read_stream = std::ranges::any_of(plan.pairs, [&](const PairPlan &pair) {
    return pair.source == index &&
           endpoint_word(plan, plan.targets[pair.target].name) * 8 < source.engine_bits;
  });
  profile.exclusive = plan.exclusive;
  profile.atomic = plan.atomic;
  // A mapped source's level rides every piece (message.hpp point 15). Any other source's level
  // is zero from its initiator, and its frame stamps a fixed level, so the clamp omits it.
  profile.level_bits = source.qos.axqos_map.empty() ? 0 : plan.burst_level_bits;
  profile.max_outstanding = source.engine_slots;
  profile.tag_bits = profile.max_outstanding > 1 ? plan.burst_tag_bits : 0;
  profile.pair_tag_bits = profile.max_outstanding > 1 ? plan.burst_pair_tag_bits : 0;
  profile.packet_depth = source.packets ? 4 : 1;
  profile.read_granule_taken = source.packets && reads_granule_target(plan, index);
  profile.reassembly = clamp_reassembles(plan, index);
  profile.read_hints = source.packets.has_value();
  profile.write_hints = profile.read_hints && !source.read_only;
  if (profile.read_hints)
    profile.source_miss = packet_profile(plan, index).source_miss;
  return profile;
}

// Packet defaults of a target: its data bytes as packets count them (APB 4), the packet limit (AXI
// min(2^AxLEN width words, 4 KiB), APB and AXI4-Lite 128 B, AHB min(16 words, 1 KiB)), which also
// bounds the WRAP it takes, and the boundary (protocol_boundary, then the largest power of two
// dividing the base and size of the mapping and the boundary of the block in it (block, zero for
// none), or of every mapping and block without one).
static PacketLimits target_packet_defaults(const NetworkPlan &plan, std::size_t i,
                                           std::optional<std::size_t> mapping = std::nullopt,
                                           std::uint64_t block = 0) {
  const auto &t = plan.targets[i];
  std::uint64_t bounds = block;
  for (std::size_t m = 0; m < t.mappings.size(); ++m)
    if (!mapping || m == *mapping) {
      bounds |= t.mappings[m].window.base | t.mappings[m].window.size;
      for (const auto &[_, boundary] : t.mappings[m].boundaries)
        bounds |= mapping ? 0 : boundary;
    }
  const bool axi = t.protocol == Protocol::Axi4, ahb = t.protocol == Protocol::AhbLite;
  PacketLimits out;
  out.bytes = axi || ahb || t.protocol == Protocol::Axi4Lite ||
                      t.external_protocol == Protocol::Wishbone || t.tilelink_packet_outlet()
                  ? endpoint_word(plan, t.name)
                  : 4;
  const auto bound = bounds ? (std::uint64_t{1} << std::countr_zero(bounds)) : protocol_boundary(t);
  out.boundary_bytes = std::min(protocol_boundary(t), bound);
  out.max_bytes = axi   ? std::min<std::uint64_t>(out.bytes << t.axi_len_bits.value(), 4096)
                  : ahb ? std::min<std::uint64_t>(16 * out.bytes, 1024)
                        : 128;
  if (t.tilelink_packet_outlet())
    out.max_bytes = t.tl_max_transfer_bytes;
  // An AXI5 target's Max_Transaction_Bytes bounds each packet and the block it stays in.
  if (axi && t.axi5 && t.axi5->max_transaction_bytes < 4096) {
    out.max_bytes = std::min<std::uint64_t>(out.max_bytes, t.axi5->max_transaction_bytes);
    out.boundary_bytes = std::min<std::uint64_t>(out.boundary_bytes, t.axi5->max_transaction_bytes);
  }
  return out;
}
// The largest WRAP container an AXI4 source sends, min(16, 2^AxLEN width) beats, and the largest
// it issues by default, max(min(64 B, that), 2 beats); zero for a source without WRAP (AXI4-Lite,
// APB, a zero-bit AxLEN).
static std::uint64_t wrap_container(const SourcePlan &source) {
  const unsigned len = source.axi_len_bits.value_or(0);
  return len ? (source.engine_bits / 8) << std::min(len, 4U) : 0;
}
static std::uint64_t source_wrap_limit(const SourcePlan &s) {
  const auto most = wrap_container(s);
  return std::max<std::uint64_t>(std::min<std::uint64_t>(64, most), most ? s.engine_bits / 4 : 0);
}
// A pair's limits: the target defaults with the alignment word max(source bytes, target bytes) as
// bytes, narrowed by a packet limit at or above the alignment word. Without a mapping the default
// boundary holds at every mapping; with one, in the
// block whose boundary is block (zero: outside its blocks holding others).
PacketLimits pair_limits(const NetworkPlan &plan, const PairPlan &pair,
                         std::optional<std::size_t> mapping, std::uint64_t block) {
  auto out = target_packet_defaults(plan, pair.target, mapping, block);
  out.bytes = std::max<std::uint64_t>(plan.sources[pair.source].engine_bits / 8, out.bytes);
  out.max_bytes = std::max(out.max_bytes, out.bytes);
  for (auto [value, limit, name] :
       {std::tuple{pair.max_bytes, &out.max_bytes, "max_bytes"},
        std::tuple{pair.boundary_bytes, &out.boundary_bytes, "boundary_bytes"}})
    if (value && value < out.bytes)
      out.error = std::string(name) + " " + std::to_string(value) + " is below the " +
                  std::to_string(out.bytes) + "-byte alignment word";
    else if (value)
      *limit = std::min(value, *limit);
  return out;
}

// The network length field: the fewest bits, at least four, for every source AxLEN and every packet
// in its beats (an exclusive burst is never cut); zero when an AXI4 target's AxLEN cannot carry one
// beat of a wider source.
unsigned network_len_bits(const NetworkPlan &plan) {
  auto beats =
      std::accumulate(plan.sources.begin(), plan.sources.end(), std::uint64_t{16},
                      [](std::uint64_t most, const SourcePlan &s) {
                        return std::max(most, std::uint64_t{1} << s.axi_len_bits.value_or(0));
                      });
  for (const auto &pair : plan.pairs) {
    const auto &source = plan.sources[pair.source];
    const auto &target = plan.targets[pair.target];
    const unsigned slen = source.axi_len_bits.value_or(0);
    const std::uint64_t bytes = source.engine_bits / 8;
    const auto word = target_packet_defaults(plan, pair.target).bytes;
    if (target.axi_len_bits && bytes > word << *target.axi_len_bits)
      return 0;
    auto packet =
        !source.axi_len_bits ? bytes : std::min(bytes << slen, pair_limits(plan, pair).max_bytes);
    if (source.axi_len_bits && target.exclusive.mode != ExclusiveAccess::None)
      packet = std::max(packet, std::min<std::uint64_t>(128, bytes << std::min(slen, 4U)));
    beats = std::max(beats, packet / std::min(bytes, word));
  }
  return static_cast<unsigned>(std::bit_width(beats - 1));
}

// Per-4-KiB-page union of route-class masks over cut-page routing windows and stripes reached by
// one full-AXI source. A window in page P needs per-window class gating only when
// (masks[P] & ~reaching) != 0.
static std::map<std::uint64_t, std::uint64_t> cut_page_flow_masks(const NetworkPlan &plan,
                                                                  unsigned index) {
  std::map<std::uint64_t, std::uint64_t> out;
  const auto &sp = plan.sources[index];
  if (sp.flows.size() < 2 || sp.protocol == Protocol::Axi4Lite)
    return out;
  for (const auto &pair : plan.pairs)
    if (pair.source == index && admits_target(sp, plan.targets[pair.target]))
      for (const auto &m : plan.targets[pair.target].mappings) {
        const auto mask = reaching_flows(plan, sp.name, plan.targets[pair.target].name, m.flow);
        if (!mask)
          continue;
        for (const auto &r : m.routes)
          if (r.size % 4096)
            out[r.base / 4096] |= mask;
      }
  for (const auto &stripe : plan.stripes)
    if (const auto mask = stripe_reaches(plan, sp.name, stripe))
      for (const auto page : stripe.cut_pages())
        out[page] |= mask;
  return out;
}

// Default routes split at exposed mapping boundaries and cap packets by target and source words.
static std::pair<std::uint64_t, std::uint64_t> named_miss_limits(const NetworkPlan &plan,
                                                                 unsigned index, unsigned target) {
  const auto &source = plan.sources[index];
  std::vector<std::pair<AddressWindow, std::uint64_t>> reached;
  for (const auto &pair : plan.pairs)
    if (pair.source == index)
      for (const auto &m : plan.targets[pair.target].mappings)
        if (!m.plane && m.window.base >> source.address_bits == 0)
          if (const auto flows =
                  reaching_flows(plan, source.name, plan.targets[pair.target].name, m.flow))
            reached.emplace_back(m.window, flows);
  for (const auto &stripe : plan.stripes)
    if (stripe.window.base >> source.address_bits == 0)
      if (const auto flows = stripe_reaches(plan, source.name, stripe))
        reached.emplace_back(stripe.window, flows);
  std::map<std::uint64_t, std::uint64_t> end_flows;
  for (const auto &[w, flows] : reached)
    end_flows[w.base + w.size] |= flows;
  const auto exposed = std::accumulate(
      reached.begin(), reached.end(), protocol_boundary(plan.targets[target]),
      [&](std::uint64_t bits, const auto &item) {
        const auto &[w, flows] = item;
        const auto it = end_flows.find(w.base);
        return (it != end_flows.end() && (flows & ~it->second) == 0) ? bits : bits | w.base;
      });
  const auto boundary = exposed & (0 - exposed);
  const std::uint64_t word = target_packet_defaults(plan, target).bytes,
                      bytes = source.engine_bits / 8;
  const auto burst =
      std::min<std::uint64_t>(bytes << source.axi_len_bits.value_or(0), source.ahb ? 1024 : 4096);
  const auto align = std::max(bytes, word);
  const auto words = std::uint64_t{1} << std::max(8U, plan.packet_len_bits);
  const auto most = std::min({words * word, boundary, std::max(burst, word)});
  return {std::max(most, align), std::max(std::min<std::uint64_t>(boundary, 4096), align)};
}

bool exact_packets(const NetworkPlan &plan, unsigned source) {
  return std::ranges::any_of(plan.pairs, [&](const PairPlan &pair) {
    return pair.source == source && plan.targets[pair.target].read_side_effects;
  });
}

// Packet table of one source: per reached mapping, the pair's limits and the WRAP limit
// min(target WRAP limit, packet limit, source limit), in a cut page at most the mapping boundary.
// A target's WRAP limit is the largest power of two from two target words up to its packet limit,
// 16 words at an AXI4 target and the largest source limit reaching it, or none; a path limit of
// one target word is none. The source cuts WRAP bursts when a reached target has none or one below
// the source's (path value 1: every unaligned WRAP is cut).
namespace {
// A writing source with decode misses or refused writes drops their beats at its network entry
// (miss_drop), except a width-converting source with refused writes, whose splitter drops them;
// with request stages between its splitter and that entry (a write packets pipe, the issue pipe,
// a shaper or a marker) a miss head reaches the entry later (miss_lag, used at capacity
// one).
void miss_drop_flags(const SourcePlan &source, Axi4PacketizerProfile &profile) {
  const auto missing = [](const Axi4PacketWindow &w) { return w.miss || w.refused; };
  const auto refusing = [](const Axi4PacketWindow &w) { return w.refused; };
  const bool converts = source.clamp.has_value();
  profile.miss_drop = profile.write &&
                      (profile.fallback || std::ranges::any_of(profile.windows, missing)) &&
                      !(converts && std::ranges::any_of(profile.windows, refusing));
  const auto staged = [](const EndpointPipe &pipe) {
    return pipe.name.ends_with("packets/write") || pipe.name.ends_with("issue");
  };
  profile.miss_lag = profile.miss_drop && profile.max_outstanding == 1 &&
                     (source.qos.shaper || std::ranges::any_of(source.pipes, staged));
}
} // namespace

bool compact_axi_target(const TargetPlan &target) {
  return target.protocol == Protocol::Axi4 && !target.axi5 &&
         (target.outstanding > max_target_packet_contexts || target.capacity_split.has_value());
}

std::pair<unsigned, unsigned> compact_address_bits(const NetworkPlan &plan, unsigned target) {
  const auto &tp = plan.targets[target];
  const unsigned word_bits = static_cast<unsigned>(std::countr_zero(endpoint_word(plan, tp.name)));
  unsigned read_bits = (tp.fused_merge || tp.atomic == AtomicAccess::Network) ? word_bits : 0U;
  // Walk response links reachable from this target to find any response width serializer.
  std::set<std::string> reached{"target/" + tp.name};
  std::vector<std::string> queue{"target/" + tp.name};
  while (!queue.empty()) {
    const auto cur = std::move(queue.back());
    queue.pop_back();
    for (const auto &link : plan.links) {
      if (!link.response || link.from != cur)
        continue;
      for (const auto &stage : link.stages)
        if (stage.kind == StageKind::Adapter && stage.serializer)
          read_bits =
              std::max(read_bits, static_cast<unsigned>(std::countr_zero(stage.wide_bytes)));
      if (reached.insert(link.to).second)
        queue.push_back(link.to);
    }
  }
  read_bits = std::max(read_bits, plan.response_run_bits());
  for (const auto si : reaching_sources(plan, tp.name))
    if (plan.sources[si].clamp.has_value())
      read_bits = std::max(
          read_bits, static_cast<unsigned>(std::countr_zero(plan.sources[si].engine_bits / 8)));
  read_bits = std::min(read_bits, 12U);
  unsigned write_bits = 0U;
  if (tp.exclusive.mode == ExclusiveAccess::Network)
    write_bits = std::max(write_bits, arrival_bits(plan, tp));
  for (const auto &log : plan.error_logs)
    if (std::ranges::any_of(log.observed,
                            [&](const ObservedTarget &obs) { return obs.target == target; })) {
      const unsigned err_bits =
          log.whole_record ? arrival_bits(plan, tp) : log.target_address_bits.value_or(8);
      read_bits = std::max(read_bits, err_bits);
      write_bits = std::max(write_bits, err_bits);
    }
  return {read_bits, write_bits};
}

// Whether a same-width AXI4 target in per-target width mode can skip axi4_upsize while
// preserving narrow INCR packing, aligned WRAP reads, K concurrent aligned WRAPs, and shifted
// multi-word WRAP writes on every reaching source.
static bool same_width_skips_upsize(const NetworkPlan &plan, unsigned target) {
  const auto &t = plan.targets[target];
  if (t.protocol != Protocol::Axi4 || t.axi3 || t.read_side_effects || plan.exclusive ||
      moves_groups(plan, t) || (t.axi5 && t.axi5->mte != Axi5Tagging::None) ||
      t.atomic != AtomicAccess::None || t.translation_target || interleave_words(t) > 1)
    return false;
  if (std::ranges::any_of(t.pipes,
                          [](const EndpointPipe &e) { return e.name.ends_with("/pipe/dispatch"); }))
    return false;
  const auto dst_w = endpoint_word(plan, t.name);
  const auto sources = reaching_sources(plan, t.name);
  if (sources.empty())
    return false;
  return std::ranges::all_of(sources, [&](unsigned si) {
    const auto &s = plan.sources[si];
    return endpoint_word(plan, s.name) == dst_w && s.protocol == Protocol::Axi4 && !s.ahb &&
           !s.axi3 && !s.clamp && !s.split_narrow && s.external_protocol != Protocol::Wishbone &&
           s.external_protocol != Protocol::TlUl && s.external_protocol != Protocol::TlUh &&
           !moves_groups(plan, s) && (!s.axi5 || s.axi5->mte == Axi5Tagging::None) &&
           !s.atomics() && !s.translation_target;
  });
}

bool wrap_aligned(const NetworkPlan &plan, unsigned source, unsigned target) {
  const auto &s = plan.sources[source];
  const auto &t = plan.targets[target];
  const auto dispatch = std::ranges::any_of(
      t.pipes, [](const EndpointPipe &e) { return e.name.ends_with("/pipe/dispatch"); });
  return s.protocol == Protocol::Axi4 && !s.ahb && !s.axi3 && !s.clamp &&
         t.protocol == Protocol::Axi4 && !t.axi3 && !t.upsize && !t.fused_merge &&
         !compact_axi_target(t) && !dispatch && !t.read_side_effects && !t.write_only &&
         s.engine_bits / 8 == endpoint_word(plan, t.name);
}

bool aligns_wrap_reads(const NetworkPlan &plan, unsigned target) {
  return std::ranges::any_of(plan.pairs, [&](const PairPlan &pair) {
    return pair.target == target && wrap_aligned(plan, pair.source, target);
  });
}

static std::uint64_t read_packing_bytes(const TargetPlan &target, std::uint64_t pack) {
  const bool apb = target.protocol == Protocol::Apb5 || target.protocol == Protocol::Apb4 ||
                   target.protocol == Protocol::Apb3 || target.protocol == Protocol::Apb2;
  return apb ? std::min<std::uint64_t>(pack, target.apb_bits / 8) : pack;
}
static void wishbone_packet_limits(const NetworkPlan &plan, Axi4PacketizerProfile &profile) {
  for (auto &window : profile.windows)
    for (unsigned k = 0; k < plan.targets.size(); ++k)
      if (plan.targets[k].wishbone_burst_tags && window.group == plan.flow_group(k, 0)) {
        window.physical_words = 32;
        window.wrap_container_limit = std::min<std::uint64_t>(window.wrap_container_limit, 128);
        profile.decompose_wrap_bursts = true;
      }
  if (profile.fallback)
    for (unsigned k = 0; k < plan.targets.size(); ++k)
      if (plan.targets[k].wishbone_burst_tags && profile.fallback->group == plan.flow_group(k, 0)) {
        profile.fallback->physical_words = 32;
        profile.fallback->wrap_container_limit =
            std::min<std::uint64_t>(profile.fallback->wrap_container_limit, 128);
        profile.decompose_wrap_bursts = true;
      }
}

static Axi4PacketWindow packet_window_policy(Axi4PacketizerProfile &profile, Axi4PacketWindow w,
                                             const TargetPlan &target, bool partial, bool aligned,
                                             bool align_write, std::uint64_t pack) {
  profile.exclusive_can_cut =
      profile.exclusive_can_cut || (target.exclusive.mode != ExclusiveAccess::None &&
                                    (w.max_bytes < 128 || w.boundary_bytes < 128));
  w.exact = target.read_side_effects;
  w.partial = partial;
  w.refused = target.read_only;
  w.align_wrap = aligned;
  w.align_wrap_write = align_write;
  w.read_granule = interleave_words(target) > 1 ? *target.read_interleave_size : 0U;
  w.read_pack_bytes = read_packing_bytes(target, pack);
  w.read_pack_aligned = target.protocol == Protocol::AhbLite;
  w.ordered_wrap = target.tilelink_packet_outlet();
  profile.decompose_wrap_bursts =
      profile.decompose_wrap_bursts || interleave_words(target) > 1 || w.ordered_wrap;
  return w;
}
// Keep saved payload bounded by source capacity. Wide or deeply queued sources retain the
// native WRAP shape, and the compact outlet never allocates storage for saved words.
static bool replays_wrap_at_source(const NetworkPlan &plan, const Axi4PacketizerProfile &profile,
                                   unsigned target_index) {
  constexpr unsigned wrap_replay_bits = 256;
  const auto &target = plan.targets[target_index];
  return !target.logs_errors && compact_axi_target(target) && !target.upsize &&
         !target.fused_merge && !target.write_only &&
         profile.max_outstanding <= wrap_replay_bits / profile.data_bits && !profile.atomic &&
         !profile.carry_groups && !profile.memory_tags &&
         same_width_skips_upsize(plan, target_index);
}
static bool aligns_wrap_writes(const NetworkPlan &plan, const SourcePlan &source,
                               unsigned target_index) {
  const auto &target = plan.targets[target_index];
  return plan.per_target && !target.upsize && !compact_axi_target(target) && !target.read_only &&
         !source.read_only && same_width_skips_upsize(plan, target_index);
}
static void packet_windows(const NetworkPlan &plan, unsigned index,
                           Axi4PacketizerProfile &profile) {
  const auto &source = plan.sources[index];
  const auto source_wrap = source_wrap_limit(source), largest = wrap_container(source);
  const auto &missed = plan.route_index.miss_plans[index].route;
  bool across = false;
  Axi4PacketWindow miss{};
  std::vector<std::uint64_t> window_edges;
  std::vector<std::pair<Axi4PacketWindow, std::uint64_t>> outer;
  std::map<std::uint64_t, unsigned> pages; // cut pages: a target flow's group
  const auto page_masks = cut_page_flow_masks(plan, index);
  std::set<std::uint64_t> flow_pages;
  std::vector<std::uint64_t> wraps(plan.targets.size());
  for (const auto &pair : plan.pairs)
    wraps[pair.target] = std::max(wraps[pair.target], source_wrap_limit(plan.sources[pair.source]));
  // Unrouted windows never reach the splitter: the source answers them.
  for (const auto &pair : plan.pairs) {
    if (pair.source != index)
      continue;
    const auto &target = plan.targets[pair.target];
    if (!admits_target(source, target))
      continue;
    const auto limits = pair_limits(plan, pair),
               defaults = target_packet_defaults(plan, pair.target);
    const auto sources = wraps[pair.target];
    const auto upper = std::min(
        {defaults.max_bytes, sources, target.axi_len_bits ? 16 * defaults.bytes : sources});
    auto path = std::min(std::bit_floor(upper), limits.max_bytes);
    path = path > defaults.bytes ? path : 0;
    profile.decompose_wrap_bursts = profile.decompose_wrap_bursts || !path || source_wrap > path;
    // Nothing behind the splitter keeps a pair limit below the target's own packet limit (an
    // AXI4 target's AxLEN reach, which the width clamp and the target keep): such a limit cuts
    // every WRAP above it, up to the largest the source sends.
    const auto reach = target.axi_len_bits
                           ? std::min<std::uint64_t>(defaults.bytes << *target.axi_len_bits, 4096)
                           : defaults.max_bytes;
    const auto kept = std::min(pair.max_bytes ? pair.max_bytes : reach,
                               pair.boundary_bytes ? pair.boundary_bytes : reach);
    profile.decompose_wrap_bursts =
        profile.decompose_wrap_bursts || (kept < reach && largest > kept);
    const auto pack = std::min<std::uint64_t>(profile.data_bits / 8, defaults.bytes);
    const bool aligned = wrap_aligned(plan, index, pair.target);
    const bool replay_at_source = replays_wrap_at_source(plan, profile, pair.target);
    const bool align_write = aligns_wrap_writes(plan, source, pair.target);
    if (source.translation_target && target.name == *source.translation_target) {
      // Untranslated requests to a translation target use protocol/pair limits (no physical
      // sub-page mapping boundaries apply to virtual addresses).
      PacketLimits trans = defaults;
      trans.boundary_bytes = protocol_boundary(target);
      if (target.protocol == Protocol::Axi4 && target.axi5 &&
          target.axi5->max_transaction_bytes < 4096)
        trans.boundary_bytes =
            std::min<std::uint64_t>(trans.boundary_bytes, target.axi5->max_transaction_bytes);
      trans.bytes = std::max<std::uint64_t>(source.engine_bits / 8, trans.bytes);
      trans.max_bytes = std::max(trans.max_bytes, trans.bytes);
      if (pair.max_bytes)
        trans.max_bytes = std::min(pair.max_bytes, trans.max_bytes);
      if (pair.boundary_bytes)
        trans.boundary_bytes = std::min(pair.boundary_bytes, trans.boundary_bytes);
      const auto wrap =
          !path || !source_wrap ? 1 : std::min({path, source_wrap, trans.boundary_bytes});
      profile.translation_window = packet_window_policy(profile,
                                                        {{},
                                                         trans.max_bytes,
                                                         trans.boundary_bytes,
                                                         trans.bytes,
                                                         wrap,
                                                         pack,
                                                         plan.flow_group(pair.target, 0),
                                                         std::nullopt},
                                                        target, false, aligned, false, pack);
      if (axi5_request_ports(source.axi5).mmu_valid)
        profile.translation_valid_bit = plan.burst_user_bits - plan.axi5_attributes.bits() +
                                        plan.axi5_attributes.mmu_valid_offset();
    }
    for (std::size_t m = 0; m < target.mappings.size(); ++m) {
      const auto &x = target.mappings[m];
      // A mapping of a target flow that no route class of the source reaches is a decode miss.
      const auto reaching = reaching_flows(plan, source.name, target.name, x.flow);
      if (!reaching)
        continue;
      const bool holds = !x.boundaries.empty();
      // A sub-page mapping (its page cut) or one holding another: no WRAP container up to the
      // source's limit crosses a mapping edge; in a page shared with another target or of AXI4
      // sub-page mappings (decoded once at an AXI4 outlet), or a mapping holding another, none up
      // to the largest the source sends (a dedicated outlet decodes every beat), and a packet
      // into another target waits until the earlier packets of its burst are answered.
      const bool sub = target.protocol == Protocol::Axi4 && x.window.size % 4096,
                 cut = x.window.size % 4096 || holds, edge = x.shared || sub || holds;
      // A WRAP container wraps below its start: it stays within the routes of the window holding
      // its start only up to the alignment of every route edge inside that window.
      const auto route_edges = [&](const AddressWindow &window, std::uint64_t block) {
        const auto inside = [](const AddressWindow &w, std::uint64_t a) {
          return a > w.base && a < w.base + w.size;
        };
        std::uint64_t edges = 0;
        for (const auto &r : x.routes)
          for (const auto a : {r.base, r.base + r.size})
            if (inside(window, a) &&
                (block || std::ranges::none_of(x.boundaries, [&](const auto &b) {
                   return a >= b.first.base && a <= b.first.base + b.first.size;
                 })))
              edges |= a;
        return edges ? std::uint64_t{1} << std::countr_zero(edges) : std::uint64_t{4096};
      };
      // A block holding others keeps its boundary to itself: its window decodes before the rest
      // of the mapping (the smaller first).
      auto add = [&](const AddressWindow &window, std::uint64_t block) {
        const auto own = pair_limits(plan, pair, m, block);
        const auto edge_limit = route_edges(window, block);
        const auto wrap = !path || !source_wrap
                              ? 1
                              : std::min({path, source_wrap, own.boundary_bytes, edge_limit});
        profile.decompose_wrap_bursts =
            profile.decompose_wrap_bursts || (cut && (sub ? largest : source_wrap) > wrap);
        across = across || (edge && largest > wrap);
        auto policy = packet_window_policy(
            profile,
            {window, own.max_bytes, own.boundary_bytes, own.bytes, wrap, pack,
             plan.flow_group(pair.target, x.flow), std::nullopt},
            target, reaching != all_flows(source), aligned || replay_at_source, align_write, pack);
        policy.replay_wrap_at_source = replay_at_source;
        for (const auto &r : x.routes)
          if (r.size % 4096 && r.base < window.base + window.size && window.base < r.base + r.size)
            if (const auto it = page_masks.find(r.base / 4096);
                it != page_masks.end() && (it->second & ~reaching)) {
              policy.flows = reaching;
              flow_pages.insert(r.base / 4096);
              pages.emplace(r.base / 4096, plan.flow_group(pair.target, x.flow));
            }
        if (holds) {
          outer.emplace_back(std::move(policy), edge_limit);
        } else {
          profile.windows.push_back(std::move(policy));
          window_edges.push_back(edge_limit);
        }
      };
      std::uint64_t held = 0;
      for (const auto &[block, boundary] : x.boundaries) {
        add(block, boundary);
        held += block.size;
      }
      if (held < x.window.size)
        add(x.window, 0);
      profile.serialize = profile.serialize || x.shared;
      bool is_miss_mapping = missed && !missed->stripe && pair.target == missed->target &&
                             !x.routes.empty() && x.flow == missed->target_path &&
                             (!miss.window.size || x.window.size < miss.window.size);
      if (missed && !source.default_target)
        is_miss_mapping = !missed->stripe && missed->target == pair.target && missed->entry == m;
      if (is_miss_mapping)
        miss = holds ? outer.back().first : profile.windows.back();
      if (x.window.size % 4096)
        pages.emplace(x.window.base / 4096, plan.flow_group(pair.target, x.flow));
    }
  }
  for (const auto &stripe : plan.stripes) {
    const auto reaching = stripe_reaches(plan, source.name, stripe);
    if (!reaching)
      continue;
    std::uint64_t min_max = ~std::uint64_t{0};
    std::uint64_t min_boundary = stripe.stripe_bytes;
    std::uint64_t align_bytes = 0, pack = 0, min_path = ~std::uint64_t{0}, min_granule = 0;
    bool all_aligned = true, all_replay = true, all_align_write = true;
    std::vector<unsigned> stripe_groups;
    stripe_groups.reserve(stripe.members.size());
    for (const auto &m : stripe.members) {
      const auto pair_it = std::ranges::find_if(
          plan.pairs, [&](const PairPlan &p) { return p.source == index && p.target == m.target; });
      const auto &target = plan.targets[m.target];
      const auto limits = pair_limits(plan, *pair_it),
                 defaults = target_packet_defaults(plan, m.target);
      const auto sources = wraps[m.target];
      const auto upper = std::min(
          {defaults.max_bytes, sources, target.axi_len_bits ? 16 * defaults.bytes : sources});
      auto path = std::min(std::bit_floor(upper), limits.max_bytes);
      path = path > defaults.bytes ? path : 0;
      min_path = std::min(min_path, path);
      min_max = std::min(min_max, limits.max_bytes);
      auto member_boundary = protocol_boundary(target);
      if (target.protocol == Protocol::Axi4 && target.axi5 &&
          target.axi5->max_transaction_bytes < 4096)
        member_boundary =
            std::min<std::uint64_t>(member_boundary, target.axi5->max_transaction_bytes);
      if (pair_it->boundary_bytes)
        member_boundary = std::min(member_boundary, pair_it->boundary_bytes);
      min_boundary = std::min(min_boundary, member_boundary);
      align_bytes = limits.bytes;
      pack = std::min<std::uint64_t>(profile.data_bits / 8, defaults.bytes);
      all_aligned = all_aligned && wrap_aligned(plan, index, m.target);
      all_replay = all_replay && replays_wrap_at_source(plan, profile, m.target);
      all_align_write = all_align_write && aligns_wrap_writes(plan, source, m.target);
      if (interleave_words(target) > 1) {
        const auto g = *target.read_interleave_size;
        min_granule = min_granule ? std::min<std::uint64_t>(min_granule, g) : g;
      }
      stripe_groups.push_back(plan.flow_group(m.target, m.flow));
    }
    const auto wrap =
        !min_path || !source_wrap ? 1 : std::min({min_path, source_wrap, min_boundary});
    const auto cut_pages = stripe.cut_pages();
    const bool sub = !cut_pages.empty();
    const bool cuts_stripe = stripe.stripe_bytes < 4096 || sub;
    profile.decompose_wrap_bursts = profile.decompose_wrap_bursts || !min_path ||
                                    source_wrap > min_path || (cuts_stripe && largest > wrap) ||
                                    min_granule > 0;
    across = across || (cuts_stripe && largest > wrap);
    Axi4PacketWindow w{stripe.window, min_max, min_boundary,          align_bytes,
                       wrap,          pack,    stripe_groups.front(), std::nullopt};
    w.stripe_bits = static_cast<unsigned>(std::countr_zero(stripe.stripe_bytes));
    w.stripe_groups = std::move(stripe_groups);
    w = packet_window_policy(profile, std::move(w), plan.targets[stripe.members.front().target],
                             reaching != all_flows(source), all_aligned || all_replay,
                             all_align_write, pack);
    w.replay_wrap_at_source = all_replay;
    w.read_granule = min_granule;
    for (const auto page : cut_pages)
      if (const auto it = page_masks.find(page);
          it != page_masks.end() && (it->second & ~reaching)) {
        w.flows = reaching;
        flow_pages.insert(page);
      }
    profile.windows.push_back(std::move(w));
    window_edges.push_back(4096);
    if (stripe.stripe_bytes < 4096)
      profile.serialize = true;
    for (const auto page : cut_pages)
      pages.emplace(page, profile.windows.back().group);
  }
  // A mapping holding others decodes after them, the smaller first.
  std::ranges::stable_sort(outer, {}, [](const auto &w) { return w.first.window.size; });
  for (auto &[w, limit] : outer) {
    profile.windows.push_back(std::move(w));
    window_edges.push_back(limit);
  }
  if (!flow_pages.empty())
    profile.flows = source.id_ranges;
  std::map<std::uint64_t, unsigned> miss_edges;
  // A decode miss is cut as at the implicit_miss mapping or, when the source names its default
  // target, by the limits of a window over the whole space, and answered by the default target.
  if (missed) {
    if (!miss.window.size) {
      const auto pair_it = std::ranges::find_if(plan.pairs, [&](const PairPlan &p) {
        return p.source == index && p.target == missed->target;
      });
      const auto limits = pair_limits(plan, *pair_it),
                 defaults = target_packet_defaults(plan, missed->target);
      const auto pack = std::min<std::uint64_t>(profile.data_bits / 8, defaults.bytes);
      const auto boundary =
          std::max(limits.bytes, std::min(limits.boundary_bytes, missed->window.size));
      miss = {missed->window,
              limits.max_bytes,
              boundary,
              limits.bytes,
              1,
              pack,
              plan.flow_group(missed->target, missed->target_path),
              std::nullopt};
    }
    miss.miss = missed->window;
    miss.exact = false;
    miss.refused = false;
    miss.align_wrap = false;
    miss.align_wrap_write = false;
    miss.replay_wrap_at_source = false;
    miss.ordered_wrap = false;
    miss.read_granule = 0;
    if (source.default_target)
      std::tie(miss.max_bytes, miss.boundary_bytes) =
          named_miss_limits(plan, index, missed->target);
    // A routed miss can start before the next mapped range in the same page. Keep the
    // ordinary packet limits and stop at that entry even when the selected default has a
    // larger mapping. A WRAP can enter a mapping in either direction.
    std::map<std::uint64_t, std::set<unsigned>> entries;
    const bool has_stripes = std::ranges::any_of(plan.stripes, [&](const StripePlan &s) {
      return stripe_reaches(plan, source.name, s) != 0;
    });
    if (has_stripes || !flow_pages.empty()) {
      auto record = [&](const AddressWindow &range) {
        const auto end = range.base + range.size;
        if (range.base % 4096 && (has_stripes || flow_pages.contains(range.base / 4096))) {
          entries[range.base / 4096].insert(range.base % 4096);
          miss_edges[range.base / 4096] |= range.base % 4096;
        }
        if (end % 4096 && (has_stripes || flow_pages.contains(end / 4096)))
          miss_edges[end / 4096] |= end % 4096;
      };
      for (const auto &range : reached_windows_of(plan, index))
        record(range);
      for (const auto &stripe : plan.stripes)
        if (stripe_reaches(plan, source.name, stripe))
          record(stripe.window);
    }
    for (const auto &[page, owner] : pages) {
      auto &w = profile.windows.emplace_back(miss);
      window_edges.push_back(4096);
      w.window = {page * 4096, 4096};
      w.boundary_bytes = std::min<std::uint64_t>(w.boundary_bytes, 4096);
      for (const auto entry : entries[page])
        if (entry % w.boundary_bytes)
          w.miss_stops.push_back(entry);
      profile.serialize = profile.serialize || miss.group != owner;
    }
    if (!flow_pages.empty())
      for (const auto &w : profile.windows)
        if (!w.miss &&
            (flow_pages.contains(w.window.base / 4096) ||
             flow_pages.contains((w.window.base + w.window.size - 1) / 4096)) &&
            (w.group != miss.group ||
             std::ranges::any_of(w.stripe_groups, [&](unsigned g) { return g != miss.group; })))
          profile.serialize = true;
  }
  // Cutting only at cut page edges keeps every WRAP container within its window's boundary.
  if (!profile.decompose_wrap_bursts && across) {
    profile.decompose_wrap_bursts = true;
    for (std::size_t i = 0; i < profile.windows.size(); ++i)
      profile.windows[i].wrap_container_limit =
          std::min({largest, profile.windows[i].boundary_bytes, window_edges[i]});
    miss.wrap_container_limit = std::min(largest, miss.boundary_bytes);
  }
  for (auto &w : profile.windows) {
    const auto it = miss_edges.find(w.window.base / 4096);
    if (w.miss && it != miss_edges.end()) {
      const auto boundary = std::uint64_t{1} << std::countr_zero(it->second);
      w.wrap_container_limit = std::min(w.wrap_container_limit, boundary);
      profile.decompose_wrap_bursts = profile.decompose_wrap_bursts || largest > boundary;
    }
  }
  if (profile.source_miss)
    profile.fallback = miss;
}

Axi4PacketizerProfile packet_profile(const NetworkPlan &plan, unsigned index) {
  const auto &source = plan.sources[index];
  auto profile = burst_fields<Axi4PacketizerProfile>(plan, "s" + std::to_string(index));
  profile.data_bits = source.engine_bits;
  profile.split_narrow = source.split_narrow;
  // An AHB5 face sends aligned beats, and narrow beats only alone, so its packets keep every byte
  // in its lane and their groups pass unchanged.
  profile.carry_groups = data_side(plan, source.axi5, source.data_user_bits);
  if (profile.carry_groups && plan.byte_groups.trace)
    profile.group_trace_bit = plan.byte_groups.trace_bit();
  profile.exclusive_can_cut = false;
  profile.write = !source.read_only; // a read-only source has no write face to cut
  profile.level_bits = plan.burst_level_bits;
  profile.exclusive = plan.exclusive;
  profile.atomic = plan.atomic;
  profile.max_outstanding = source.engine_slots;
  profile.tag_bits = profile.max_outstanding > 1 ? plan.burst_tag_bits : 0;
  profile.pair_tag_bits = profile.max_outstanding > 1 ? plan.burst_pair_tag_bits : 0;
  // The source moves an admission miss into its miss window (initiator_profile) and hands its own
  // addresses over (address_hints).
  if (const auto &missed = plan.route_index.miss_plans[index].route;
      missed && source.protocol != Protocol::Axi4Lite)
    profile.source_miss = missed->window;
  if (plan.observes_miss_address) {
    const auto &missed = plan.route_index.miss_plans[index].route;
    const auto bits = missed ? missed->kept_bits : std::uint64_t{0};
    profile.miss_kept_bits = bits & ((std::uint64_t{1} << source.address_bits) - 1);
  }
  profile.record_bits = plan.burst_record_bits;
  profile.audit_bits = plan.burst_audit_bits;
  // A width clamp behind plans its pieces from the hints.
  profile.packet_hints = source.clamp.has_value();
  packet_windows(plan, index, profile);
  wishbone_packet_limits(plan, profile);
  miss_drop_flags(source, profile);
  // Behind a packets pipe the packet waits at the request merger (as the pipe already holds it).
  const auto packets_pipe = [](const EndpointPipe &pipe) {
    return pipe.name.ends_with("packets/write") || pipe.name.ends_with("packets/read");
  };
  if (profile.serialize && std::ranges::any_of(source.pipes, packets_pipe))
    std::tie(profile.serialize, profile.merger_holds) = std::pair{false, true};
  // The pipe lies ahead of the pool. A width clamp keeps at most packet_depth packets of a burst.
  if (source.split_narrow && !source.clamp)
    for (const auto &pipe : source.pipes)
      if (pipe.name.ends_with("packets/write"))
        profile.unpooled_packets = pipe.mode.slot_count();
  const bool atomic_face = source.external_protocol == Protocol::Axi5 && source.atomics();
  const bool shared_payload = (!profile.atomic && !source.atomics()) || atomic_face;
  profile.reuse_r_data =
      profile.max_outstanding > 1 && !source.clamp.has_value() && !profile.carry_groups &&
      !profile.memory_tags && shared_payload && !profile.extended_read_ok &&
      profile.result_bits == 2 && !source.translation_target && !exact_packets(plan, index) &&
      !reads_granule_target(plan, index) && !source.apb && !source.ahb &&
      source.protocol != Protocol::Axi4Lite && source.external_protocol != Protocol::Wishbone &&
      source.external_protocol != Protocol::TlUl && source.external_protocol != Protocol::TlUh;
  const auto w_backward_pipe = [](const EndpointPipe &pipe) {
    return pipe.name.ends_with("/pipe/w") && pipe.mode.slice == PipeSlice::Backward &&
           pipe.mode.bypass_port.empty() && !pipe.mode.ungated;
  };
  const auto ports = axi5_request_ports(source.axi5);
  profile.reuse_w_pipe =
      profile.write && !profile.carry_groups && !profile.memory_tags && shared_payload &&
      !exact_packets(plan, index) && !source.axi3 && !source.apb && !source.ahb &&
      source.protocol == Protocol::Axi4 && source.external_protocol != Protocol::Wishbone &&
      source.external_protocol != Protocol::TlUl && source.external_protocol != Protocol::TlUh &&
      !plan.decodes_modes(index) && source.engine_slots > 1 &&
      !(source.axi5 && source.axi5->mte != Axi5Tagging::None) && !ports.write_deferrable &&
      !ports.has_dataless_write() && !axi5_data_ports(source.axi5, source.data_user_bits).any() &&
      std::ranges::any_of(source.pipes, w_backward_pipe);
  return profile;
}

// A 64-byte or 128-byte transport word as wide as the target's word, with no width adapter on any
// link and only AXI4 sources of the same width.
bool wide_uniform_target(const NetworkPlan &plan, unsigned index) {
  const auto &target = plan.targets[index];
  const bool uniform = std::ranges::none_of(plan.links, [](const LinkPlan &link) {
    return std::ranges::any_of(
        link.stages, [](const StagePlan &stage) { return stage.kind == StageKind::Adapter; });
  });
  return uniform && plan.transport_word_bytes > 32 &&
         plan.transport_word_bytes == endpoint_word(plan, target.name) &&
         same_width_skips_upsize(plan, index) &&
         std::ranges::all_of(reaching_sources(plan, target.name), [&](unsigned si) {
           return plan.sources[si].external_protocol == Protocol::Axi4;
         });
}
// The merge of a wide uniform target keeps the start words of its interleaved reads in shared
// stores, filled from the outlet's held word (Axi4UpsizeProfile::held_hint).
static bool shares_start_words(const NetworkPlan &plan, unsigned index) {
  const auto &target = plan.targets[index];
  return target.upsize && wide_uniform_target(plan, index) && joined_target(plan, target) &&
         target.outstanding > 1 && !joins_directly(target);
}
// Whether a read that replays its start word can reach the target: a WRAP of beats narrower than
// the word over more than one word, starting inside a word. Every reaching source is an AXI4 port
// as wide as the word, so such a WRAP has at least four beats of at most half a word. A source
// whose AxLEN port holds no more than two beats, or that never reads, cannot send one.
static bool replays_start_words(const NetworkPlan &plan, unsigned index) {
  const auto &target = plan.targets[index];
  if (target.write_only)
    return false;
  const auto word = endpoint_word(plan, target.name);
  const auto span = 2 * std::uint64_t{word};
  return std::ranges::any_of(reaching_sources(plan, target.name), [&](unsigned si) {
    const auto &source = plan.sources[si];
    if (source.write_only || source.axi_len_bits.value_or(8) < 2)
      return false;
    const auto packets = packet_profile(plan, si);
    const auto space = std::uint64_t{1} << source.address_bits;
    // Four half-word beats starting half a word into an aligned two-word container need
    // replay. Intersect each owned route with the source range and the first matching
    // packet policy. A larger declared window can be hidden throughout that range. Such a
    // read reaches this target whole when its start is here and the splitter keeps its
    // container whole, as the splitter's WRAP cut decides.
    const auto half = std::uint64_t{word} / 2;
    auto fits = [&](AddressWindow route, std::uint64_t plane) {
      auto at = route.base;
      const auto end = std::min(at + route.size, plane + space);
      while (at < end) {
        auto next = end;
        for (const auto &w : packets.windows) {
          if (w.window.base > at) {
            next = std::min(next, w.window.base);
            continue;
          }
          const auto top = w.window.base + w.window.size;
          if (top <= at)
            continue;
          next = std::min(next, top);
          auto start = (at + half - 1) & ~(half - 1);
          start += (start % word) != 0 ? 0 : half;
          if (!w.miss && start < next &&
              (!packets.decompose_wrap_bursts || w.wrap_container_limit >= span))
            return true;
          break;
        }
        at = next;
      }
      return false;
    };
    const auto mapping_fits = [&](const auto &m) {
      const auto plane = std::uint64_t{m.plane} << plan.plane_shift;
      return reaching_flows(plan, source.name, target.name, m.flow) &&
             std::ranges::any_of(m.routes,
                                 [&](const AddressWindow &route) { return fits(route, plane); });
    };
    if (std::ranges::any_of(target.mappings, mapping_fits))
      return true;
    // Later stripes of this member have the same policy and higher addresses.
    return std::ranges::any_of(target.stripes, [&](const TargetStripePlan &s) {
      return reaching_flows(plan, source.name, target.name, s.flow) &&
             fits(stripe_miss_window(s), 0);
    });
  });
}
std::optional<unsigned> wrap_start_words(const NetworkPlan &plan, unsigned index) {
  if (!shares_start_words(plan, index))
    return std::nullopt;
  if (!replays_start_words(plan, index))
    return 0U;
  const auto &target = plan.targets[index];
  return target.wrap_start_words.value_or(default_wrap_start_words(target.outstanding));
}
Status check_wrap_start_words(const NetworkPlan &plan) {
  for (unsigned index = 0; index < plan.targets.size(); ++index) {
    const auto &target = plan.targets[index];
    if (!target.wrap_start_words)
      continue;
    const auto field = "targets." + target.name + ".wrap_start_words";
    if (!shares_start_words(plan, index))
      return Status::failure(
          error("NCL_TARGET_WRAP_START_WORDS", field,
                "wrap_start_words requires a target merge with shared start words for interleaved "
                "AXI4 reads on a uniform 64-byte or 128-byte path"));
    if (!replays_start_words(plan, index))
      return Status::failure(
          error("NCL_TARGET_WRAP_START_WORDS", field,
                "No reaching source can send a multi-word WRAP read that starts inside a word, "
                "so the target keeps no start words"));
  }
  return Status::success({});
}
Axi4UpsizeProfile upsize_profile(const NetworkPlan &plan, unsigned index) {
  auto profile = burst_fields<Axi4UpsizeProfile>(plan, "t" + std::to_string(index));
  const auto &target = plan.targets[index];
  profile.data_bits = endpoint_word(plan, target.name) * 8;
  if (plan.levels() && !target.axqos_levels.empty())
    profile.level_bits = plan.burst_level_bits;
  profile.response_run_bits = plan.response_run_bits();
  profile.decode_packets = plan.failure_classes;
  profile.decode_flag = decode_flag(plan);
  profile.exclusive = plan.exclusive;
  profile.atomic = plan.atomic;
  profile.tag_bits = plan.burst_tag_bits;
  profile.pair_tag_bits = plan.burst_pair_tag_bits;
  profile.max_outstanding = plan.targets[index].outstanding;
  profile.arrival = arrival_block(plan, plan.targets[index]);
  profile.joined = joined_target(plan, plan.targets[index]);
  profile.split_replay_select = wide_uniform_target(plan, index);
  profile.held_hint = shares_start_words(plan, index);
  profile.start_words = wrap_start_words(plan, index).value_or(0);
  profile.read_only = plan.targets[index].read_only;
  profile.carry_groups = moves_groups(plan, plan.targets[index]);
  profile.saved_user =
      plan.targets[index].protocol == Protocol::AhbLite && plan.targets[index].response_user_bits;
  return profile;
}

// A route changes width if any link inserts a serializer or deserializer, including
// the stages around an explicit link word between two equal-width nodes.
static std::set<std::string> targets_with_adapted_routes(const NetworkPlan &plan) {
  std::set<std::string> links, targets;
  for (const auto &link : plan.links)
    if (std::ranges::any_of(link.stages,
                            [](const StagePlan &s) { return s.kind == StageKind::Adapter; }))
      links.insert(link.name);
  if (links.empty())
    return targets;
  for (const auto *graph : plan.exchange.graphs()) {
    const auto scope = graph->scope();
    for (const auto &route : graph->routes) {
      const auto &target = graph->graph.response ? route.entry : route.exit;
      if (targets.contains(target))
        continue;
      const auto uses_adapter = [&](const auto &from, const auto &to) {
        return links.contains(scope + from + ">" + to);
      };
      const auto &nodes = route.nodes;
      if (uses_adapter(route.entry, nodes.front()) || uses_adapter(nodes.back(), route.exit) ||
          std::ranges::adjacent_find(nodes, uses_adapter) != nodes.end())
        targets.insert(target);
    }
  }
  return targets;
}

// In per-endpoint width mode every reached AXI4 target that does not qualify for same-width
// source-side WRAP alignment, and every AHB target wider than a source it serves, merges narrow
// bursts into target words, whatever their AxCACHE. On a network as wide as its targets, a target
// merges them from a narrower source whose longest packet holds more source words than the
// target's longest burst (2^len beats at an AXI4 target, 16 at an AHB target).
std::set<std::string> upsize_targets(const NetworkPlan &plan) {
  std::set<std::string> out;
  if (plan.per_target) {
    const auto adapted = targets_with_adapted_routes(plan);
    for (unsigned ti = 0; ti < plan.targets.size(); ++ti) {
      const auto &tp = plan.targets[ti];
      if (tp.protocol != Protocol::Axi4 && tp.protocol != Protocol::AhbLite)
        continue;
      const auto sources = reaching_sources(plan, tp.name);
      if (sources.empty())
        continue;
      if (tp.protocol == Protocol::Axi4 && !compact_axi_target(tp)) {
        // A packed burst holds a packetizer context through its last source beat.
        const bool needs_target_contexts = std::ranges::any_of(sources, [&](unsigned si) {
          return plan.sources[si].engine_slots > piece_count::kInFlight;
        });
        if (needs_target_contexts || adapted.contains(tp.name) ||
            !same_width_skips_upsize(plan, ti))
          out.insert(tp.name);
      } else {
        const auto word = endpoint_word(plan, tp.name);
        if (std::ranges::any_of(sources, [&](unsigned si) {
              return endpoint_word(plan, plan.sources[si].name) < word;
            }))
          out.insert(tp.name);
      }
    }
    return out;
  }
  for (const auto &pair : plan.pairs) {
    const auto &source = plan.sources[pair.source];
    const auto &target = plan.targets[pair.target];
    const bool axi = target.protocol == Protocol::Axi4;
    const std::uint64_t bytes = source.engine_bits / 8;
    if ((!axi && target.protocol != Protocol::AhbLite) || bytes >= endpoint_word(plan, target.name))
      continue;
    const auto words =
        std::min(bytes << source.axi_len_bits.value_or(0), pair_limits(plan, pair).max_bytes) /
        bytes;
    if (words > (axi ? std::uint64_t{1} << target.axi_len_bits.value() : 16U))
      out.insert(target.name);
  }
  return out;
}
// The default ID width of an AXI4 target: the widest source ID with bits to count the sources above
// it when several bursts are in flight or the target monitors exclusive access itself.
unsigned whole_target_id_bits(const NetworkPlan &plan, const TargetPlan &target) {
  Axi4OutletProfile outlet;
  outlet.id_bits = plan.burst_id_bits;
  outlet.max_outstanding = target.outstanding > 1 ? 2 : 1;
  outlet.id_sources = reaching_sources(plan, target.name);
  outlet.exclusive_target = target.exclusive;
  outlet.atomic_target = target.atomic;
  outlet.flows = target.flows;
  return axi4_outlet_id_bits(outlet);
}
// A port narrower than its field layout folds the transaction word across the sequence bits.
bool folds_target_id(const NetworkPlan &plan, unsigned target) {
  const auto &tp = plan.targets[target];
  return tp.id_bits.value_or(0) != 0 &&
         (tp.id_policy == TargetIdPolicy::Folded ||
          (tp.id_policy == TargetIdPolicy::Automatic &&
           tp.id_bits.value() < plan.route_index.target_id_layouts[target].bits()));
}
// The ID bits an AXI4 target must have: those of its flow number plus the owner flags of the
// exclusive accesses a target monitor tells apart.
unsigned least_target_id_bits(const TargetPlan &target) {
  return target.flow_bits() + (target.exclusive.mode == ExclusiveAccess::Target
                                   ? static_cast<unsigned>(target.exclusive.id_flags.size())
                                   : 0U);
}
bool lite_target(const NetworkPlan &plan, const std::string &target) {
  return plan.target(target).protocol == Protocol::Axi4Lite;
}
bool joins_paths(const NetworkPlan &plan, const TargetPlan &target) {
  return plan.exchange.split_endpoint(target.name, false) &&
         (ahb_target(plan, target.name) || apb_target(plan, target.name) ||
          lite_target(plan, target.name));
}
// Targets served by the shared dedicated outlet engine rather than an AXI4 burst outlet.
bool dedicated_protocol(Protocol protocol) {
  return protocol_caps(protocol).egress && protocol != Protocol::Axi4;
}
// The mode windows of a source: the global windows of the conditional mappings of the targets
// it reaches, by base, adjacent ones of one plane merged.
static void mode_windows(const NetworkPlan &plan, unsigned index, Axi4InitiatorProfile &profile) {
  std::vector<ModeWindow> out;
  for (const auto &pair : plan.pairs)
    for (const auto &m : plan.targets[pair.target].mappings)
      if (pair.source == index && m.plane) {
        ModeWindow w{{m.window.base - (std::uint64_t{m.plane} << plan.plane_shift), m.window.size},
                     0,
                     0,
                     m.plane};
        for (const auto &[flag, value] : m.when) {
          const auto bit = selector_bit(plan, flag);
          w.care |= bit;
          w.value |= value ? bit : 0U;
        }
        out.push_back(w);
      }
  if (out.empty())
    return;
  std::ranges::sort(out, {}, [](const ModeWindow &w) { return std::pair{w.window.base, w.plane}; });
  auto &windows = profile.mode_windows;
  for (const auto &w : out)
    if (!windows.empty() && windows.back().plane == w.plane &&
        windows.back().window.base + windows.back().window.size == w.window.base)
      windows.back().window.size += w.window.size;
    else
      windows.push_back(w);
  profile.address_selector_bits = static_cast<unsigned>(plan.address_selectors.size());
  profile.plane_shift = plan.plane_shift;
  profile.plane_bits = plan.plane_bits;
}

// Only a reachable read channel that can issue the entire line is eligible. The
// route windows already account for overlapping mappings and address modes.
static void cmo_windows(const NetworkPlan &plan, unsigned index, Axi4InitiatorProfile &profile) {
  const auto &source = plan.sources[index];
  const bool want_cmo = profile.axi5_ports.read_cmo;
  const bool want_sc = profile.axi5_ports.shareable_cache;
  for (const auto &pair : plan.pairs) {
    const auto &target = plan.targets[pair.target];
    if (pair.source != index || !admits_target(source, target) || target.write_only || !target.axi5)
      continue;
    const bool has_cmo = want_cmo && target.axi5->cmo_on_read;
    const bool has_sc = want_sc && target.axi5->shareable_cache;
    if (!has_cmo && !has_sc)
      continue;
    bool sc_ok = has_sc;
    if (sc_ok) {
      const auto limits = pair_limits(plan, pair);
      if (limits.max_bytes < shareable::line_bytes || limits.boundary_bytes < shareable::line_bytes)
        sc_ok = false;
    }
    if (!has_cmo && !sc_ok)
      continue;
    for (const auto &mapping : target.mappings) {
      const auto flows = reaching_flows(plan, source.name, target.name, mapping.flow);
      if (!flows)
        continue;
      constexpr auto mask = std::uint64_t{shareable::line_bytes - 1};
      for (const auto &window : mapping.routes) {
        const auto base = (window.base + mask) & ~mask;
        const auto end = (window.base + window.size) & ~mask;
        if (base < end)
          profile.cmo_windows.push_back({{base, end - base},
                                         flows == all_flows(source) ? 0 : flows,
                                         target.axi5->shareable.value_or(false),
                                         target.axi5->persist_cmo,
                                         has_cmo,
                                         sc_ok});
      }
    }
  }
  if (std::ranges::any_of(profile.cmo_windows, [](const CmoWindow &w) { return w.flows != 0; }))
    profile.flows = source.id_ranges;
}
static unsigned target_write_caps(const TargetPlan &target, bool cuts_line) {
  if (target.read_only || !target.axi5)
    return 0;
  const auto &a = *target.axi5;
  unsigned caps = 0;
  if (a.cmo_on_write)
    caps |= write_cap_cmo;
  if (a.write_plus_cmo)
    caps |= write_cap_plus_cmo;
  if (a.persist_cmo)
    caps |= write_cap_persist;
  if (a.cache_stash == Axi5CacheStash::Basic || a.cache_stash == Axi5CacheStash::Full)
    caps |= write_cap_stash_basic;
  if (a.cache_stash == Axi5CacheStash::Full)
    caps |= write_cap_stash_full;
  if (a.prefetch)
    caps |= write_cap_prefetch;
  if (a.write_zero)
    caps |= write_cap_write_zero;
  if (a.invalidate_hint)
    caps |= write_cap_invalidate_hint;
  if (a.write_deferrable && !cuts_line)
    caps |= write_cap_deferrable;
  if (a.shareable.value_or(false))
    caps |= write_cap_shareable;
  if (a.shareable_cache && !cuts_line)
    caps |= write_cap_shareable_cache;
  if ((a.write_no_snoop_full || a.shareable_cache) && !cuts_line)
    caps |= write_cap_no_snoop_full;
  if (a.cache_stash == Axi5CacheStash::Full && a.untranslated != Axi5Untranslated::None)
    caps |= write_cap_stash_trans;
  if (a.unstash_translation)
    caps |= write_cap_unstash_trans;
  return caps;
}
static void write_op_windows(const NetworkPlan &plan, unsigned index,
                             Axi4InitiatorProfile &profile) {
  const auto &source = plan.sources[index];
  for (const auto &pair : plan.pairs) {
    const auto &target = plan.targets[pair.target];
    if (pair.source != index || !admits_target(source, target) || target.read_only)
      continue;
    const auto limits = pair_limits(plan, pair);
    const bool cuts_line =
        limits.max_bytes < shareable::line_bytes || limits.boundary_bytes < shareable::line_bytes;
    const unsigned caps = target_write_caps(target, cuts_line);
    for (const auto &mapping : target.mappings) {
      const auto flows = reaching_flows(plan, source.name, target.name, mapping.flow);
      if (!flows)
        continue;
      const auto flow_mask = flows == all_flows(source) ? 0 : flows;
      constexpr auto mask = std::uint64_t{shareable::line_bytes - 1};
      for (const auto &window : mapping.routes) {
        const auto base = (window.base + mask) & ~mask;
        const auto end = (window.base + window.size) & ~mask;
        if (base == window.base && end == window.base + window.size && base < end) {
          profile.write_op_windows.push_back({window, flow_mask, caps | write_cap_line_ok});
        } else {
          if (base < end)
            profile.write_op_windows.push_back(
                {{base, end - base}, flow_mask, caps | write_cap_line_ok});
          if (window.base < base)
            profile.write_op_windows.push_back(
                {{window.base, std::min(window.base + window.size, base) - window.base},
                 flow_mask,
                 caps});
          if (end < window.base + window.size && base < end)
            profile.write_op_windows.push_back(
                {{end, window.base + window.size - end}, flow_mask, caps});
        }
      }
    }
  }
  if (std::ranges::any_of(profile.write_op_windows,
                          [](const WriteOpWindow &w) { return w.flows != 0; }))
    profile.flows = source.id_ranges;
}
Axi4InitiatorProfile initiator_profile(const NetworkPlan &plan, unsigned index) {
  const auto &sp = plan.sources[index];
  const auto &source = sp.name;
  Axi4InitiatorProfile profile{
      "s" + std::to_string(index),        sp.engine_bits, 32,   plan.burst_id_bits,
      std::min(8U, plan.packet_len_bits), true,           true, plan.source_bits};
  profile.packet_len_bits = plan.packet_len_bits;
  profile.result_bits = plan.result_bits();
  profile.extended_read_ok = plan.extended_read_ok;
  profile.memory_tags = plan.memory_tags;
  profile.tag_match = plan.tag_match;
  profile.mte = sp.axi5 ? sp.axi5->mte : Axi5Tagging::None;
  profile.transfault = sp.axi5 && sp.axi5->untranslated >= Axi5Untranslated::V2;
  profile.bresp_bits = profile.transfault || (sp.axi5 && sp.axi5->write_deferrable) ? 3U : 2U;
  profile.rresp_bits =
      profile.transfault || (sp.axi5 && (sp.axi5->prefetch || sp.axi5->shareable_cache)) ? 3U : 2U;
  profile.address_bits = sp.address_bits;
  bool wide_reach = plan.transport_word_bytes > 32 && sp.external_protocol == Protocol::Axi4;
  for (unsigned ti = 0; wide_reach && ti < plan.targets.size(); ++ti)
    if (const auto from = reaching_sources(plan, plan.targets[ti].name);
        std::ranges::find(from, index) != from.end())
      wide_reach = wide_uniform_target(plan, ti);
  profile.early_r_data = wide_reach;
  profile.transport_address_bits = plan.burst_address_bits;
  profile.start_address = true;
  profile.local_decode_miss = local_decode_miss(plan, index);
  profile.slverr_only = !plan.failure_classes || sp.slverr_only ||
                        (profile.local_decode_miss && sp.external_protocol == Protocol::Wishbone);
  profile.lite = sp.protocol == Protocol::Axi4Lite;
  profile.apb = sp.apb;
  profile.apb_data_bits = sp.apb_bits;
  // PWUSER and PRUSER of an APB5 face, HWUSER and HRUSER of an AHB5 face; an AXI5 face takes
  // data_ports.
  profile.data_user_port_bits = sp.apb || sp.ahb5 ? sp.data_user_bits : 0;
  profile.ahb = sp.ahb;
  profile.axi3 = sp.axi3;
  profile.tilelink_uh = sp.external_protocol == Protocol::TlUh;
  profile.tilelink = sp.external_protocol == Protocol::TlUl || profile.tilelink_uh;
  profile.tl_max_transfer_bytes = sp.tl_max_transfer_bytes;
  profile.tl_message_slots = sp.tl_message_slots;
  profile.tl_source_bits = sp.tl_source_bits;
  profile.tl_size_bits = sp.tl_size_bits;
  profile.tl_sink_bits = sp.tl_sink_bits;
  profile.port_pipes = !profile.tilelink && !sp.ahb && !sp.apb &&
                       sp.protocol != Protocol::Axi4Lite &&
                       sp.external_protocol != Protocol::Wishbone;
  // A full AXI4 source admits whole pages; its splitter sends the misses of a cut page on.
  // A window of a target flow reached by some route classes of a source of several admits those
  // alone.
  auto &admitted = profile.admitted_windows.emplace();
  std::vector<std::uint64_t> masks;
  bool rounded = false;
  const auto record_decode = [&](AddressWindow window, std::uint64_t mask, bool rounds) {
    if (profile.axi3 && !profile.slverr_only) {
      rounded |= rounds;
      profile.axi3_decode_windows.emplace_back(window, mask == all_flows(sp) ? 0 : mask);
    }
  };
  for (const auto &pair : plan.pairs)
    if (pair.source == index && admits_target(sp, plan.targets[pair.target]))
      for (const auto &m : plan.targets[pair.target].mappings) {
        const auto mask = reaching_flows(plan, source, plan.targets[pair.target].name, m.flow);
        if (!mask)
          continue;
        for (const auto &r : m.routes) {
          const AddressWindow page{r.base / 4096 * 4096, 4096};
          record_decode(r, mask, r.size % 4096 != 0);
          if (r.size % 4096 && !profile.lite) {
            profile.crossing = sp.outstanding > 1;
            if (const auto at = std::ranges::find(admitted, page); at == admitted.end()) {
              admitted.push_back(page);
              masks.push_back(mask);
            } else {
              masks[static_cast<std::size_t>(at - admitted.begin())] |= mask;
            }
          } else {
            admitted.push_back(r);
            masks.push_back(mask);
          }
        }
      }
  for (const auto &stripe : plan.stripes) {
    const auto mask = stripe_reaches(plan, source, stripe);
    if (!mask)
      continue;
    if (stripe.stripe_bytes < 4096 && !profile.lite)
      profile.crossing = sp.outstanding > 1;
    const auto page = stripe.admitted_pages();
    record_decode(stripe.window, mask, page != stripe.window);
    if (page != stripe.window && !profile.lite) {
      profile.crossing = sp.outstanding > 1;
      if (const auto at = std::ranges::find(admitted, page); at == admitted.end()) {
        admitted.push_back(page);
        masks.push_back(mask);
      } else {
        masks[static_cast<std::size_t>(at - admitted.begin())] |= mask;
      }
    } else {
      admitted.push_back(stripe.window);
      masks.push_back(mask);
    }
  }
  if (!rounded)
    profile.axi3_decode_windows.clear();
  else
    profile.flows = sp.id_ranges;
  if (std::ranges::any_of(masks, [&](std::uint64_t m) { return m != all_flows(sp); })) {
    profile.admitted_flows = masks;
    profile.flows = sp.id_ranges;
  }
  // The destinations are the routing windows in target order; a miss takes the default target's
  // first.
  if (const auto missed = miss_route(plan, source)) {
    profile.miss_window = missed->window;
    if (plan.observes_miss_address)
      profile.miss_kept = Axi4InitiatorProfile::MissKept{missed->kept_base, missed->kept_bits};
    profile.record_bits = plan.burst_record_bits;
    profile.audit_bits = plan.burst_audit_bits;
    if (sp.outstanding > 1) {
      const auto routes = plan.windows();
      if (const auto it = std::ranges::find(routes, *profile.miss_window); it != routes.end()) {
        profile.miss_destination = static_cast<unsigned>(it - routes.begin());
      } else {
        const auto sit = std::ranges::find_if(plan.stripes, [&](const StripePlan &s) {
          return profile.miss_window->base >= s.window.base &&
                 profile.miss_window->base - s.window.base < s.window.size;
        });
        if (sit != plan.stripes.end())
          profile.miss_destination =
              sit->destination_base +
              static_cast<unsigned>((profile.miss_window->base - sit->window.base) /
                                    sit->stripe_bytes);
      }
    }
  }
  profile.exclusive = plan.exclusive;
  if (!profile.lite && !sp.read_only && !sp.write_only)
    profile.exclusive_windows = exclusive_windows(plan, source);
  // Exclusive shape and packet limits both apply. A decode miss reaches no target.
  if (sp.packets && !profile.lite)
    for (const auto packets = packet_profile(plan, index); const auto &x : packets.windows)
      profile.lock_windows.push_back({x.window, x.max_bytes, x.boundary_bytes, x.align_bytes,
                                      !x.miss && (x.max_bytes < 128 || x.boundary_bytes < 128 ||
                                                  std::ranges::none_of(
                                                      profile.exclusive_windows,
                                                      [&](const ExclusiveWindow &e) {
                                                        return x.window.base - e.window.base <
                                                               e.window.size;
                                                      }))});
  profile.late_id_binding = sp.qos.picks() && sp.pooled && sp.outstanding > 1 &&
                            std::ranges::any_of(sp.pipes, [](const auto &pipe) {
                              return pipe.name.ends_with("/pipe/packets");
                            });
  profile.tag_bits = plan.burst_tag_bits;
  profile.user_bits = plan.burst_user_bits;
  profile.response_user_bits = plan.burst_response_user_bits;
  profile.data_user_bits_per_byte = plan.data_user_bits_per_byte;
  profile.byte_groups = plan.byte_groups;
  profile.data_ports = axi5_data_ports(sp.axi5, sp.data_user_bits);
  profile.carry_groups = data_side(plan, sp.axi5, sp.data_user_bits);
  profile.echo = axi5_echo_ports(sp.axi5);
  profile.ahb5 = sp.ahb5;
  profile.hmaster_bits = sp.hmaster_bits;
  profile.hprot_bits = sp.hprot_bits;
  profile.hnonsec = sp.hnonsec;
  profile.hexcl = sp.hexcl;
  profile.ahb5_pair = plan.ahb5_pair;
  profile.ahb5_metadata_bits = plan.ahb5 ? 8 + plan.hmaster_bits : 0;
  profile.user_port_bits = sp.user_bits;
  profile.response_user_port_bits = sp.response_user_bits;
  profile.user_flags = sp.user_flags;
  profile.axi5_ports = axi5_request_ports(sp.axi5);
  profile.axi5_ports.atomic = sp.atomics();
  profile.axi5_attributes = plan.axi5_attributes;
  profile.atomic = plan.atomic;
  profile.pair_tag_bits = plan.burst_pair_tag_bits;
  if (profile.axi5_ports.atomic && !profile.lite && !sp.read_only && !sp.write_only) {
    profile.atomic_windows = atomic_windows(plan, index);
    if (std::ranges::any_of(profile.atomic_windows,
                            [](const AtomicWindow &w) { return w.flows != 0; }))
      profile.flows = sp.id_ranges;
    profile.read_choice =
        plan.atomic && sp.pooled && !sp.clamp && !plan.exchange.split_endpoint(sp.name, true);
  }
  if (profile.axi5_ports.read_cmo || profile.axi5_ports.shareable_cache)
    cmo_windows(plan, index, profile);
  if (profile.needs_write_op_windows())
    write_op_windows(plan, index, profile);
  profile.audit_flags = sp.audit_flags;
  profile.level_bits = plan.burst_level_bits;
  profile.axqos_map = sp.qos.axqos_map;
  profile.source_lock = sp.packets && (sp.split_narrow || exact_packets(plan, index));
  profile.address_hints = sp.packets && !profile.lite && profile.miss_window;
  mode_windows(plan, index, profile);
  if (sp.outstanding > 1) {
    // The issue-order destination decode uses the request routing
    // windows; an unadmitted address takes the default target's first.
    profile.max_outstanding = sp.engine_slots;
    profile.bound_ids = sp.outstanding_ids;
    profile.destinations = plan.windows();
    const auto reached = reached_windows_of(plan, index);
    for (unsigned k = 0; k < profile.destinations.size(); ++k)
      if (std::ranges::find(reached, profile.destinations[k]) == reached.end())
        profile.hidden_destinations.push_back(k);
    for (const auto &stripe : plan.stripes)
      profile.stripe_destinations.push_back(
          {stripe.window, static_cast<unsigned>(std::countr_zero(stripe.stripe_bytes)),
           static_cast<unsigned>(stripe.members.size()), stripe.destination_base,
           stripe_reaches(plan, source, stripe) == 0});
    const auto page_masks = cut_page_flow_masks(plan, index);
    if (!page_masks.empty()) {
      std::map<std::pair<std::uint64_t, std::uint64_t>, std::uint64_t> route_flows;
      for (const auto &pair : plan.pairs)
        if (pair.source == index && admits_target(sp, plan.targets[pair.target]))
          for (const auto &m : plan.targets[pair.target].mappings) {
            const auto mask = reaching_flows(plan, source, plan.targets[pair.target].name, m.flow);
            if (!mask)
              continue;
            for (const auto &r : m.routes)
              if (r.size % 4096)
                if (const auto it = page_masks.find(r.base / 4096);
                    it != page_masks.end() && (it->second & ~mask))
                  route_flows[{r.base, r.size}] = mask;
          }
      if (!route_flows.empty()) {
        profile.destination_flows.resize(profile.destinations.size(), 0);
        for (unsigned k = 0; k < profile.destinations.size(); ++k)
          if (const auto it =
                  route_flows.find({profile.destinations[k].base, profile.destinations[k].size});
              it != route_flows.end())
            profile.destination_flows[k] = it->second;
        profile.flows = sp.id_ranges;
      }
      for (std::size_t si = 0; si < plan.stripes.size(); ++si) {
        const auto &stripe = plan.stripes[si];
        const auto mask = stripe_reaches(plan, source, stripe);
        if (!mask)
          continue;
        for (const auto page : stripe.cut_pages())
          if (const auto it = page_masks.find(page);
              it != page_masks.end() && (it->second & ~mask)) {
            profile.stripe_destinations[si].flows = mask;
            profile.flows = sp.id_ranges;
            break;
          }
      }
    }
  }
  if (sp.translation_target) {
    const auto &tt = plan.target(*sp.translation_target);
    const bool v34 = axi5_request_ports(sp.axi5).mmu_valid;
    profile.translation_always = !v34;
    profile.translation_by_valid = v34;
    if (sp.outstanding > 1) {
      const auto routes = tt.routes();
      if (!routes.empty())
        profile.translation_destination = static_cast<unsigned>(
            std::ranges::find(profile.destinations, routes.front()) - profile.destinations.begin());
    }
    if (!profile.lite && !sp.read_only && !sp.write_only)
      profile.translation_exclusive = target_exclusive_window(plan, source, tt);
    if (sp.packets && !profile.lite)
      if (const auto packets = packet_profile(plan, index); packets.translation_window) {
        const auto &tw = *packets.translation_window;
        profile.translation_lock_window = LockWindow{
            {},
            tw.max_bytes,
            tw.boundary_bytes,
            tw.align_bytes,
            tw.max_bytes < 128 || tw.boundary_bytes < 128 || !profile.translation_exclusive};
      }
    bool tr_cuts_line = false;
    if (const auto ti = target_position(plan, tt.name))
      for (const auto &pair : plan.pairs)
        if (pair.source == index && pair.target == *ti) {
          const auto limits = pair_limits(plan, pair);
          tr_cuts_line = limits.max_bytes < shareable::line_bytes ||
                         limits.boundary_bytes < shareable::line_bytes;
        }
    if (profile.axi5_ports.read_cmo && !tt.write_only && tt.axi5 && tt.axi5->cmo_on_read) {
      profile.translation_cmo_shareable = tt.axi5->shareable.value_or(false);
      profile.translation_cmo_persist = tt.axi5->persist_cmo;
    }
    if (profile.axi5_ports.shareable_cache && !tt.write_only && tt.axi5 &&
        tt.axi5->shareable_cache && !tr_cuts_line)
      profile.translation_shareable_cache = true;
    if (profile.needs_write_op_windows() && !tt.read_only)
      profile.translation_write_caps = target_write_caps(tt, tr_cuts_line) | write_cap_line_ok;
  }
  return profile;
}
// The mappings an outlet decodes, in base order.
static std::vector<AddressMapping> outlet_mappings(const TargetPlan &tp) {
  std::vector<AddressMapping> out;
  for (const auto &m : tp.mappings)
    std::ranges::transform(m.routes, std::back_inserter(out), [&](const AddressWindow &r) {
      return AddressMapping{.base = r.base,
                            .size = r.size,
                            .local_address = m.local_base + (r.base - m.window.base),
                            .flow = m.flow,
                            .region = m.region};
    });
  std::ranges::sort(out, {}, &AddressMapping::base);
  return out;
}
static std::vector<mapping_decode::StripeMemberMapping> outlet_stripes(const TargetPlan &tp) {
  std::vector<mapping_decode::StripeMemberMapping> out;
  out.reserve(tp.stripes.size());
  std::ranges::transform(tp.stripes, std::back_inserter(out), [](const TargetStripePlan &s) {
    return mapping_decode::StripeMemberMapping{s.window.base, s.window.size, s.stripe_bytes,
                                               s.local_base,  s.members,     s.member_index,
                                               s.flow};
  });
  return out;
}
// The aligned block holding a target's routing windows widened to whole pages, with the page
// above them when `above`; none when that reaches the top of the global address space.
static AddressBlock page_block(const NetworkPlan &plan, const TargetPlan &tp, bool above) {
  std::uint64_t lo = ~std::uint64_t{0}, hi = 0;
  for (const auto &r : tp.routes()) {
    lo = std::min(lo, r.base / 4096 * 4096);
    hi = std::max(hi, (r.base + r.size + 4095) / 4096 * 4096 + (above ? 4096 : 0));
  }
  for (const auto &s : tp.stripes) {
    lo = std::min(lo, s.window.base / 4096 * 4096);
    hi = std::max(hi, (s.window.base + s.window.size + 4095) / 4096 * 4096 + (above ? 4096 : 0));
  }
  if (hi == 0 || hi > std::uint64_t{1} << plan.burst_address_bits)
    return {};
  const auto keep = std::max(12U, static_cast<unsigned>(std::bit_width(lo ^ (hi - 1))));
  return {lo >> keep << keep, keep};
}
// The arrival block of a target (AddressBlock): its page block with the page above, into which a
// burst moved to the base of a default target's sub-page window may walk (Logic::moved_to_miss);
// none when it is the whole address space. Every outlet keeps its addresses inside it.
AddressBlock arrival_block(const NetworkPlan &plan, const TargetPlan &tp) {
  if (tp.translation_target)
    return {};
  const auto block = page_block(plan, tp, true);
  return block.keep < plan.burst_address_bits ? block : AddressBlock{};
}
unsigned arrival_bits(const NetworkPlan &plan, const TargetPlan &tp) {
  const auto block = arrival_block(plan, tp);
  return block.keep ? block.keep : plan.burst_address_bits;
}
AddressBlock transport_span(const NetworkPlan &plan, const TargetPlan &tp) {
  if (tp.translation_target)
    return {};
  return page_block(plan, tp, tp.fallback);
}
BurstProfile endpoint_burst(const NetworkPlan &plan) {
  BurstProfile burst{plan.burst_id_bits,      plan.packet_len_bits, true,
                     plan.burst_address_bits, plan.occupancy_bits,  plan.exclusive,
                     plan.burst_tag_bits,     plan.burst_user_bits, plan.burst_response_user_bits};
  burst.data_user_bits_per_byte = plan.data_user_bits_per_byte;
  burst.level_bits = plan.burst_level_bits;
  burst.record_bits = plan.burst_record_bits;
  burst.audit_bits = plan.burst_audit_bits;
  burst.result_bits = plan.result_bits();
  burst.extended_read_ok = plan.extended_read_ok;
  burst.memory_tags = plan.memory_tags;
  burst.tag_match = plan.tag_match;
  burst.atomic = plan.atomic;
  burst.pair_tag_bits = plan.burst_pair_tag_bits;
  return burst;
}
bool interleaved_target(const NetworkPlan &, const TargetPlan &target) {
  if (target.tilelink_packet_outlet())
    return target.outstanding > 1;
  if (target.read_interleave_size)
    return *target.read_interleave_size != 0;
  const auto bytes = target.data_bits / 8;
  const bool multi_beat = (std::uint64_t{1} << target.axi_len_bits.value_or(0)) * bytes != bytes;
  const bool contexts = target.flows > 1 || target.id_bits.value_or(0) != 0 || !target.read_only;
  return target.protocol == Protocol::Axi4 && multi_beat && !target.write_only && contexts;
}
bool reads_granule_target(const NetworkPlan &plan, unsigned index) {
  for (unsigned t = 0; t < plan.targets.size(); ++t)
    if (interleave_words(plan.targets[t]) > 1 && plan.route_index.reaching[index][t].reached)
      return true;
  return false;
}
bool decode_flag(const NetworkPlan &plan) {
  return std::ranges::any_of(plan.error_logs,
                             [](const ErrorLogPlan &log) { return !log.observed.empty(); }) ||
         std::ranges::any_of(plan.targets, [](const TargetPlan &t) { return t.fixed_length; });
}

bool joins_directly(const TargetPlan &target) {
  if (target.read_interleave_size)
    return *target.read_interleave_size == 0U && !target.write_only;
  // A read-only target with no ID has nothing to interleave: it answers as with a size of 0.
  const auto bytes = target.data_bits / 8;
  const bool multi_beat = (std::uint64_t{1} << target.axi_len_bits.value_or(0)) * bytes != bytes;
  return target.protocol == Protocol::Axi4 && multi_beat && target.read_only && target.flows == 1 &&
         target.id_bits.value_or(0) == 0;
}
bool joined_target(const NetworkPlan &plan, const TargetPlan &target) {
  return interleaved_target(plan, target) || joins_directly(target);
}
unsigned interleave_words(const TargetPlan &target) {
  return std::max(1U, target.read_interleave_size.value_or(0) / (target.data_bits / 8));
}
BurstProfile transport_burst(const NetworkPlan &plan) {
  auto burst = endpoint_burst(plan);
  burst.level_bits = burst.response_level_bits = plan.transport_level_bits();
  burst.upgrade = plan.has_marker();
  burst.address_bits = plan.transport_address_bits;
  burst.start_offset_bits = 12;
  burst.target_bits = plan.target_bits;
  burst.path_bits = plan.burst_path_bits;
  burst.segments = plan.response_segments;
  burst.response_runs = plan.response_runs;
  burst.decode_packets = plan.failure_classes;
  burst.decode_flag = decode_flag(plan);
  return burst;
}
// The fields both outlet profiles take from their target.
template <typename Profile>
static Profile target_fields(Profile profile, const NetworkPlan &plan, const TargetPlan &tp) {
  profile.attributes = tp.attributes;
  profile.read_only = tp.read_only;
  profile.write_only = tp.write_only;
  profile.failure_classes = plan.failure_classes;
  if (tp.timeout) {
    profile.timeout_cycles = tp.timeout->cycles;
    profile.timeout_error_on_expiry = tp.timeout->on_expiry == TimeoutAction::Error;
  }
  profile.exclusive = plan.exclusive;
  profile.atomic = plan.atomic;
  profile.tag_bits = plan.burst_tag_bits;
  profile.pair_tag_bits = plan.burst_pair_tag_bits;
  profile.user_bits = plan.burst_user_bits;
  profile.response_user_bits = plan.burst_response_user_bits;
  profile.data_user_bits_per_byte = plan.data_user_bits_per_byte;
  profile.byte_groups = plan.byte_groups;
  profile.user = tp.user;
  profile.response_user_port_bits = tp.response_user_bits;
  profile.exclusive_target = tp.exclusive;
  profile.arrival = arrival_block(plan, tp);
  profile.result_bits = plan.result_bits();
  profile.memory_tags = plan.memory_tags;
  profile.tag_match = plan.tag_match;
  return profile;
}
// The shared-bus outlet (APB, AXI4-Lite, AHB) of one target.
BurstOutletProfile outlet_profile(const NetworkPlan &plan, unsigned index) {
  const auto &tp = plan.targets[index];
  auto profile =
      target_fields(BurstOutletProfile{"t" + std::to_string(index), plan.burst_id_bits,
                                       plan.packet_len_bits, plan.source_bits, outlet_mappings(tp),
                                       tp.local_bits, plan.burst_address_bits},
                    plan, tp);
  profile.stripes = outlet_stripes(tp);
  profile.wishbone = tp.external_protocol == Protocol::Wishbone;
  if (profile.wishbone)
    profile.data_bits = tp.data_bits;
  profile.response_run_bits = plan.response_run_bits();
  if (protocol_caps(tp.protocol).apb) {
    profile.dialect = tp.protocol;
    profile.apb_back_to_back = tp.back_to_back;
    profile.apb_data_bits = tp.apb_bits;
    profile.data_user_port_bits = tp.data_user_bits;
  } else {
    profile.data_bits = endpoint_word(plan, tp.name) * 8;
    if (tp.ahb5)
      profile.data_user_port_bits = tp.data_user_bits;
  }
  profile.fixed_single = tp.fixed_single;
  profile.undefined_length_bursts = !tp.fixed_length;
  profile.hresp_width = tp.hresp_bits;
  profile.ahb5 = tp.ahb5;
  profile.hmaster_bits = tp.hmaster_bits;
  profile.hprot_bits = tp.hprot_bits;
  profile.hnonsec = tp.hnonsec;
  profile.ahb5_metadata_bits = plan.ahb5 ? 8 + plan.hmaster_bits : 0;
  profile.axi5_attribute_bits = plan.axi5_attributes.bits();
  if ((tp.protocol == Protocol::Axi4Lite || tp.tilelink_packet_outlet()) && tp.outstanding > 1)
    profile.max_outstanding = tp.outstanding;
  profile.flows = tp.flows;
  return profile;
}
LogBankOutletProfile log_bank_outlet_profile(const NetworkPlan &plan, unsigned index) {
  const auto &tp = plan.targets[index];
  LogBankOutletProfile profile{"t" + std::to_string(index)};
  profile.id_bits = plan.burst_id_bits;
  profile.packet_len_bits = plan.packet_len_bits;
  profile.source_bits = plan.source_bits;
  profile.tag_bits = plan.burst_tag_bits;
  profile.user_bits = plan.burst_user_bits;
  profile.response_user_bits = plan.burst_response_user_bits;
  profile.data_user_bits_per_byte = plan.data_user_bits_per_byte;
  profile.exclusive = plan.exclusive;
  profile.atomic = plan.atomic;
  profile.pair_tag_bits = plan.burst_pair_tag_bits;
  profile.result_bits = plan.result_bits();
  profile.memory_tags = plan.memory_tags;
  profile.tag_match = plan.tag_match;
  profile.transport_address_bits = plan.burst_address_bits;
  profile.arrival = arrival_block(plan, tp);
  profile.response_run_bits = plan.response_run_bits();
  profile.window_bits = static_cast<unsigned>(std::bit_width(tp.mappings.front().window.size - 1));
  const auto &mapping = tp.mappings.front();
  profile.mapping = {mapping.window.base, mapping.window.size, mapping.local_base};
  const auto &banks = tp.log_bank->banks;
  profile.bank_bits = banks.front().plan.address_bits;
  profile.key = banks.front().plan.key;
  if (banks.size() > 1 || banks.front().base != 0)
    std::ranges::transform(banks, std::back_inserter(profile.places), [](const LogBank &bank) {
      return LogBankOutletProfile::Place{bank.base, bank.plan.key, bank.branch};
    });
  return profile;
}
ExclusiveIdPlan exclusive_id_plan(const NetworkPlan &plan, unsigned target) {
  const auto &t = plan.targets[target];
  if (t.exclusive.mode != ExclusiveAccess::Target || !t.axi_len_bits)
    return {};
  // The value of an owner flag that never changes at its initiator.
  const auto constant = [&](unsigned source, unsigned flag) -> std::optional<bool> {
    const auto &bit = plan.sources[source].user_flags.at(flag);
    if (bit.source == AttributeSource::Zero || bit.source == AttributeSource::One)
      return (bit.source == AttributeSource::One) != bit.invert;
    return std::nullopt;
  };
  ExclusiveIdPlan ids;
  unsigned axid_bits = 0;
  for (unsigned si : reaching_sources(plan, t.name)) {
    const auto &s = plan.sources[si];
    if ((!s.axi_len_bits && !s.hexcl) || s.read_only || s.write_only)
      continue;
    auto &owner = ids.sources.emplace_back(ExclusiveIdPlan::Source{si, s.id_bits.value_or(0)});
    std::ranges::copy_if(t.exclusive.id_flags, std::back_inserter(owner.flags),
                         [&](unsigned flag) { return !constant(si, flag); });
    axid_bits = std::max(axid_bits, owner.axid_bits);
    ids.owner_bits =
        std::max(ids.owner_bits, owner.axid_bits + static_cast<unsigned>(owner.flags.size()));
  }
  // A user flag never names an AxID by construction. For sources without
  // ID bits, a differing pair of constants is enough to rule out aliasing.
  const auto distinct = [&](const auto &a, const auto &b) {
    return std::ranges::any_of(t.exclusive.id_flags, [&](unsigned flag) {
      const auto x = constant(a.index, flag), y = constant(b.index, flag);
      return x && y && x != y;
    });
  };
  if (!axid_bits && std::ranges::all_of(ids.sources, [&](const auto &a) {
        return std::ranges::all_of(
            ids.sources, [&](const auto &b) { return a.index >= b.index || distinct(a, b); });
      }))
    return {};
  const auto bits = ids.owner_bits + std::bit_width(ids.sources.size() - 1);
  ids.shared = t.id_bits.value() < bits + t.flow_bits();
  return ids;
}

Axi4OutletProfile axi4_outlet_profile(const NetworkPlan &plan, unsigned index) {
  const auto &tp = plan.targets[index];
  auto profile =
      target_fields(Axi4OutletProfile{"t" + std::to_string(index), endpoint_word(plan, tp.name) * 8,
                                      plan.burst_id_bits, plan.packet_len_bits, plan.source_bits,
                                      true, outlet_mappings(tp)},
                    plan, tp);
  profile.stripes = outlet_stripes(tp);
  profile.decode_flag = decode_flag(plan);
  profile.address_bits = tp.local_bits;
  profile.transport_address_bits = plan.burst_address_bits;
  profile.port_id_bits = tp.id_bits.value();
  if (tp.id_policy == TargetIdPolicy::Pooled) {
    profile.pooled_id_bits = *tp.id_bits;
    profile.port_id_bits = std::max(1U, plan.route_index.target_id_layouts[index].bits());
  }
  profile.axi_len_bits = tp.axi_len_bits.value();
  profile.max_outstanding = tp.outstanding;
  profile.capacity_split = tp.capacity_split;
  profile.compact_rows = compact_axi_target(tp);
  const bool merges = upsize_targets(plan).contains(tp.name);
  profile.fused_merge = profile.compact_rows && merges;
  profile.merged = !profile.compact_rows && merges;
  profile.early_data = wide_uniform_target(plan, index);
  if (profile.compact_rows) {
    const auto [read_bits, write_bits] = compact_address_bits(plan, index);
    profile.read_cursor_bits = read_bits;
    profile.write_address_bits = write_bits;
  }
  profile.admitted = !profile.merged && std::ranges::any_of(tp.pipes, [](const EndpointPipe &e) {
    return e.name.ends_with("/pipe/dispatch");
  });
  profile.interleave = joined_target(plan, tp);
  profile.interleave_beats = interleave_words(tp);
  profile.response_direct = joins_directly(tp);
  profile.response_run_bits = plan.response_run_bits();
  // Separate read and write paths offer both heads at once.
  profile.separate = plan.exchange.split_endpoint(tp.name, false);
  profile.one_head = profile.merged && profile.interleave && tp.outstanding == 1 &&
                     !profile.separate && std::ranges::none_of(tp.pipes, [](const EndpointPipe &e) {
                       return e.name.ends_with("/pipe/dispatch");
                     });
  profile.merger_hints = tp.outstanding > 1 && !tp.write_only && !profile.interleave;
  profile.axi3 = tp.axi3;
  profile.axi5_ports = axi5_request_ports(tp.axi5);
  profile.axi5_attributes = plan.axi5_attributes;
  profile.translation_target = tp.translation_target;
  const bool tp_tf = tp.axi5 && tp.axi5->untranslated >= Axi5Untranslated::V2;
  profile.bresp_bits = tp_tf || (tp.axi5 && tp.axi5->write_deferrable) ? 3U : 2U;
  profile.rresp_bits =
      tp_tf || (tp.axi5 && (tp.axi5->prefetch || tp.axi5->shareable_cache)) ? 3U : 2U;
  profile.extended_read_ok = plan.extended_read_ok;
  profile.id_sources = reaching_sources(plan, tp.name);
  profile.exclusive_ids = exclusive_id_plan(plan, index);
  profile.constant_source = profile.compact_rows && plan.sources.size() == 1 &&
                            profile.id_sources.size() == 1 && profile.source_bits > 0;
  if (profile.axi5_ports.mmu_valid && !plan.axi5_attributes.mmu_valid &&
      !profile.id_sources.empty() && std::ranges::all_of(profile.id_sources, [&](unsigned si) {
        return axi5_request_ports(plan.sources[si].axi5).mmu_always_valid;
      }))
    profile.axi5_ports.mmu_always_valid = true;
  profile.atomic_target = tp.atomic;
  profile.data_ports = axi5_data_ports(tp.axi5, tp.data_user_bits);
  profile.carry_groups = data_side(plan, tp.axi5, tp.data_user_bits);
  profile.echo = axi5_echo_ports(tp.axi5);
  profile.mte = tp.axi5 ? tp.axi5->mte : Axi5Tagging::None;
  profile.two_part_b = (profile.mte == Axi5Tagging::Standard ||
                        (profile.axi5_ports.write_cmo && profile.axi5_ports.persist_cmo)) &&
                       !profile.read_only;
  profile.region_port = tp.region_port;
  profile.axqos_levels = tp.axqos_levels;
  profile.level_bits = tp.axqos_levels.empty() ? 0 : plan.burst_level_bits;
  profile.flows = tp.flows;
  profile.align_wrap = aligns_wrap_reads(plan, index);
  set_ahb5_domain_sources(profile, plan, profile.id_sources);
  if (folds_target_id(plan, index)) {
    // Transaction identities contain no mapping-block index.
    const auto &ids = plan.route_index.target_ids;
    auto &route = profile.id_route.emplace();
    route.direction_bits = ids.direction_bits;
    for (unsigned g = 0; g < tp.flows; ++g)
      route.target_paths.push_back(
          std::uint64_t{(ids.targets.contains(tp.name) ? ids.targets.at(tp.name) : 0U) + g}
          << ids.shift("target_path"));
    for (const auto si : profile.id_sources) {
      const auto &source = plan.sources[si];
      TargetIdRoute::Source entry;
      entry.direction = ids.direction_bits && !source.apb;
      const auto first = ids.initiators.contains(source.name) ? ids.initiators.at(source.name) : 0U;
      for (unsigned f = 0; f < std::max<std::size_t>(1, source.flows.size()); ++f) {
        entry.flows.push_back(std::uint64_t{first + f} << ids.shift("source_path"));
      }
      entry.ranges = source.id_ranges;
      route.sources.push_back(std::move(entry));
    }
    return profile;
  }
  const auto &layout = plan.route_index.target_id_layouts[index];
  profile.id_key.index_bits = layout.index_bits;
  profile.id_key.id_bits = layout.id_bits;
  unsigned k = 0;
  for (const auto si : profile.id_sources) {
    const auto &source = plan.sources[si];
    TargetIdKey::Source entry;
    // A flow that does not reach the target sends it no request: its index is never read.
    entry.flows.assign(std::max<std::size_t>(1, source.flows.size()), 0U);
    for (; k < layout.flows.size() && layout.flows[k].source == si; ++k)
      entry.flows[layout.flows[k].flow] = k;
    entry.ranges = source.id_ranges;
    profile.id_key.sources.push_back(std::move(entry));
  }
  return profile;
}
} // namespace nocloom::detail
