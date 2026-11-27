#include "timing_results.hpp"
#include "axi4_output.hpp"
#include "diagnostic.hpp"
#include <algorithm>
#include <array>
#include <nlohmann/json.hpp>
#include <optional>
#include <tuple>

namespace nocloom::detail {
namespace {
constexpr std::uint64_t most_ps = 1000000000;
constexpr const char *code = "NCL_TIMING_RESULT";
std::string graph_name(LinkGraph graph) {
  return graph == LinkGraph::Response ? "response" : "request";
}
const char *carries_name(LinkCarries carries) {
  static constexpr std::array table{"both", "writes", "reads"};
  return table.at(static_cast<std::size_t>(carries));
}
// Whether results name the configured link of a hardware link, whatever it carries.
bool configured(const LinkResults &r, const LinkPlan &link) {
  return link.response == (r.graph == LinkGraph::Response) && !link.from_name.empty() &&
         link.from_name == r.from && link.to_name == r.to;
}
unsigned word_of(const SpanDelays &s, const LinkPlan &link) {
  return s.word_bytes.value_or(s.side == LinkSide::Receiver ? link.to_bytes : link.from_bytes);
}
template <class Delays>
auto span_of(Delays &delays, const LinkPlan &link, bool receiver, unsigned word) {
  return std::ranges::find_if(delays.spans, [&](const SpanDelays &s) {
    return (s.side == LinkSide::Receiver) == receiver && word_of(s, link) == word;
  });
}
// The member of a chain span that holds the delay of a signal.
constexpr MaybePs ChainItem::*delay_of(TimingSignal signal) {
  return signal == TimingSignal::Forward ? &ChainItem::forward
         : signal == TimingSignal::Ready ? &ChainItem::ready
                                         : &ChainItem::turn;
}
using Sources = std::map<int, std::array<DelaySource, 3>>;
DelaySource &source_of(Sources &sources, int item, TimingSignal signal) {
  return sources[item][static_cast<std::size_t>(signal)];
}

// The delays that the path rows of a link give its spans without a result of their own.
//
// A row between two points of the plan (an end, a pipe or the clock crossing) is a path of the
// plan. Its spans take their shares of its delay, and a span on two such rows takes the larger
// share. A row with a point in an adapter is a part of a path of the plan, so it gives a least
// delay: when the spans of the row add up to less, the spans that no row of the plan set grow by
// their shares of the difference, and a span takes the largest growth.
class Scaler {
public:
  Scaler(const Chain &c, const LinkPlan &link, Sources &sources)
      : c_(c), sources_(sources), at_(stage_items(c, link)), n_(static_cast<int>(c.items.size())) {}

  void row(const std::string &from, const std::string &to, std::int64_t slack) {
    rows_.push_back({from, to, slack});
  }

