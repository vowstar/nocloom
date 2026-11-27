// Timing report paths placed on the switch links of a plan (docs/timing-results.md).
#include "timing_results.hpp"
#include <algorithm>
#include <deque>
#include <optional>
#include <tuple>

namespace nocloom::detail {
namespace {
bool word_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
         c == '$';
}
// The number of the register net in a cell name: nl_internal_v<number> at the start of a name
// part, followed by no letter or digit. Synthesis adds _reg, a bit index or its own suffix.
std::optional<std::uint64_t> register_number(std::string_view cell) {
  constexpr std::string_view stem = "nl_internal_v";
  for (auto at = cell.find(stem); at != std::string_view::npos; at = cell.find(stem, at + 1)) {
    if (at > 0 && word_char(cell[at - 1]))
      continue;
    auto end = at + stem.size();
    std::uint64_t number = 0;
    while (end < cell.size() && cell[end] >= '0' && cell[end] <= '9' && end - at < 32)
      number = number * 10 + static_cast<std::uint64_t>(cell[end++] - '0');
    const bool digits = end > at + stem.size();
    if (digits &&
        (end == cell.size() || !word_char(cell[end]) || cell[end] == '_' || cell[end] == '$'))
      return number;
  }
  return std::nullopt;
}
// A port name of a cell name: without an escape and without a bit index.
std::string port_name(std::string_view cell) {
  if (!cell.empty() && cell.front() == '\\')
    cell.remove_prefix(1);
  return std::string(cell.substr(0, cell.find('[')));
}

// Where a register is: in a stage of a link, in a switch or endpoint, or nowhere a link reaches.
struct Place {
  enum class Kind : std::uint8_t { None, Stage, Object };
  Kind kind = Kind::None;
  std::size_t link = 0;
  // The stage name, or the object (source/<name>, target/<name>, req/<node>, rsp/<node>).
  std::string name;
};
// A place against a link: in a stage of it, before it, after it, beside it in the same graph,
// or with no relation that places a path.
enum class Side : std::uint8_t { None, In, Up, Down, Beside };
struct Row {
  std::size_t link = 0;
  std::string from, to;
};

class Placer {
public:
  Placer(const NetworkPlan &plan, const DesignNames &design) : plan_(plan), names_(design) {
    for (std::size_t l = 0; l < plan.links.size(); ++l) {
      const auto &link = plan.links[l];
      for (const auto &s : link.stages)
        stages_[s.name] = l;
      objects_.insert({link.from, link.to});
      for (const bool receiver : {false, true})
        joins_[link.join_id(receiver)] = receiver ? link.to : link.from;
      edges_[{link.response, link.from}].push_back(l);
      back_[{link.response, link.to}].push_back(l);
    }
  }

  TimingResults run(const std::vector<TimingReport> &reports, std::string design,
                    ForeignRegisters &foreign) {
    TimingResults out;
    out.design = std::move(design);
    // Per link, mode and pair of points: the worst setup slack and the worst hold slack.
    using Slacks = std::pair<std::optional<std::int64_t>, std::optional<std::int64_t>>;
    std::map<std::tuple<std::size_t, std::size_t, std::string, std::string>, Slacks> worst;
    std::set<std::string> unknown;
    std::map<std::tuple<std::size_t, TimingCheck, std::string, std::string>, std::int64_t> failing;
    for (const auto &report : reports) {
      auto mode = std::ranges::find(out.modes, report.mode);
      if (mode == out.modes.end())
        mode = out.modes.insert(mode, report.mode);
      const auto m = static_cast<std::size_t>(mode - out.modes.begin());
      for (const auto &path : report.paths) {
        const auto *rows = placed(path, unknown, foreign);
        if (!rows || rows->empty()) {
          ++out.unplaced_paths;
          if (path.slack_ps < 0) {
            const auto [it, fresh] =
                failing.try_emplace({m, path.check, path.startpoint, path.endpoint}, path.slack_ps);
            it->second = std::min(it->second, path.slack_ps);
          }
          continue;
        }
        for (const auto &row : *rows) {
          auto &slacks = worst[{row.link, m, row.from, row.to}];
          auto &slack = path.check == TimingCheck::Hold ? slacks.second : slacks.first;
          slack = slack ? std::min(*slack, path.slack_ps) : path.slack_ps;
        }
      }
    }
    out.unknown_registers.assign(unknown.begin(), unknown.end());
    foreign.count = foreign_.size();
    for (const auto &[key, slack] : failing) {
      const auto &[m, check, start, end] = key;
      out.unplaced_failures.push_back({out.modes[m], {start, end, check, slack}});
    }
    // One entry for each hardware link: the write link and the read link of a configured link
    // with separate paths each have their own.
    std::optional<std::size_t> last;
    for (const auto &[key, slacks] : worst) {
      const auto &[l, m, from, to] = key;
      const auto &link = plan_.links[l];
      if (last != l)
        out.links.push_back({link.response ? LinkGraph::Response : LinkGraph::Request,
                             carries_of(link),
                             link.from_name,
                             link.to_name,
                             {},
                             std::nullopt,
                             {}});
      last = l;
      out.links.back().paths.push_back({out.modes[m], from, to, slacks.first, slacks.second});
    }
    return out;
  }

private:
  // The place of a register cell; no value for a name that the design does not have. A register
  // name of a generated design whose number no name of this RTL has is foreign.
  std::optional<Place> place(const std::string &cell, bool &foreign) const {
    const auto number = register_number(cell);
    if (!number)
      return names_.ports.contains(port_name(cell)) ? std::optional{Place{}} : std::nullopt;
    const auto reg = names_.registers.find(*number);
    foreign = reg == names_.registers.end();
    if (foreign)
      return std::nullopt;
    return place_of(reg->second);
  }
  Place place_of(const std::string &resource) const {
    constexpr std::string_view receive = "/receive";
    const auto stage = resource.ends_with(receive)
                           ? resource.substr(0, resource.size() - receive.size())
                           : resource;
    if (const auto it = stages_.find(stage); it != stages_.end())
      return {Place::Kind::Stage, it->second, stage};
    std::string object;
    // The join of the two links of a configured link with separate paths at one of its ends
    // (LinkPlan::join_id) belongs to the switch at that end.
    if (const auto it = joins_.find(resource); it != joins_.end())
      object = it->second;
    else if (resource.starts_with("graph/"))
      object = resource.substr(6, resource.find('>') == std::string::npos ? std::string::npos
                                                                          : resource.find('>') - 6);
    else if (resource.starts_with("source/") || resource.starts_with("target/"))
      object = endpoint_owner(resource);
    else if (resource.starts_with("burst_service/"))
      object = "target/" + resource.substr(14, resource.find('/', 14) == std::string::npos
                                                   ? std::string::npos
                                                   : resource.find('/', 14) - 14);
    return objects_.contains(object) ? Place{Place::Kind::Object, 0, object} : Place{};
  }

