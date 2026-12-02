// The text adapter of traffic matrices (TrafficMatrix). It checks the form of
// the file. link_loads checks every value against the plan.
#include "../core/rational.hpp"
#include "nocloom/config.hpp"
#include "reader.hpp"
#include <array>
#include <cctype>
#include <numeric>
#include <sstream>
#include <yaml-cpp/parser.h>

namespace nocloom::config {
namespace {
using detail::Guard;
using detail::ParseFailure;
using detail::Reader;
using nocloom::detail::ratio;
using nocloom::detail::RationalRange;
using nocloom::detail::wide_add;
using nocloom::detail::wide_mul;

std::string_view trimmed(std::string_view text) {
  while (!text.empty() && text.front() == ' ')
    text.remove_prefix(1);
  while (!text.empty() && text.back() == ' ')
    text.remove_suffix(1);
  return text;
}
// A decimal number without a sign or an exponent, such as 400 or 2.5.
std::optional<Rational> decimal(std::string_view text) {
  const auto point = text.find('.');
  const auto whole = text.substr(0, point);
  const auto part = point == std::string_view::npos ? std::string_view{} : text.substr(point + 1);
  const auto digits = [](std::string_view s) {
    return !s.empty() && s.find_first_not_of("0123456789") == std::string_view::npos;
  };
  if (!digits(whole) || (point != std::string_view::npos && !digits(part)))
    return std::nullopt;
  const auto digit = [](RationalWord sum, char c) {
    return wide_add(wide_mul(sum, 10), static_cast<unsigned>(c - '0'));
  };
  const RationalWord numerator =
      std::accumulate(part.begin(), part.end(),
                      std::accumulate(whole.begin(), whole.end(), RationalWord{0}, digit), digit);
  RationalWord denominator = 1;
  for (std::size_t i = 0; i < part.size(); ++i)
    denominator = wide_mul(denominator, 10);
  return ratio(numerator, denominator);
}
// A decimal number or a fraction of two whole numbers, such as 120, 0.75 or 3/4.
std::optional<Rational> fraction(std::string_view text) {
  const auto slash = text.find('/');
  if (slash == std::string_view::npos)
    return decimal(text);
  const auto top = text.substr(0, slash), bottom = text.substr(slash + 1);
  if (top.find('.') != std::string_view::npos || bottom.find('.') != std::string_view::npos)
    return std::nullopt;
  const auto a = decimal(top), b = decimal(bottom);
  if (!a || !b || b->numerator == 0)
    return std::nullopt;
  return ratio(a->numerator, b->numerator);
}
struct Unit {
  std::string_view name;
  TrafficRateUnit unit = TrafficRateUnit::Transactions;
  std::uint64_t scale = 1;
};
constexpr std::array<Unit, 9> units{{{"/s", TrafficRateUnit::Transactions, 1},
                                     {"k/s", TrafficRateUnit::Transactions, 1000},
                                     {"M/s", TrafficRateUnit::Transactions, 1000000},
                                     {"G/s", TrafficRateUnit::Transactions, 1000000000},
                                     {"B/s", TrafficRateUnit::Bytes, 1},
                                     {"kB/s", TrafficRateUnit::Bytes, 1000},
                                     {"MB/s", TrafficRateUnit::Bytes, 1000000},
                                     {"GB/s", TrafficRateUnit::Bytes, 1000000000},
                                     {"TB/s", TrafficRateUnit::Bytes, 1000000000000}}};
constexpr std::array<std::string_view, 10> bit_units{"b/s", "kb/s", "Mb/s", "Gb/s", "Tb/s",
                                                     "bps", "kbps", "Mbps", "Gbps", "Tbps"};

class TrafficReader {
public:
  TrafficReader(std::string_view text, std::string_view label) : r_(text, label) {}