  void apply(Chain &c) const {
    using Key = std::pair<int, bool>;
    std::map<Key, std::uint64_t> set, grow;
    for (const auto &r : rows_) {
      const auto path = span_path(r.from, r.to);
      if (!path || !path->exact || path->sum == 0)
        continue;
      const auto part = needed(*path, r.slack);
      const auto shares = divide(part > path->fixed ? part - path->fixed : 0, path->sum,
                                 path->scaled, path->forward);
      for (std::size_t k = 0; k < shares.size(); ++k)
        if (const auto [it, fresh] = set.try_emplace({path->scaled[k], path->forward}, shares[k]);
            !fresh)
          it->second = std::max(it->second, shares[k]);
    }
    for (const auto &r : rows_) {
      const auto path = span_path(r.from, r.to);
      if (!path || path->exact)
        continue;
      auto have = path->fixed;
      std::vector<int> free;
      std::uint64_t sum = 0;
      for (const auto i : path->scaled) {
        const auto it = set.find({i, path->forward});
        have += it == set.end() ? estimate_of(i, path->forward) : it->second;
        if (it == set.end()) {
          free.push_back(i);
          sum += estimate_of(i, path->forward);
        }
      }
      const auto part = needed(*path, r.slack);
      if (part <= have || sum == 0)
        continue;
      const auto shares = divide(part - have, sum, free, path->forward);
      for (std::size_t k = 0; k < shares.size(); ++k) {
        auto &g = grow[{free[k], path->forward}];
        g = std::max(g, shares[k]);
      }
    }
    for (int i = 0; i < n_; ++i) {
      auto &item = c.items[static_cast<std::size_t>(i)];
      if (item.kind != ChainItem::Kind::Span)
        continue;
      // The new delay of each direction, and the larger scale of the two for a turn.
      std::optional<std::pair<std::uint64_t, std::uint64_t>> scale;
      for (const bool forward : {true, false}) {
        const auto signal = forward ? TimingSignal::Forward : TimingSignal::Ready;
        auto &source = source_of(sources_, i, signal);
        auto &delay = item.*delay_of(signal);
        const auto s = set.find({i, forward});
        const auto g = grow.find({i, forward});
        if (!delay || source == DelaySource::Measured || (s == set.end() && g == grow.end()))
          continue;
        const auto estimate = *delay;
        delay = std::min(s != set.end() ? s->second : estimate + g->second, most_ps);
        source = DelaySource::Scaled;
        if (estimate != 0 && (!scale || *delay * scale->second > scale->first * estimate))
          scale = std::pair{*delay, estimate};
      }
      auto &turn_source = source_of(sources_, i, TimingSignal::Turn);
      if (item.turn && scale && turn_source != DelaySource::Measured) {
        item.turn =
            std::min((*item.turn * scale->first + scale->second - 1) / scale->second, most_ps);
        turn_source = DelaySource::Scaled;
      }
    }
  }

private:
  struct Row {
    std::string from, to;
    std::int64_t slack = 0;
  };
  // The part of a path inside the link: whether both points are points of the plan, its bound,
  // its pipe delays and the span delays that results give (fixed), and the spans that keep
  // estimates with their sum.
  struct SpanPath {
    bool forward = false, exact = false;
    std::uint64_t bound = 0, fixed = 0, sum = 0;
    std::vector<int> scaled;
  };
  // The delay that the link has on a path: the bound of the path minus its measured slack. A
  // switch end thus uses the part of the period that the allowance leaves it.
  static std::uint64_t needed(const SpanPath &path, std::int64_t slack) {
    return static_cast<std::uint64_t>(
        std::max<std::int64_t>(static_cast<std::int64_t>(path.bound) - slack, 0));
  }
  // No path for two points of one stage, or without a bound, a stage delay or a span delay that
  // the path needs.
  std::optional<SpanPath> span_path(const std::string &from, const std::string &to) const {
    const int a = place(from), b = place(to);
    if (a == b)
      return std::nullopt;
    SpanPath out;
    out.forward = a < b;
    out.exact = plan_point(a) && plan_point(b);
    const auto bound = bound_of(c_, limit(a, b), side(a, b, out.forward));
    const auto &st = c_.stage;
    const auto pass = out.forward ? st.forward_pass_ps : st.ready_pass_ps;
    if (!bound || !st.launch_ps || !st.capture_ps || !pass)
      return std::nullopt;
    out.bound = *bound;
    out.fixed = (pipe(a) ? *st.launch_ps : 0) + (pipe(b) ? *st.capture_ps : 0);
    const auto signal = out.forward ? TimingSignal::Forward : TimingSignal::Ready;
    for (int i = std::max(std::min(a, b), 0); i <= std::min(std::max(a, b), n_ - 1); ++i) {
      const auto &item = c_.items[static_cast<std::size_t>(i)];
      if (item.kind == ChainItem::Kind::Pipe && i != a && i != b)
        out.fixed += *pass;
      if (item.kind != ChainItem::Kind::Span)
        continue;
      const auto &delay = out.forward ? item.forward : item.ready;
      if (!delay)
        return std::nullopt;
      if (source_of(sources_, i, signal) == DelaySource::Measured) {
        out.fixed += *delay;
      } else {
        out.sum += *delay;
        out.scaled.push_back(i);
      }
    }
    return out;
  }
  // The part divided among the estimates in their proportion, in whole ps that add up to the
  // part: each span takes the whole ps of its share, and the ps that remain go one each to the
  // spans with the largest fractions, the earlier span first.
  std::vector<std::uint64_t> divide(std::uint64_t part, std::uint64_t sum,
                                    const std::vector<int> &spans, bool forward) const {
    std::vector<std::pair<std::uint64_t, std::size_t>> rest;
    std::vector<std::uint64_t> share;
    std::uint64_t given = 0;
    for (std::size_t k = 0; k < spans.size(); ++k) {
      const auto estimate = estimate_of(spans[k], forward);
      share.push_back(estimate * part / sum);
      given += share.back();
      rest.push_back({estimate * part % sum, k});
    }
    std::ranges::stable_sort(rest, [](const auto &x, const auto &y) { return x.first > y.first; });
    for (std::size_t k = 0; k < part - given; ++k)
      ++share[rest[k].second];
    return share;
  }
  std::uint64_t estimate_of(int i, bool forward) const {
    const auto &item = c_.items[static_cast<std::size_t>(i)];
    return *(forward ? item.forward : item.ready);
  }
  int place(const std::string &name) const {
    return name == sender_end ? -1 : name == receiver_end ? n_ : at_.at(name);
  }
  bool pipe(int i) const {
    return i >= 0 && i < n_ && c_.items[static_cast<std::size_t>(i)].kind == ChainItem::Kind::Pipe;
  }
  // An end, a pipe or the clock crossing: a point where paths of the plan start and end.
  bool plan_point(int i) const {
    return i < 0 || i >= n_ || pipe(i) ||
           c_.items[static_cast<std::size_t>(i)].kind == ChainItem::Kind::Crossing;
  }
  TimingLimit limit(int a, int b) const {
    if (a < b)
      return a < 0 ? (b == n_ ? TimingLimit::ThroughForward : TimingLimit::SenderForward)
                   : (b == n_ ? TimingLimit::ReceiverForward : TimingLimit::Period);
    return a == n_ ? (b < 0 ? TimingLimit::ThroughReady : TimingLimit::ReceiverReady)
                   : (b < 0 ? TimingLimit::SenderReady : TimingLimit::Period);
  }
  // The side whose period bounds a path inside the link: the side of its start, or the side
  // that a crossing starts toward.
  bool side(int a, int b, bool forward) const {
    if (a < 0 || a >= n_ || b < 0 || b >= n_)
      return false;
    const auto &start = c_.items[static_cast<std::size_t>(a)];
    return start.kind == ChainItem::Kind::Crossing ? forward : start.receiver;
  }