  // The objects that reach the sending end of a link, and those its receiving end reaches.
  const std::set<std::string> &reach(std::size_t l, bool up) {
    auto &cached = (up ? ups_ : downs_)[l];
    if (!cached) {
      const auto &link = plan_.links[l];
      cached = walk(link.response, {up ? link.from : link.to}, up, plan_.links.size());
    }
    return *cached;
  }
  // The objects on a walk from the start along the links of a graph, or against them, without
  // the link `without`.
  std::set<std::string> walk(bool response, std::set<std::string> seen, bool against,
                             std::size_t without) const {
    std::deque<std::string> todo(seen.begin(), seen.end());
    while (!todo.empty()) {
      const auto at = todo.front();
      todo.pop_front();
      const auto &next = against ? back_ : edges_;
      const auto it = next.find({response, at});
      for (const auto l : it == next.end() ? std::vector<std::size_t>{} : it->second) {
        const auto &other = against ? plan_.links[l].from : plan_.links[l].to;
        if (l != without && seen.insert(other).second)
          todo.push_back(other);
      }
    }
    return seen;
  }
  Side side(const Place &p, std::size_t l) {
    if (p.kind == Place::Kind::None)
      return Side::None;
    if (p.kind == Place::Kind::Stage && p.link == l)
      return Side::In;
    const auto &link = plan_.links[l];
    if (p.kind == Place::Kind::Stage && plan_.links[p.link].response != link.response)
      return Side::None;
    const bool up = reach(l, true).contains(below(p)), down = reach(l, false).contains(above(p));
    return up && down ? Side::None : up ? Side::Up : down ? Side::Down : Side::Beside;
  }
  // The object that a place reaches first along the links, and the one that reaches it last.
  const std::string &below(const Place &p) const {
    return p.kind == Place::Kind::Stage ? plan_.links[p.link].to : p.name;
  }
  const std::string &above(const Place &p) const {
    return p.kind == Place::Kind::Stage ? plan_.links[p.link].from : p.name;
  }
  // The objects that a place reaches (down) or that reach it (up) in the graph of a link,
  // without that link when `avoid` is set.
  const std::set<std::string> &around(std::size_t l, const Place &p, bool up, bool avoid) {
    const auto &start = up ? above(p) : below(p);
    auto &cached = around_[{avoid ? l : plan_.links.size(), plan_.links[l].response, up, start}];
    if (!cached)
      cached = walk(plan_.links[l].response, {start}, up, avoid ? l : plan_.links.size());
    return *cached;
  }
  static bool meet(const std::set<std::string> &a, const std::set<std::string> &b) {
    return std::ranges::any_of(a, [&](const std::string &x) { return b.contains(x); });
  }
  // Whether a route runs from the place `from` to the place `to` without the link.
  bool bypass(std::size_t l, const Place &from, const Place &to) {
    return around(l, from, false, true).contains(above(to));
  }
  // The end of a link that a path takes to or from a place beside the link: the receiver end
  // when the two meet below the link, the sender end when they meet above it. `near` is the
  // place on the link, `where` its side. No end when both or neither fit, or when a route from
  // the near place meets the other place without the link.
  std::optional<bool> turn(std::size_t l, const Place &near, Side where, const Place &beside) {
    const bool under =
        where != Side::Down && meet(around(l, beside, false, false), reach(l, false)) &&
        (where == Side::In || !meet(around(l, near, false, true), around(l, beside, false, false)));
    const bool over =
        where != Side::Up && meet(around(l, beside, true, false), reach(l, true)) &&
        (where == Side::In || !meet(around(l, near, true, true), around(l, beside, true, false)));
    if (under == over)
      return std::nullopt;
    return under;
  }
  // The clock crossing of a link stands between two of its points.
  static bool crossed(const LinkPlan &link, const std::string &from, const std::string &to) {
    const auto order = [&](const std::string &name) {
      if (name == sender_end)
        return -1;
      if (name == receiver_end)
        return static_cast<int>(link.stages.size());
      return static_cast<int>(std::ranges::find(link.stages, name, &StagePlan::name) -
                              link.stages.begin());
    };
    const auto cut = std::ranges::find(link.stages, StageKind::Crossing, &StagePlan::kind);
    const int a = order(from), b = order(to), x = static_cast<int>(cut - link.stages.begin());
    return cut != link.stages.end() && std::min(a, b) < x && x < std::max(a, b);
  }
  std::optional<Row> row(std::size_t l, const Place &a, const Place &b) {
    const auto sa = side(a, l), sb = side(b, l);
    const auto point = [](Side s, const Place &p) {
      return s == Side::In ? p.name : s == Side::Up ? sender_end : receiver_end;
    };
    // No row for a path that stays on one side of the link or beside it.
    if (sa == Side::None || sb == Side::None || (sa == sb && sa != Side::In))
      return std::nullopt;
    Row out{l, {}, {}};
    if (sa == Side::Beside || sb == Side::Beside) {
      // The path turns in a switch: it passes this link on one leg and other links on the
      // other leg.
      const bool first = sb == Side::Beside;
      const auto end = turn(l, first ? a : b, first ? sa : sb, first ? b : a);
      if (!end)
        return std::nullopt;
      const auto &far = *end ? receiver_end : sender_end;
      out.from = first ? point(sa, a) : far;
      out.to = first ? far : point(sb, b);
    } else {
      // A path between the two sides passes the link when no route goes around it.
      if (sa == Side::Up && sb == Side::Down && bypass(l, a, b))
        return std::nullopt;
      if (sa == Side::Down && sb == Side::Up && bypass(l, b, a))
        return std::nullopt;
      out.from = point(sa, a);
      out.to = point(sb, b);
    }
    if (out.from == out.to || crossed(plan_.links[l], out.from, out.to))
      return std::nullopt;
    return out;
  }
  // The rows of a reported path, by the resources of its two registers; null for a register
  // that the design does not have.
  const std::vector<Row> *placed(const ReportedPath &path, std::set<std::string> &unknown,
                                 ForeignRegisters &foreign) {
    std::optional<Place> places[2];
    for (const auto k : {0, 1}) {
      const auto &cell = k == 0 ? path.startpoint : path.endpoint;
      bool other = false;
      places[k] = place(cell, other);
      if (other && foreign_.insert(*register_number(cell)).second && foreign.first.empty())
        foreign.first = cell;
      else if (!places[k] && !other)
        unknown.insert(cell);
    }
    const auto &a = places[0], &b = places[1];
    if (!a || !b)
      return nullptr;
    const auto key = std::tuple{a->kind, a->name, b->kind, b->name};
    const auto [it, fresh] = rows_.try_emplace(key);
    if (fresh)
      for (std::size_t l = 0; l < plan_.links.size(); ++l)
        if (!plan_.links[l].from_name.empty())
          if (auto r = row(l, *a, *b))
            it->second.push_back(std::move(*r));
    return &it->second;
  }

  const NetworkPlan &plan_;
  const DesignNames &names_;
  std::map<std::string, std::size_t> stages_;
  std::set<std::string> objects_;
  std::map<std::string, std::string> joins_;
  std::set<std::uint64_t> foreign_;
  std::map<std::pair<bool, std::string>, std::vector<std::size_t>> edges_, back_;
  std::map<std::size_t, std::optional<std::set<std::string>>> ups_, downs_;
  std::map<std::tuple<std::size_t, bool, bool, std::string>, std::optional<std::set<std::string>>>
      around_;
  std::map<std::tuple<Place::Kind, std::string, Place::Kind, std::string>, std::vector<Row>> rows_;
};
} // namespace

TimingResults place_timing_reports(const NetworkPlan &plan, const DesignNames &known,
                                   const std::vector<TimingReport> &reports, std::string design,
                                   ForeignRegisters &foreign) {
  return Placer(plan, known).run(reports, std::move(design), foreign);
}
} // namespace nocloom::detail