  ParsedTraffic run(const YAML::Node &root) {
    r_.object(root, "", {"traffic_version", "flows", "targets", "clocks", "cuts", "caches"});
    const auto declared = r_.field(root, "traffic_version", "traffic_version");
    out_.traffic_version = r_.integer(declared, "traffic_version");
    if (out_.traffic_version != 1)
      r_.fail("NCL_SCHEMA_VERSION", "traffic_version", "Only traffic version 1 is supported",
              declared.Mark());
    each(r_.field(root, "flows", "flows"), "flows",
         [&](const auto &n, const auto &at) { flow(n, at); });
    if (root["targets"])
      each(root["targets"], "targets", [&](const auto &n, const auto &at) { target(n, at); });
    if (root["clocks"])
      each(root["clocks"], "clocks", [&](const auto &n, const auto &at) { clock(n, at); });
    if (root["cuts"])
      each(root["cuts"], "cuts", [&](const auto &n, const auto &at) { cut(n, at); });
    if (root["caches"])
      each(root["caches"], "caches", [&](const auto &n, const auto &at) { cache(n, at); });
    return {std::move(out_), std::move(r_.sources)};
  }

private:
  template <class Item> void each(const YAML::Node &list, const std::string &path, Item item) {
    r_.sequence(list, path);
    r_.note(path, list.Mark());
    std::size_t index = 0;
    for (const auto &node : list) {
      const auto at = path + "[" + std::to_string(index++) + "]";
      r_.note(at, node.Mark());
      item(node, at);
    }
  }
  std::string scalar(const YAML::Node &node, const std::string &path, const char *expected) {
    if (!node.IsScalar())
      r_.fail("NCL_SCHEMA_TYPE", path, std::string("Expected ") + expected, node.Mark());
    return node.Scalar();
  }
  // A name is taken as written, also one that YAML would read as a number.
  std::string name(const YAML::Node &item, const char *key, const std::string &at) {
    const auto path = at + "." + key;
    auto text = scalar(r_.field(item, key, path), path, "a name");
    if (text.empty())
      r_.fail("NCL_SCHEMA_TYPE", path, "Expected a name", item[key].Mark());
    return text;
  }
  // A whole number in decimal or 0x hexadecimal, with optional _ between two digits.
  std::uint64_t whole(const YAML::Node &node, const std::string &path) {
    auto text = scalar(node, path, "a whole number");
    const int radix = text.starts_with("0x") ? 16 : 10;
    const auto digit = [&](char c) {
      return radix == 16 ? std::isxdigit(static_cast<unsigned char>(c)) != 0
                         : std::isdigit(static_cast<unsigned char>(c)) != 0;
    };
    const std::size_t prefix = radix == 16 ? 2 : 0;
    for (auto at = text.find('_'); at != std::string::npos; at = text.find('_', at + 1))
      if (at <= prefix || at + 1 >= text.size() || !digit(text[at - 1]) || !digit(text[at + 1]))
        r_.fail("NCL_SCHEMA_TYPE", path, "An underscore stands only between two digits",
                node.Mark());
    std::erase(text, '_');
    std::string_view view = text;
    if (radix == 16)
      view.remove_prefix(2);
    std::uint64_t value = 0;
    const auto done = std::from_chars(view.data(), view.data() + view.size(), value, radix);
    if (view.empty() || done.ptr != view.data() + view.size() ||
        done.ec == std::errc::invalid_argument)
      r_.fail("NCL_SCHEMA_TYPE", path, "Expected a whole number in decimal or 0x hexadecimal",
              node.Mark());
    if (done.ec != std::errc{})
      r_.fail("NCL_TRAFFIC_RANGE", path, "The number does not fit 64 bits", node.Mark());
    return value;
  }
  Rational number(const YAML::Node &node, const std::string &path) {
    const auto text = scalar(node, path, "a number");
    try {
      if (const auto value = fraction(trimmed(text)))
        return *value;
    } catch (const RationalRange &) {
      r_.fail("NCL_TRAFFIC_RANGE", path, "The number does not fit a 128-bit fraction", node.Mark());
    }
    r_.fail("NCL_SCHEMA_TYPE", path,
            "Expected a decimal number or a fraction of two whole numbers, without a sign",
            node.Mark());
  }
  void rate(const YAML::Node &node, const std::string &path, TrafficFlow &flow) {
    const auto text = scalar(node, path, "a rate with a unit, such as 400 M/s");
    const std::string_view view = trimmed(text);
    if (view.starts_with('-'))
      r_.fail("NCL_TRAFFIC_RANGE", path, "A rate cannot be negative", node.Mark());
    const auto split = std::min(view.find_first_not_of("0123456789."), view.size());
    const auto unit = trimmed(view.substr(split));
    if (unit.empty())
      r_.fail("NCL_TRAFFIC_UNIT", path, "The rate needs a unit, such as M/s or GB/s", node.Mark());
    if (std::ranges::find(bit_units, unit) != bit_units.end())
      r_.fail("NCL_TRAFFIC_UNIT", path,
              "Bit units are not accepted. Give bytes, such as GB/s, or transactions, such as "
              "M/s",
              node.Mark());
    const auto known = std::ranges::find(units, unit, &Unit::name);
    if (known == units.end())
      r_.fail("NCL_TRAFFIC_UNIT", path,
              "Unknown unit " + std::string(unit) +
                  ". Expected /s, k/s, M/s, G/s, B/s, kB/s, MB/s, GB/s or TB/s",
              node.Mark());
    try {
      if (const auto value = decimal(view.substr(0, split))) {
        flow.rate = nocloom::detail::operator*(*value, Rational{known->scale, 1});
        flow.rate_unit = known->unit;
        return;
      }
    } catch (const RationalRange &) {
      r_.fail("NCL_TRAFFIC_RANGE", path, "The rate does not fit a 128-bit fraction", node.Mark());
    }
    r_.fail("NCL_SCHEMA_TYPE", path, "Expected a decimal number before the unit", node.Mark());
  }
  std::string choice(const YAML::Node &item, const char *key, const std::string &at,
                     std::initializer_list<std::string_view> values) {
    const auto path = at + "." + key;
    const auto node = r_.field(item, key, path);
    const auto text = scalar(node, path, "a word");
    if (std::ranges::find(values, text) == values.end()) {
      std::string list;
      for (const auto value : values)
        list += (list.empty() ? "" : ", ") + std::string(value);
      r_.fail("NCL_SCHEMA_TYPE", path, "Expected one of: " + list, node.Mark());
    }
    return text;
  }
  void flow(const YAML::Node &item, const std::string &at) {
    r_.object(item, at,
              {"name", "initiator", "route_class", "ids", "direction", "rate", "bytes", "alignment",
               "addresses", "address_space", "burst", "beat_bytes", "exclusive"});
    TrafficFlow f;
    f.name = name(item, "name", at);
    f.initiator = name(item, "initiator", at);
    f.direction = choice(item, "direction", at, {"read", "write"}) == "read"
                      ? TrafficDirection::Read
                      : TrafficDirection::Write;
    if (item["address_space"])
      f.address_space = choice(item, "address_space", at, {"physical", "virtual"}) == "virtual"
                            ? TrafficAddressSpace::Virtual
                            : TrafficAddressSpace::Physical;
    rate(r_.field(item, "rate", at + ".rate"), at + ".rate", f);
    f.bytes = whole(r_.field(item, "bytes", at + ".bytes"), at + ".bytes");
    f.alignment = whole(r_.field(item, "alignment", at + ".alignment"), at + ".alignment");
    each(r_.field(item, "addresses", at + ".addresses"), at + ".addresses",
         [&](const YAML::Node &range, const std::string &path) {
           r_.object(range, path, {"base", "size", "weight"});
           TrafficRange out;
           out.base = whole(r_.field(range, "base", path + ".base"), path + ".base");
           out.size = whole(r_.field(range, "size", path + ".size"), path + ".size");
           if (range["weight"])
             out.weight = whole(r_.field(range, "weight", path + ".weight"), path + ".weight");
           f.addresses.push_back(out);
         });
    if (item["route_class"])
      f.route_class = r_.integer(r_.field(item, "route_class", at + ".route_class"),
                                 at + ".route_class", "NCL_TRAFFIC_RANGE");
    if (item["ids"]) {
      const auto path = at + ".ids";
      const auto ids = r_.field(item, "ids", path);
      r_.object(ids, path, {"first", "last"});
      f.ids = TrafficIds{whole(r_.field(ids, "first", path + ".first"), path + ".first"),
                         whole(r_.field(ids, "last", path + ".last"), path + ".last")};
    }
    if (item["burst"]) {
      const auto kind = choice(item, "burst", at, {"incr", "wrap", "fixed"});
      f.burst = kind == "wrap"    ? TrafficBurst::Wrap
                : kind == "fixed" ? TrafficBurst::Fixed
                                  : TrafficBurst::Incr;
    }
    if (item["beat_bytes"])
      f.beat_bytes = whole(r_.field(item, "beat_bytes", at + ".beat_bytes"), at + ".beat_bytes");
    if (item["exclusive"])
      f.exclusive = r_.boolean(r_.field(item, "exclusive", at + ".exclusive"), at + ".exclusive");
    out_.flows.push_back(std::move(f));
  }
  void target(const YAML::Node &item, const std::string &at) {
    r_.object(item, at, {"name", "occupancy_ns", "responses"});
    TrafficTarget t;
    t.name = name(item, "name", at);
    if (item["occupancy_ns"])
      t.occupancy_ns =
          number(r_.field(item, "occupancy_ns", at + ".occupancy_ns"), at + ".occupancy_ns");
    if (item["responses"])
      t.responses = choice(item, "responses", at, {"contiguous", "gaps"}) == "contiguous"
                        ? TrafficResponses::Contiguous
                        : TrafficResponses::Gaps;
    out_.targets.push_back(std::move(t));
  }
  void clock(const YAML::Node &item, const std::string &at) {
    r_.object(item, at, {"clock_domain", "period_ps"});
    out_.clocks.push_back(
        {name(item, "clock_domain", at),
         whole(r_.field(item, "period_ps", at + ".period_ps"), at + ".period_ps")});
  }
  void cut(const YAML::Node &item, const std::string &at) {
    r_.object(item, at, {"name", "graph", "nodes"});
    TrafficCut c;
    c.name = name(item, "name", at);
    c.graph = choice(item, "graph", at, {"request", "response"}) == "request" ? LinkGraph::Request
                                                                              : LinkGraph::Response;
    each(r_.field(item, "nodes", at + ".nodes"), at + ".nodes",
         [&](const YAML::Node &node, const std::string &path) {
           c.nodes.push_back(scalar(node, path, "a switch name"));
         });
    out_.cuts.push_back(std::move(c));
  }
  void cache(const YAML::Node &item, const std::string &at) {
    r_.object(item, at,
              {"name", "front", "back", "read_hit", "fill_bytes", "write", "miss_occupancy_ns"});
    TrafficCache c;
    c.name = name(item, "name", at);
    c.front = name(item, "front", at);
    c.back = name(item, "back", at);
    c.read_hit = number(r_.field(item, "read_hit", at + ".read_hit"), at + ".read_hit");
    if (!item["fill_bytes"])
      r_.fail("NCL_TRAFFIC_CACHE", at + ".fill_bytes",
              "A cache stage needs fill_bytes. A hit ratio alone gives no back bytes", item.Mark());
    c.fill_bytes = whole(r_.field(item, "fill_bytes", at + ".fill_bytes"), at + ".fill_bytes");
    if (item["write"])
      c.write_through = choice(item, "write", at, {"through"}) == "through";
    if (item["miss_occupancy_ns"])
      c.miss_occupancy_ns = number(r_.field(item, "miss_occupancy_ns", at + ".miss_occupancy_ns"),
                                   at + ".miss_occupancy_ns");
    out_.caches.push_back(std::move(c));
  }

public:
  Reader r_;

private:
  TrafficMatrix out_;
};
} // namespace

Result<ParsedTraffic> parse_traffic(std::string_view text, std::string_view source_label) {
  TrafficReader reader(text, source_label);
  try {
    auto &r = reader.r_;
    if (text.size() > max_input_bytes)
      r.fail("NCL_RESOURCE_LIMIT", "",
             "YAML input exceeds " + std::to_string(max_input_mib) + " MiB");
    std::istringstream stream{std::string(text)};
    YAML::Parser parser(stream);
    Guard guard(r);
    if (!parser.HandleNextDocument(guard))
      r.fail("NCL_SCHEMA_TYPE", "", "Expected a YAML document");
    while (parser.HandleNextDocument(guard)) {
    }
    const auto root = YAML::Load(std::string(text));
    if (!root.IsMap())
      r.fail("NCL_SCHEMA_TYPE", "", "Expected an object", root.Mark());
    return Result<ParsedTraffic>::success(reader.run(root));
  } catch (const ParseFailure &error) {
    return Result<ParsedTraffic>::failure(error.diagnostic);
  } catch (const YAML::Exception &error) {
    Diagnostic d{"NCL_SCHEMA_SYNTAX", "", error.msg, {}, {}};
    if (!error.mark.is_null())
      d.location =
          SourceLocation{std::string(source_label), static_cast<unsigned>(error.mark.line + 1),
                         static_cast<unsigned>(error.mark.column + 1)};
    return Result<ParsedTraffic>::failure(std::move(d));
  }
}
} // namespace nocloom::config
