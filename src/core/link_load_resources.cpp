// The parts of the link load report beside the links: declared cuts, the
// entries that initiators, targets and cache stages need, and the check of cache stages.
#include "diagnostic.hpp"
#include "link_loads.hpp"
#include <algorithm>
#include <numeric>
#include <set>

namespace nocloom::detail {
namespace {
const Rational zero{0, 1};
const Rational seconds_of_ps{1, 1000000000000ULL}, seconds_of_ns{1, 1000000000ULL};
constexpr const char *gaps_reason =
    "A read response can arrive with gaps or code changes, which end a transfer early";

// The configured name of a switch end of a link, empty for an endpoint.
std::string switch_name(const NetworkPlan &plan, const std::string &object) {
  if (object.starts_with("source/") || object.starts_with("target/"))
    return {};
  return plan.node(object.substr(object.find('/') + 1)).name;
}
unsigned widest_word(const LinkPlan &link) {
  return std::max(std::ranges::max(link.sender_words), std::ranges::max(link.receiver_words));
}
void cut_rows(LoadModel &model, LoadReport &report) {
  const auto &plan = model.plan;
  std::set<std::string> used;
  for (unsigned i = 0; i < model.traffic.cuts.size(); ++i) {
    const auto &cut = model.traffic.cuts[i];
    const auto at = "cuts[" + std::to_string(i) + "]";
    model.field = at;
    const bool response = cut.graph == LinkGraph::Response;
    if (cut.name.empty() || !used.insert(cut.name).second) {
      model.problems.push_back(
          error("NCL_TRAFFIC_NAME", at + ".name", "A cut needs a name of its own"));
      continue;
    }
    std::set<std::string> known, inside;
    for (const auto &link : plan.links)
      if (link.response == response)
        for (const auto &end : {link.from, link.to})
          if (const auto name = switch_name(plan, end); !name.empty())
            known.insert(name);
    bool bad = cut.nodes.empty();
    for (unsigned k = 0; k < cut.nodes.size(); ++k)
      if (!known.contains(cut.nodes[k]) || !inside.insert(cut.nodes[k]).second) {
        model.problems.push_back(error(
            "NCL_TRAFFIC_NAME", at + ".nodes[" + std::to_string(k) + "]",
            known.contains(cut.nodes[k]) ? "The switch " + cut.nodes[k] + " is listed twice"
                                         : "The " + std::string(response ? "response" : "request") +
                                               " graph has no switch " + cut.nodes[k]));
        bad = true;
      }
    if (cut.nodes.empty())
      model.problems.push_back(
          error("NCL_TRAFFIC_NAME", at + ".nodes", "A cut needs at least one switch"));
    if (bad)
      continue;
    // The links from a switch of the set to a switch outside it.
    std::vector<unsigned> leaving;
    for (unsigned k = 0; k < plan.links.size(); ++k) {
      const auto &link = plan.links[k];
      const auto from = switch_name(plan, link.from), to = switch_name(plan, link.to);
      if (link.response == response && !from.empty() && !to.empty() && inside.contains(from) &&
          !inside.contains(to))
        leaving.push_back(k);
    }
    // Reads and writes apart when some leaving link carries only one of them.
    const bool apart = std::ranges::any_of(leaving, [&](unsigned k) {
      return std::string_view(link_carries(plan.links[k])) != "both";
    });
    for (const std::string_view carries : apart ? std::vector<std::string_view>{"reads", "writes"}
                                                : std::vector<std::string_view>{"both"}) {
      const auto carried = [&](bool read) {
        return carries == "both" || (carries == "reads") == read;
      };
      CutLoad row;
      row.name = cut.name;
      row.graph = response ? "response" : "request";
      row.carries = std::string(carries);
      row.nodes.assign(inside.begin(), inside.end());
      std::vector<unsigned> links;
      std::optional<Rational> capacity_low = zero, capacity_high = zero;
      std::string capacity_reason;
      for (const auto k : leaving) {
        const auto &link = plan.links[k];
        const std::string_view kind = link_carries(link);
        if (kind != "both" && !carried(kind == "reads"))
          continue;
        links.push_back(k);
        row.links.push_back(link.name);
        row.word_bytes = std::max(row.word_bytes, widest_word(link));
        const auto own = link_capacity(model, link);
        capacity_low =
            capacity_low && own.low ? std::optional{*capacity_low + *own.low} : std::nullopt;
        capacity_high =
            capacity_high && own.high ? std::optional{*capacity_high + *own.high} : std::nullopt;
        if (!own.reason.empty() && capacity_reason.find(own.reason) == std::string::npos) {
          if (!capacity_reason.empty())
            capacity_reason += ". ";
          capacity_reason += own.reason;
        }
      }
      Demand demand{zero, zero}, routed{zero, zero};
      Rational useful = zero;
      for (const auto &v : model.variants) {
        if (!carried(v.read))
          continue;
        const auto &route = response ? v.response : v.request;
        // A packet enters the graph at the switch of its first link and leaves at that of its
        // last.
        const bool crosses = inside.contains(switch_name(plan, plan.links[route.front()].to)) &&
                             !inside.contains(switch_name(plan, plan.links[route.back()].from));
        if (crosses && row.word_bytes != 0) {
          const auto d = word_demand(v, response, row.word_bytes);
          demand += d.transfers;
          useful += d.useful;
        }
        routed = std::accumulate(route.begin(), route.end(), routed, [&](Demand sum, unsigned k) {
          if (std::ranges::find(links, k) != links.end())
            sum += word_demand(v, response, widest_word(plan.links[k])).transfers;
          return sum;
        });
      }
      row.demand = demand_value(demand, gaps_reason);
      row.useful_bytes = exact_value(useful);
      row.routed = demand_value(routed, gaps_reason);
      row.capacity = capacity_high ? range_value(capacity_low, capacity_high, capacity_reason)
                                   : unknown_value("The period of a clock domain is not known");
      if (links.empty())
        row.load = unknown_value("No link leaves the set");
      else
        row.load = ratio_value(row.demand, row.capacity);
      report.cuts.push_back(std::move(row));
    }
  }
}
// The time that the forward registers of a route add, absent when a period is not known. A pipe
// with a bypass port can pass a word in its own cycle, so it adds no time to the lower bound.
std::optional<Rational> pipe_seconds(const LoadModel &model, const std::vector<unsigned> &route) {
  Rational total = zero;
  for (const auto k : route)
    for (const auto &stage : model.plan.links[k].stages)
      if (stage.kind == StageKind::Pipe && stage.pipe.forward_stage() &&
          stage.pipe.bypass_port.empty()) {
        const auto &period = model.periods.at(stage.domain);
        if (!period)
          return std::nullopt;
        total += *period * seconds_of_ps;
      }
  return total;
}
std::optional<Rational> occupancy_seconds(const LoadModel &model, unsigned target) {
  const auto declared = std::ranges::find(model.traffic.targets, model.plan.targets[target].name,
                                          &TrafficTarget::name);
  if (declared == model.traffic.targets.end() || !declared->occupancy_ns)
    return std::nullopt;
  return ratio(declared->occupancy_ns->numerator, declared->occupancy_ns->denominator) *
         seconds_of_ns;
}
struct Use {
  Rational rate = zero, bytes = zero;
  std::optional<Rational> entries = zero;
  bool used = false;
};
void occupancy_rows(LoadModel &model, LoadReport &report) {
  const auto &plan = model.plan;
  std::vector<Use> sources(plan.sources.size()), targets(plan.targets.size());
  // The time from the request of a burst to its last response: the longest over the targets that
  // its packets reach.
  std::vector<std::optional<Rational>> times;
  for (const auto &v : model.variants) {
    const auto held = occupancy_seconds(model, v.target);
    const auto out = pipe_seconds(model, v.request), back = pipe_seconds(model, v.response);
    times.push_back(held && out && back ? std::optional{*out + *held + *back} : std::nullopt);
  }
  for (const auto &[taken, rate] : model.bursts) {
    if (rate.numerator == 0)
      continue;
    auto &s = sources[model.variants[taken.front()].source];
    std::optional<Rational> longest = zero;
    for (const auto k : taken)
      longest = longest && times[k]
                    ? std::optional{less(*longest, *times[k]) ? *times[k] : *longest}
                    : std::nullopt;
    s.entries = s.entries && longest ? std::optional{*s.entries + rate * *longest} : std::nullopt;
  }
  for (const auto &v : model.variants) {
    const Rational bytes{model.traffic.flows[v.flow].bytes, 1};
    const auto held = occupancy_seconds(model, v.target);
    auto &s = sources[v.source];
    s.used = true;
    s.rate += v.starts;
    s.bytes += v.starts * bytes;
    auto &t = targets[v.target];
    t.used = true;
    for (const auto &[key, rate] : v.packets) {
      t.rate += rate;
      t.bytes += rate * Rational{key.second, 1};
      if (rate.numerator != 0)
        t.entries = t.entries && held ? std::optional{*t.entries + rate * *held} : std::nullopt;
    }
  }
  const auto limit_of = [](const Use &use, unsigned limit, bool exact) {
    if (!use.entries)
      return unknown_value("The entries in use are not known");
    if (use.entries->numerator == 0)
      return unknown_value("No entry is in use");
    const auto bytes = Rational{limit, 1} * use.bytes / *use.entries;
    return exact ? exact_value(bytes)
                 : LoadValue{LoadStatus::Bounded, std::nullopt, bytes,
                             "The entries in use are a lower bound"};
  };
  for (unsigned i = 0; i < sources.size(); ++i) {
    const auto &use = sources[i];
    if (!use.used)
      continue;
    OccupancyLoad row;
    row.name = plan.sources[i].name;
    row.rate = exact_value(use.rate);
    row.bytes = exact_value(use.bytes);
    if (use.rate.numerator == 0)
      row.entries = exact_value(zero);
    else if (use.entries)
      row.entries = LoadValue{LoadStatus::Bounded, *use.entries, std::nullopt,
                              "Only the declared target occupancy and the pipe cycles of the "
                              "routes are counted"};
    else
      row.entries = unknown_value("A target occupancy or a clock period is not known");
    row.limit = plan.sources[i].outstanding;
    row.byte_limit = limit_of(use, plan.sources[i].outstanding, false);
    report.initiators.push_back(std::move(row));
  }
  for (unsigned i = 0; i < targets.size(); ++i) {
    const auto &use = targets[i];
    if (!use.used)
      continue;
    OccupancyLoad row;
    row.name = plan.targets[i].name;
    row.rate = exact_value(use.rate);
    row.bytes = exact_value(use.bytes);
    row.entries = use.entries ? exact_value(*use.entries)
                              : unknown_value("The matrix gives no occupancy_ns for the target");
    row.limit = plan.targets[i].outstanding;
    row.byte_limit = limit_of(use, plan.targets[i].outstanding, true);
    row.response_storage =
        unknown_value("The matrix states no time for which an initiator holds a response");
    report.targets.push_back(std::move(row));
  }
}
void cache_rows(LoadModel &model, LoadReport &report) {
  const auto &plan = model.plan;
  const auto &traffic = model.traffic;
  if (traffic.caches.empty())
    return;
  struct Rates {
    Rational reads = zero, writes = zero;
  };
  struct Back {
    Rates required;
    std::string field;
    unsigned known_writes = 0, unknown_writes = 0;
  };
  std::map<std::string, Back> backs;
  std::set<std::string> fronts, backs_with_cache;
  for (const auto &cache : traffic.caches) {
    fronts.insert(cache.front);
    backs_with_cache.insert(cache.back);
  }
  std::vector<Rates> front_rates(plan.targets.size()), back_rates(plan.sources.size());
  for (const auto &v : model.variants) {
    if (backs_with_cache.contains(plan.sources[v.source].name)) {
      const auto bytes = v.starts * Rational{traffic.flows[v.flow].bytes, 1};
      (v.read ? back_rates[v.source].reads : back_rates[v.source].writes) += bytes;
    }
    if (!fronts.contains(plan.targets[v.target].name))
      continue;
    auto &front = front_rates[v.target];
    for (const auto &[key, rate] : v.packets) {
      if (v.read)
        front.reads += rate;
      else
        front.writes += rate * Rational{key.second, 1};
    }
  }
  std::set<std::string> listed;
  for (const auto &flow : traffic.flows)
    listed.insert(flow.initiator);
  std::set<std::string> used, used_fronts;
  for (unsigned i = 0; i < traffic.caches.size(); ++i) {
    const auto &cache = traffic.caches[i];
    const auto at = "caches[" + std::to_string(i) + "]";
    model.field = at;
    const auto fail = [&](const char *code, const std::string &field, std::string message) {
      model.problems.push_back(error(code, field, std::move(message)));
    };
    const auto front = std::ranges::find(plan.targets, cache.front, &TargetPlan::name);
    const auto back = std::ranges::find(plan.sources, cache.back, &SourcePlan::name);
    if (cache.name.empty() || !used.insert(cache.name).second) {
      fail("NCL_TRAFFIC_NAME", at + ".name", "A cache stage needs a name of its own");
      continue;
    }
    if (front == plan.targets.end()) {
      fail("NCL_TRAFFIC_NAME", at + ".front", "The network has no target " + cache.front);
      continue;
    }
    if (back == plan.sources.end()) {
      fail("NCL_TRAFFIC_NAME", at + ".back", "The network has no initiator " + cache.back);
      continue;
    }
    if (!cache.fill_bytes || *cache.fill_bytes == 0) {
      fail("NCL_TRAFFIC_CACHE", at + ".fill_bytes",
           "A cache stage needs fill_bytes. A hit ratio alone gives no back bytes");
      continue;
    }
    if (cache.read_hit.denominator == 0 || cache.read_hit.numerator > cache.read_hit.denominator) {
      fail("NCL_TRAFFIC_RANGE", at + ".read_hit", "A hit fraction is 0 to 1");
      continue;
    }
    if (std::ranges::none_of(model.definition.external_components, [&](const auto &component) {
          return std::ranges::find(component.targets, cache.front) != component.targets.end() &&
                 std::ranges::find(component.initiators, cache.back) != component.initiators.end();
        })) {
      fail("NCL_TRAFFIC_CACHE", at,
           "No external component holds both the target " + cache.front + " and the initiator " +
               cache.back);
      continue;
    }
    if (!used_fronts.insert(cache.front).second) {
      fail("NCL_TRAFFIC_CACHE", at + ".front", "A front target belongs to one cache stage");
      continue;
    }
    const auto &[reads, writes] = front_rates[front - plan.targets.begin()];
    const Rational hit = ratio(cache.read_hit.numerator, cache.read_hit.denominator);
    const Rational fills = reads * difference(Rational{1, 1}, hit);
    const Rational read_bytes = fills * Rational{*cache.fill_bytes, 1};
    CacheLoad row;
    row.name = cache.name;
    row.front = cache.front;
    row.back = cache.back;
    row.front_reads = exact_value(reads);
    row.fills = exact_value(fills);
    row.read_bytes = exact_value(read_bytes);
    row.write_bytes = cache.write_through ? exact_value(writes)
                                          : unknown_value("The cache stage states no write rule");
    if (cache.miss_occupancy_ns && cache.miss_occupancy_ns->denominator == 0) {
      fail("NCL_TRAFFIC_RANGE", at + ".miss_occupancy_ns", "The denominator is zero");
      continue;
    }
    row.entries = fills.numerator == 0 ? exact_value(zero)
                  : cache.miss_occupancy_ns
                      ? exact_value(fills *
                                    ratio(cache.miss_occupancy_ns->numerator,
                                          cache.miss_occupancy_ns->denominator) *
                                    seconds_of_ns)
                      : unknown_value("The cache stage gives no miss_occupancy_ns");
    row.listed = listed.contains(cache.back);
    auto &group = backs[cache.back];
    if (group.field.empty())
      group.field = at + ".back";
    group.required.reads += read_bytes;
    if (cache.write_through) {
      group.required.writes += writes;
      ++group.known_writes;
    } else {
      ++group.unknown_writes;
    }
    report.caches.push_back(std::move(row));
  }
  for (unsigned i = 0; i < plan.sources.size(); ++i) {
    const auto &name = plan.sources[i].name;
    const auto found = backs.find(name);
    if (found == backs.end())
      continue;
    const auto &group = found->second;
    const auto &required = group.required;
    const auto &[reads, writes] = back_rates[i];
    model.field = group.field;
    const bool is_listed = listed.contains(name);
    const auto check = [&](const char *direction, const Rational &given, const Rational &needed,
                           bool partial) {
      if (is_listed && (partial ? less(given, needed) : !(given == needed)))
        model.problems.push_back(error("NCL_TRAFFIC_CACHE", group.field,
                                       "The " + std::string(direction) + " flows of " + name +
                                           " carry " + fraction_text(given) +
                                           " bytes per second. Its cache stages need " +
                                           (partial ? "at least " : "") + fraction_text(needed)));
    };
    check("read", reads, required.reads, false);
    check("write", writes, required.writes, group.unknown_writes != 0);
    constexpr auto reason = "Some cache stages of the initiator state no write rule";
    const auto write_bytes = !group.unknown_writes ? exact_value(required.writes)
                             : group.known_writes
                                 ? range_value(required.writes, std::nullopt, reason)
                                 : unknown_value(reason);
    report.cache_backs.push_back({name, exact_value(required.reads), write_bytes, is_listed});
  }
}
} // namespace

void resource_loads(LoadModel &model, LoadReport &report) {
  cut_rows(model, report);
  occupancy_rows(model, report);
  cache_rows(model, report);
}
} // namespace nocloom::detail