  const Chain &c_;
  Sources &sources_;
  std::map<std::string, int> at_;
  int n_ = 0;
  std::vector<Row> rows_;
};

// The measured span and crossing delays of the results written over the entry.
void overlay(LinkDelays &delays, const LinkPlan &link, const LinkResults &results) {
  const auto put = [](std::optional<std::uint64_t> &into, const std::optional<std::uint64_t> &v) {
    if (v)
      into = v;
  };
  for (const auto &s : results.spans) {
    const bool receiver = s.side == LinkSide::Receiver;
    auto entry = span_of(delays, link, receiver, word_of(s, link));
    if (entry == delays.spans.end())
      entry = delays.spans.insert(entry, SpanDelays{s.side, word_of(s, link), {}, {}, {}});
    put(entry->forward_ps, s.forward_ps);
    put(entry->ready_ps, s.ready_ps);
    put(entry->turn_ps, s.turn_ps);
  }
  if (results.crossing) {
    if (!delays.crossing)
      delays.crossing.emplace();
    put(delays.crossing->forward_ps, results.crossing->forward_ps);
    put(delays.crossing->ready_ps, results.crossing->ready_ps);
  }
}
// The delays of a chain span in the entry of a link: its span entry or its crossing entry.
struct Entry {
  MaybePs forward, ready, turn;
  MaybePs get(TimingSignal signal) const {
    return signal == TimingSignal::Forward ? forward : signal == TimingSignal::Ready ? ready : turn;
  }
};
template <class Delays>
Entry entry_of(Delays &delays, const LinkPlan &link, const Chain &c, const ChainItem &item) {
  if (!item.position)
    return delays.crossing ? Entry{delays.crossing->forward_ps, delays.crossing->ready_ps, {}}
                           : Entry{};
  const auto &p = c.positions.at(*item.position);
  const auto s = span_of(delays, link, p.receiver, p.word);
  return s == delays.spans.end() ? Entry{} : Entry{s->forward_ps, s->ready_ps, s->turn_ps};
}
void store(LinkDelays &delays, const LinkPlan &link, const Chain &c, const ChainItem &item) {
  if (!item.position) {
    if (delays.crossing)
      delays.crossing->forward_ps = item.forward, delays.crossing->ready_ps = item.ready;
    return;
  }
  const auto &p = c.positions.at(*item.position);
  if (const auto s = span_of(delays, link, p.receiver, p.word); s != delays.spans.end())
    s->forward_ps = item.forward, s->ready_ps = item.ready, s->turn_ps = item.turn;
}
} // namespace

LinkCarries carries_of(const LinkPlan &link) {
  switch (carried_by(link)) {
  case Carried::Writes:
    return LinkCarries::Writes;
  case Carried::Reads:
    return LinkCarries::Reads;
  case Carried::Both:
    break;
  }
  return LinkCarries::Both;
}

const LinkResults *results_of(const TimingResults *results, const LinkPlan &link) {
  if (!results)
    return nullptr;
  const auto it = std::ranges::find_if(results->links, [&](const LinkResults &r) {
    return configured(r, link) && r.carries == carries_of(link);
  });
  return it == results->links.end() ? nullptr : &*it;
}

std::map<std::string, int> stage_items(const Chain &chain, const LinkPlan &link) {
  // The pipes, the adapter spans and the crossing of a chain follow the stages of its link in
  // order (link_chain checks it).
  std::map<std::string, int> out;
  auto stage = link.stages.begin();
  for (int i = 0; i < static_cast<int>(chain.items.size()); ++i) {
    const auto &item = chain.items[static_cast<std::size_t>(i)];
    const bool staged = item.kind == ChainItem::Kind::Pipe ||
                        item.kind == ChainItem::Kind::Crossing ||
                        (item.kind == ChainItem::Kind::Span && item.adapter);
    if (staged && stage != link.stages.end())
      out[(stage++)->name] = i;
  }
  return out;
}

Chain applied_chain(const NetworkPlan &plan, const Definition &definition, const LinkPlan &link,
                    const AppliedDelays &applied, std::string_view field) {
  auto chain = link_chain(plan, definition, link, &applied.delays, field);
  // A span that only the results have has no link_timing entry to point at.
  const auto spans = std::string(field) + ".spans";
  for (auto &item : chain.items) {
    if (item.kind != ChainItem::Kind::Span || !item.position)
      continue;
    const auto &p = chain.positions.at(*item.position);
    const auto s = span_of(applied.delays, link, p.receiver, p.word);
    if (s != applied.delays.spans.end() &&
        static_cast<std::size_t>(s - applied.delays.spans.begin()) >= applied.estimated_spans)
      item.field = spans;
  }
  return chain;
}

AppliedDelays apply_results(const NetworkPlan &plan, const Definition &definition,
                            const LinkPlan &link, const LinkDelays *estimate,
                            const LinkResults &results, std::string_view field) {
  AppliedDelays out;
  out.delays = estimate ? *estimate : LinkDelays{results.graph, results.from, results.to};
  out.estimated_spans = out.delays.spans.size();
  const auto estimates = out.delays;
  overlay(out.delays, link, results);
  auto chain = applied_chain(plan, definition, link, out, field);
  LinkDelays measured{results.graph, results.from, results.to};
  overlay(measured, link, results);
  Sources sources;
  constexpr std::array signals{TimingSignal::Forward, TimingSignal::Ready, TimingSignal::Turn};
  for (int i = 0; i < static_cast<int>(chain.items.size()); ++i) {
    const auto &item = chain.items[static_cast<std::size_t>(i)];
    if (item.kind != ChainItem::Kind::Span)
      continue;
    const auto given = entry_of(measured, link, chain, item);
    for (const auto signal : signals)
      source_of(sources, i, signal) =
          given.get(signal) ? DelaySource::Measured : DelaySource::Estimate;
  }
  // The worst setup slack of each pair of points over the modes, in name order.
  std::map<std::pair<std::string, std::string>, std::int64_t> slack;
  for (const auto &p : results.paths)
    if (p.setup_slack_ps) {
      const auto [it, fresh] = slack.try_emplace({p.from, p.to}, *p.setup_slack_ps);
      if (!fresh)
        it->second = std::min(it->second, *p.setup_slack_ps);
    }
  Scaler scaler(chain, link, sources);
  for (const auto &[points, worst] : slack)
    scaler.row(points.first, points.second, worst);
  scaler.apply(chain);
  for (int i = 0; i < static_cast<int>(chain.items.size()); ++i) {
    auto &item = chain.items[static_cast<std::size_t>(i)];
    if (item.kind != ChainItem::Kind::Span)
      continue;
    store(out.delays, link, chain, item);
    const auto before = entry_of(estimates, link, chain, item);
    for (const auto signal : signals)
      if (signal != TimingSignal::Turn || item.adapter)
        out.rows.push_back({item.name, signal, before.get(signal), item.*delay_of(signal),
                            source_of(sources, i, signal)});
  }
  return out;
}

namespace {
// The checks of one link of the results against its planned link.
class LinkCheck {
public:
  LinkCheck(const LinkPlan &link, const LinkResults &results, const TimingResults &all,
            std::string at, std::vector<Diagnostic> &out)
      : link_(link), r_(results), all_(all), at_(std::move(at)), out_(out) {}

  void run() {
    for (std::size_t j = 0; j < r_.spans.size(); ++j)
      span(j);
    if (r_.crossing)
      crossing();
    for (std::size_t j = 0; j < r_.paths.size(); ++j)
      path(j);
  }

private:
  void fail(const std::string &field, std::string message) {
    out_.push_back(error(code, field, std::move(message)));
  }
  void delay(const std::optional<std::uint64_t> &value, const std::string &field) {
    if (value && *value > most_ps)
      fail(field, "A delay is 0 to 1000000000 ps");
  }
  void span(std::size_t j) {
    const auto &s = r_.spans[j];
    const auto field = at_ + ".spans[" + std::to_string(j) + "]";
    if (s.side != LinkSide::Sender && s.side != LinkSide::Receiver)
      return fail(field + ".side", "Expected sender or receiver");
    const bool sender = s.side == LinkSide::Sender;
    const auto &words = sender ? link_.sender_words : link_.receiver_words;
    const auto word = word_of(s, link_);
    const auto found = std::ranges::find(words, word);
    const std::string side = sender ? "sender" : "receiver";
    if (found == words.end()) {
      std::string legal;
      for (const auto w : words)
        legal += (legal.empty() ? "" : ", ") + std::to_string(w);
      return fail(field + ".word_bytes", "The " + side + " side of this link has no position of " +
                                             std::to_string(word) +
                                             "-byte words. Its positions pass " + legal + " bytes");
    }
    if (!sender && found + 1 == words.end())
      return fail(field, "No span follows the last receiver position: the link ends there");
    for (std::size_t i = 0; i < j; ++i)
      if (r_.spans[i].side == s.side && word_of(r_.spans[i], link_) == word)
        fail(field, "Another row has the delays of the span after the " + side + " position of " +
                        std::to_string(word) + "-byte words");
    if (!s.forward_ps && !s.ready_ps && !s.turn_ps)
      fail(field, "The span has no delay");
    if (s.turn_ps && sender && found + 1 == words.end())
      fail(field + ".turn_ps", "The link wire passes no adapter and has no turn");
    delay(s.forward_ps, field + ".forward_ps");
    delay(s.ready_ps, field + ".ready_ps");
    delay(s.turn_ps, field + ".turn_ps");
  }
  void crossing() {
    const auto field = at_ + ".crossing";
    if (order(crossing_name()) < 0)
      return fail(field, "The link has no clock crossing");
    if (!r_.crossing->forward_ps && !r_.crossing->ready_ps)
      fail(field, "The crossing has no delay");
    delay(r_.crossing->forward_ps, field + ".forward_ps");
    delay(r_.crossing->ready_ps, field + ".ready_ps");
  }
  // The place of a point in data flow order: -1 and the stage count for the ends, -2 for a
  // name that the link does not have.
  int order(const std::string &name) const {
    if (name == sender_end)
      return -1;
    if (name == receiver_end)
      return static_cast<int>(link_.stages.size());
    const auto it = std::ranges::find(link_.stages, name, &StagePlan::name);
    return it == link_.stages.end() ? -2 : static_cast<int>(it - link_.stages.begin());
  }
  std::string crossing_name() const {
    const auto it = std::ranges::find(link_.stages, StageKind::Crossing, &StagePlan::kind);
    return it == link_.stages.end() ? std::string("?") : it->name;
  }
  void slack(const std::optional<std::int64_t> &value, const std::string &field) {
    constexpr auto most = static_cast<std::int64_t>(most_ps);
    if (value && (*value > most || *value < -most))
      fail(field, "A slack is -1000000000 to 1000000000 ps");
  }
  void path(std::size_t j) {
    const auto &p = r_.paths[j];
    const auto field = at_ + ".paths[" + std::to_string(j) + "]";
    if (std::ranges::find(all_.modes, p.mode) == all_.modes.end())
      fail(field + ".mode", "The results declare no mode " + p.mode);
    const int a = order(p.from), b = order(p.to);
    for (const auto &[at, name, key] :
         {std::tuple{a, &p.from, ".from"}, std::tuple{b, &p.to, ".to"}})
      if (at == -2)
        fail(field + key, "The link has no stage " + *name +
                              ". A point is a stage name of the path report, " + sender_end +
                              " or " + receiver_end);
    const int cut = order(crossing_name());
    if (a != -2 && b != -2 && cut >= 0 && std::min(a, b) < cut && cut < std::max(a, b))
      fail(field, "No path passes the clock crossing between " + p.from + " and " + p.to);
    if (!p.setup_slack_ps && !p.hold_slack_ps)
      fail(field, "The path has no slack");
    slack(p.setup_slack_ps, field + ".setup_slack_ps");
    slack(p.hold_slack_ps, field + ".hold_slack_ps");
    for (std::size_t i = 0; i < j; ++i)
      if (r_.paths[i].mode == p.mode && r_.paths[i].from == p.from && r_.paths[i].to == p.to)
        fail(field, "Mode " + p.mode + " has the path from " + p.from + " to " + p.to + " twice");
  }

  const LinkPlan &link_;
  const LinkResults &r_;
  const TimingResults &all_;
  std::string at_;
  std::vector<Diagnostic> &out_;
};
} // namespace

std::vector<Diagnostic> check_timing_results(const NetworkPlan &plan, const TimingResults &results,
                                             std::string_view fingerprint) {
  std::vector<Diagnostic> out;
  if (results.design != fingerprint)
    return {error("NCL_TIMING_RESULT_DESIGN", "timing_results.design",
                  "The results are of design " + results.design + ". This definition generates " +
                      std::string(fingerprint) +
                      ", the fingerprints.rtl value of its dependency file")};
  for (std::size_t i = 0; i < results.modes.size(); ++i) {
    const auto field = "timing_results.modes[" + std::to_string(i) + "]";
    if (results.modes[i].empty())
      out.push_back(error(code, field, "A mode has a name"));
    if (std::ranges::find(results.modes.begin(), results.modes.begin() + static_cast<long>(i),
                          results.modes[i]) != results.modes.begin() + static_cast<long>(i))
      out.push_back(error(code, field, "The results declare mode " + results.modes[i] + " twice"));
  }
  for (std::size_t k = 0; k < results.links.size(); ++k) {
    const auto &r = results.links[k];
    const auto field = "timing_results.links[" + std::to_string(k) + "]";
    if (r.graph != LinkGraph::Request && r.graph != LinkGraph::Response) {
      out.push_back(error(code, field + ".graph", "Expected request or response"));
      continue;
    }
    std::vector<const LinkPlan *> lanes;
    for (const auto &l : plan.links)
      if (configured(r, l))
        lanes.push_back(&l);
    if (lanes.empty()) {
      out.push_back(
          error(code, field,
                "The " + graph_name(r.graph) + " graph has no link " + r.from + " -> " + r.to));
      continue;
    }
    const auto link =
        std::ranges::find_if(lanes, [&](const LinkPlan *l) { return carries_of(*l) == r.carries; });
    if (link == lanes.end()) {
      out.push_back(
          error(code, field + ".carries",
                "Link " + r.from + " -> " + r.to +
                    (lanes.size() == 1 ? " has shared read and write paths. Expected both"
                                       : " has separate read and write paths. Expected writes or "
                                         "reads")));
      continue;
    }
    for (std::size_t j = 0; j < k; ++j)
      if (results.links[j].graph == r.graph && results.links[j].carries == r.carries &&
          results.links[j].from == r.from && results.links[j].to == r.to)
        out.push_back(error(code, field,
                            "Link " + r.from + " -> " + r.to + " has results for " +
                                carries_name(r.carries) + " twice"));
    LinkCheck(**link, r, results, field, out).run();
  }
  return out;
}
std::string rtl_fingerprint(const ArtifactSet &artifacts) {
  const auto file = std::ranges::find_if(
      artifacts, [](const Artifact &a) { return a.path.ends_with(".dependency.json"); });
  if (file == artifacts.end())
    throw std::logic_error("The artifacts have no dependency file");
  return nlohmann::json::parse(file->text).at("fingerprints").at("rtl").get<std::string>();
}

DesignNames design_names(const ArtifactSet &artifacts, const nlohmann::json &map) {
  DesignNames out;
  const auto top = map.at("module").get<std::string>() + ".v";
  const auto rtl = std::ranges::find(artifacts, top, &Artifact::path);
  if (rtl == artifacts.end())
    throw std::logic_error("The artifacts have no top module file");
  // Every name nl_internal_v<number> of the RTL: its registers, its wires, and its synchronizer
  // and clock gate instances. Synthesis can name a register after a wire, for example the bits of
  // a recoded state register after the compares that read the state.
  constexpr std::string_view stem = "nl_internal_v";
  const std::string_view text = rtl->text;
  for (auto at = text.find(stem); at != std::string_view::npos; at = text.find(stem, at + 1)) {
    auto end = at + stem.size();
    std::uint64_t number = 0;
    while (end < text.size() && text[end] >= '0' && text[end] <= '9')
      number = number * 10 + static_cast<std::uint64_t>(text[end++] - '0');
    if (end > at + stem.size())
      out.registers.try_emplace(number);
  }
  for (const auto &store : map.at("network").at("storage"))
    for (const auto *key : {"control", "payload"})
      for (const auto &value : store.at(key)) {
        const auto name = value.get<std::string>();
        if (name.starts_with("value/"))
          out.registers[std::stoull(name.substr(6))] = store.at("resource").get<std::string>();
      }
  for (const auto &port : map.at("ports"))
    out.ports.insert(port.at("name").get<std::string>());
  return out;
}

Status check_results(const NetworkPlan &plan, const GenerationOptions &options,
                     const ArtifactSet *artifacts) {
  if (!options.timing_results)
    return Status::success({});
  std::optional<Result<ArtifactSet>> emitted;
  if (!artifacts) {
    emitted = emit_axi4_network(plan, options.register_reset);
    if (!*emitted)
      return Status::failure(emitted->diagnostics());
    artifacts = &emitted->value();
  }
  auto problems = check_timing_results(plan, *options.timing_results, rtl_fingerprint(*artifacts));
  if (!problems.empty())
    return Status::failure(std::move(problems));
  return Status::success({});
}
} // namespace nocloom::detail
