// The address table: each initiator's routing windows, read back from the interface map.
#include "backends/address_table.hpp"
#include "backends/output_license.hpp"
#include "core/diagnostic.hpp"
#include "core/network_plan_profiles.hpp"
#include "nocloom/generation.hpp"
#include <algorithm>
#include <bit>
#include <charconv>
#include <cstdint>
#include <iterator>
#include <map>
#include <nlohmann/json.hpp>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace nocloom {
namespace {
using Json = nlohmann::json;

struct Mapping {
  std::string target;
  std::uint64_t base = 0, end = 0, local = 0;
  // The mode condition as written in the map ({flag: value}), empty for every mode.
  Json when = Json::object();
  // The target flow (docs/network.md#endpoint-flows), 0 for a target of one.
  unsigned flow = 0;
};
struct StripeMemberRow {
  std::string target;
  unsigned flow = 0;
  std::uint64_t local = 0;
  unsigned index = 0;
};
struct StripeRegion {
  std::string name;
  std::uint64_t base = 0, end = 0, stripe_bytes = 0;
  std::optional<std::uint64_t> line_bytes = std::nullopt;
  std::vector<StripeMemberRow> members;
};
struct Window {
  std::uint64_t base = 0, end = 0;
  const Mapping *mapping = nullptr;
};

std::uint64_t number(const Json &value) {
  const auto text = value.get<std::string>();
  std::uint64_t out = 0;
  const auto [at, ec] = std::from_chars(text.data(), text.data() + text.size(), out);
  if (ec != std::errc{} || at != text.data() + text.size())
    throw std::invalid_argument("map address " + text);
  return out;
}
std::string hex(std::uint64_t value, unsigned digits) {
  std::string out(16, '0');
  auto [at, ec] = std::to_chars(out.data(), out.data() + out.size(), value, 16);
  out.resize(static_cast<std::size_t>(at - out.data()));
  if (out.size() < digits)
    out.insert(0, digits - out.size(), '0');
  return "0x" + out;
}
// The aligned power-of-two blocks of [base, end).
std::vector<std::pair<std::uint64_t, std::uint64_t>> blocks(std::uint64_t base, std::uint64_t end) {
  std::vector<std::pair<std::uint64_t, std::uint64_t>> out;
  for (std::uint64_t size = 0; base < end; base += size) {
    size = std::bit_floor(end - base);
    if (base)
      size = std::min(size, base & (~base + 1));
    out.emplace_back(base, size);
  }
  return out;
}
// The condition of a window as table text: each flag, "!" before one that must be false, joined
// by "&"; empty without one.
std::string condition(const Json &when) {
  std::string out;
  for (const auto &[flag, value] : when.items())
    out += (out.empty() ? "" : "&") + std::string(value.get<bool>() ? "" : "!") + flag;
  return out;
}
// The targets a source reaches, each with the [route class, target flow] pairs it connects when
// the map lists them (flow_pairs), else every pair.
using Reached = std::map<std::string, std::optional<std::set<std::pair<unsigned, unsigned>>>>;
// Routing windows (docs/address-map.md#target-mappings): every mapping as its aligned blocks, each
// block less the smaller blocks it holds (when some initiator reaches both targets), contiguous
// pieces of one mapping merged, in base order. Mappings of different mode conditions never overlap
// where both decode (docs/address-map.md#address-selectors): each condition is laid out alone, and
// its windows follow the others of equal base.
std::vector<Window> routing_windows(const std::vector<Mapping> &mappings,
                                    const std::map<std::string, Reached> &all_reached) {
  struct Block {
    std::uint64_t base, size;
    const Mapping *mapping;
  };
  const auto shared = [&](const std::string &a, const std::string &b) {
    return a == b || std::ranges::any_of(all_reached, [&](const auto &entry) {
             return entry.second.contains(a) && entry.second.contains(b);
           });
  };
  std::vector<Block> all;
  for (const auto &m : mappings)
    for (const auto &[base, size] : blocks(m.base, m.end))
      all.push_back({base, size, &m});
  std::ranges::sort(all, {}, [](const Block &b) { return std::pair{b.size, b.base}; });
  std::vector<Window> pieces;
  for (std::size_t i = 0; i < all.size(); ++i) {
    const auto &w = all[i];
    std::vector<std::pair<std::uint64_t, std::uint64_t>> held;
    for (const auto &h : std::span(all).first(i))
      if (h.mapping->when == w.mapping->when && h.base >= w.base &&
          h.base + h.size <= w.base + w.size &&
          ((h.base == w.base && h.size == w.size) || shared(w.mapping->target, h.mapping->target)))
        held.emplace_back(h.base, h.base + h.size);
    std::ranges::sort(held);
    auto next = w.base;
    for (const auto &[base, end] : held) {
      if (base > next)
        pieces.push_back({next, base, w.mapping});
      next = std::max(next, end);
    }
    if (next < w.base + w.size)
      pieces.push_back({next, w.base + w.size, w.mapping});
  }
  std::ranges::stable_sort(
      pieces, {}, [](const Window &w) { return std::pair{w.base, condition(w.mapping->when)}; });
  std::vector<Window> out;
  for (const auto &p : pieces)
    if (!out.empty() && out.back().mapping == p.mapping && out.back().end == p.base)
      out.back().end = p.end;
    else
      out.push_back(p);
  return out;
}
// The value of a name-keyed map record, or the fallback.
template <typename T> T lookup(const Json &object, const std::string &key, T fallback) {
  if (object.is_object() && object.contains(key))
    return object.at(key).get<T>();
  return fallback;
}

struct Table {
  Json json;
  std::string csv;
};
// The route classes of a source that reach a mapping (all of a source of one class: {0}).
std::vector<unsigned> reaching_target(const Reached &reached, const std::string &target,
                                      unsigned flow) {
  const auto at = reached.find(target);
  if (at == reached.end())
    return {};
  if (!at->second)
    return {0};
  std::vector<unsigned> out;
  for (const auto &[f, g] : *at->second)
    if (g == flow)
      out.push_back(f);
  return out;
}
std::vector<unsigned> reaching(const Reached &reached, const Mapping &m) {
  return reaching_target(reached, m.target, m.flow);
}
std::string default_target(const Json &d, const std::string &source,
                           const std::vector<Mapping> &mappings, const std::vector<Window> &windows,
                           const std::vector<StripeRegion> &stripes, const Reached &reached,
                           unsigned address_bits) {
  if (const auto named = lookup<std::string>(d.value("default_targets", Json{}), source, "");
      !named.empty())
    return named;
  if (const auto local = d.find("local_decode_misses");
      local != d.end() && std::find(local->begin(), local->end(), source) != local->end())
    return "";
  std::map<std::string, unsigned> target_indices;
  for (const auto &m : mappings)
    target_indices.emplace(m.target, 0);
  for (const auto &s : stripes)
    for (const auto &m : s.members)
      target_indices.emplace(m.target, 0);
  unsigned index = 0;
  for (auto &[name, value] : target_indices)
    value = index++;
  std::vector<std::vector<AddressWindow>> live_by_mapping(mappings.size());
  for (const auto &w : windows)
    live_by_mapping[static_cast<std::size_t>(w.mapping - mappings.data())].push_back(
        {w.base, w.end - w.base});
  std::vector<detail::LiveBlock> candidates;
  for (unsigned m = 0; m < mappings.size(); ++m)
    if (!live_by_mapping[m].empty() && !reaching(reached, mappings[m]).empty())
      detail::append_live_blocks(candidates, {mappings[m].base, mappings[m].end - mappings[m].base},
                                 live_by_mapping[m], 0, target_indices.at(mappings[m].target), m);
  std::vector<detail::DecodeEntry> stripe_candidates;
  std::vector<std::string> stripe_targets;
  for (const auto &s : stripes)
    for (const auto &m : s.members)
      if (!reaching_target(reached, m.target, m.flow).empty()) {
        stripe_candidates.push_back({detail::stripe_first_window(s.base, s.stripe_bytes, m.index),
                                     target_indices.at(m.target),
                                     static_cast<unsigned>(stripe_targets.size())});
        stripe_targets.push_back(m.target);
      }
  const auto chosen = detail::select_auto_default(candidates, stripe_candidates, address_bits);
  if (!chosen)
    return "";
  return chosen->stripe ? stripe_targets[chosen->entry] : mappings[chosen->entry].target;
}
Table build(const Json &map, bool csv) {
  const auto &d = map.at("definition");
  const auto width = d.at("address_width").get<unsigned>();
  const auto digits = (width + 3) / 4;
  std::vector<Mapping> mappings;
  for (const auto &row : d.at("targets")) {
    if (row.contains("stripe"))
      continue;
    mappings.push_back(Mapping{row.at("name").get<std::string>(), number(row.at("begin")),
                               number(row.at("end")),
                               row.contains("local") ? number(row.at("local")) : 0,
                               row.value("when", Json::object()), row.value("flow", 0U)});
  }
  std::vector<StripeRegion> stripes;
  if (const auto it = d.find("stripes"); it != d.end()) {
    for (const auto &row : *it) {
      StripeRegion s{row.at("name").get<std::string>(),
                     number(row.at("begin")),
                     number(row.at("end")),
                     row.at("stripe_bytes").get<std::uint64_t>(),
                     std::nullopt,
                     {}};
      if (row.contains("line_bytes"))
        s.line_bytes = row.at("line_bytes").get<std::uint64_t>();
      std::ranges::transform(row.at("members"), std::back_inserter(s.members), [](const Json &m) {
        return StripeMemberRow{m.at("target").get<std::string>(), m.value("flow", 0U),
                               number(m.at("local")), m.at("index").get<unsigned>()};
      });
      stripes.push_back(std::move(s));
    }
  }
  const bool has_stripes = !stripes.empty();
  // A network with conditional mappings lists each window's condition in a column of its own.
  const bool modes =
      std::ranges::any_of(mappings, [](const Mapping &m) { return !m.when.empty(); });
  // A network with target flows lists each window's flow in a column of its own.
  const bool flows =
      std::ranges::any_of(mappings, [](const Mapping &m) { return m.flow > 0; }) ||
      std::ranges::any_of(stripes, [](const StripeRegion &s) {
        return std::ranges::any_of(s.members, [](const StripeMemberRow &m) { return m.flow > 0; });
      });
  std::map<std::string, Reached> reached;
  // A network whose matrix leaves out flow pairs lists the route classes reaching each window.
  bool restricted = false;
  for (const auto &pair : d.at("connectivity")) {
    const auto source = pair.at("source").get<std::string>(),
               target = pair.at("target").get<std::string>();
    reached[source][target];
    if (pair.contains("flow_pairs")) {
      restricted = true;
      auto &to = reached[source][target];
      to.emplace();
      for (const auto &fg : pair.at("flow_pairs"))
        to->emplace(fg.at(0).get<unsigned>(), fg.at(1).get<unsigned>());
    }
  }
  const auto windows = routing_windows(mappings, reached);
  const auto transactions = d.value("endpoint_transactions", Json::object());
  std::set<std::string> read_only_targets, write_only_targets;
  for (const auto &name : transactions.value("read_only_targets", Json::array()))
    read_only_targets.insert(name.get<std::string>());
  for (const auto &name : transactions.value("write_only_targets", Json::array()))
    write_only_targets.insert(name.get<std::string>());
  const auto exclusive = d.value("exclusive_targets", Json::object());
  const auto protocols = d.value("endpoint_protocols", Json::object());
  const auto address_widths = d.value("endpoint_address_widths", Json::object());
  // AHB5 initiators with HEXCL (definition.ahb5_properties).
  const auto ahb5 = d.value("ahb5_properties", Json::object()).value("initiators", Json::object());
  Table out;
  out.json = {{"format_version", 1},
              {"generator", "NocLoom"},
              {"module", map.at("module")},
              {"address_width", width},
              {"initiators", Json::array()}};
  if (csv)
    out.csv = std::string("initiator,base,size,target,local_base,access,exclusive,default_target") +
              (modes ? ",when" : "") + (flows ? ",flow" : "") +
              (restricted ? ",source_paths" : "") +
              (has_stripes ? ",kind,stripe_bytes,members\n" : "\n");
  for (const auto &item : d.at("initiators")) {
    const auto source = item.get<std::string>();
    const auto &targets = reached[source];
    const auto source_access = lookup<std::string>(
        lookup(transactions.value("initiators", Json::object()), source, Json::object()), "access",
        "");
    static const std::map<std::string, Protocol> protocol_values = {
        {"axi4", Protocol::Axi4},          {"axi3", Protocol::Axi3},
        {"axi4_lite", Protocol::Axi4Lite}, {"wishbone", Protocol::Wishbone},
        {"apb5", Protocol::Apb5},          {"apb4", Protocol::Apb4},
        {"apb3", Protocol::Apb3},          {"ahb_lite", Protocol::AhbLite},
        {"ahb5", Protocol::Ahb5},          {"tl_ul", Protocol::TlUl},
        {"tl_uh", Protocol::TlUh},         {"axi5", Protocol::Axi5},
        {"ace5_lite", Protocol::Ace5Lite}};
    const auto protocol = protocol_values.at(
        lookup<std::string>(protocols.value("initiators", Json::object()), source, "axi4"));
    const bool exclusive_source = detail::full_axi(protocol) ||
                                  (protocol == Protocol::Ahb5 &&
                                   lookup(ahb5, source, Json::object()).value("exclusive", false));
    // A narrower source zero-extends its address: it reaches only the low part of the space.
    const auto bits =
        lookup<unsigned>(address_widths.value("initiators", Json::object()), source, width);
    const auto limit = bits >= 64 ? ~std::uint64_t{0} : std::uint64_t{1} << bits;
    const auto fallback = default_target(d, source, mappings, windows, stripes, targets, bits);
    Json entry = {{"name", source}, {"default_target", fallback}, {"windows", Json::array()}};
    const auto access_for = [&](const std::string &t) {
      const bool reads = source_access != "write_only" && !write_only_targets.contains(t);
      const bool writes = source_access != "read_only" && !read_only_targets.contains(t);
      return reads && writes ? "read_write" : reads ? "read_only" : writes ? "write_only" : "none";
    };
    const auto exclusive_for = [&](const std::string &t, const std::string &access) {
      return exclusive_source && access == "read_write"
                 ? lookup<Json>(exclusive, t, Json::object()).value("mode", "none")
                 : std::string("none");
    };
    const auto format_paths = [](const std::vector<unsigned> &from) {
      std::string listed;
      for (const auto f : from)
        listed += (listed.empty() ? "" : " ") + std::to_string(f);
      return listed;
    };
    struct EmittedRow {
      std::uint64_t base = 0;
      Json json;
      std::string csv_line;
    };
    std::vector<EmittedRow> rows;
    for (const auto &w : windows) {
      const auto &t = w.mapping->target;
      const auto from = reaching(targets, *w.mapping);
      if (from.empty() || w.base >= limit)
        continue;
      const auto end = std::min(w.end, limit);
      const auto local = w.mapping->local + (w.base - w.mapping->base);
      const auto access = access_for(t);
      const auto mode = exclusive_for(t, access);
      const bool miss = t == fallback;
      Json row{{"base", hex(w.base, digits)},
               {"size", hex(end - w.base, digits)},
               {"target", t},
               {"local_base", hex(local, digits)},
               {"access", access},
               {"exclusive", mode},
               {"default_target", miss}};
      if (!w.mapping->when.empty())
        row["when"] = w.mapping->when;
      if (flows)
        row["flow"] = w.mapping->flow;
      if (restricted)
        row["source_paths"] = from;
      std::string line;
      if (csv)
        line = source + "," + hex(w.base, digits) + "," + hex(end - w.base, digits) + "," + t +
               "," + hex(local, digits) + "," + access + "," + mode + "," +
               (miss ? "true" : "false") + (modes ? "," + condition(w.mapping->when) : "") +
               (flows ? "," + std::to_string(w.mapping->flow) : "") +
               (restricted ? "," + format_paths(from) : "") + (has_stripes ? ",mapping,,\n" : "\n");
      rows.push_back({w.base, std::move(row), std::move(line)});
    }
    for (const auto &s : stripes) {
      const auto from = reaching_target(targets, s.members.front().target, s.members.front().flow);
      if (from.empty() || s.base >= limit)
        continue;
      const auto end = std::min(s.end, limit);
      const auto &m0 = s.members.front().target;
      const auto access = access_for(m0);
      const auto mode = exclusive_for(m0, access);
      const bool miss = std::ranges::any_of(
          s.members, [&](const StripeMemberRow &m) { return m.target == fallback; });
      Json members_json = Json::array();
      std::string members_csv;
      for (const auto &m : s.members) {
        members_json.push_back({{"target", m.target},
                                {"flow", m.flow},
                                {"local_base", hex(m.local, digits)},
                                {"index", m.index}});
        if (csv) {
          if (!members_csv.empty())
            members_csv += " ";
          members_csv +=
              m.target + (m.flow ? ":" + std::to_string(m.flow) : "") + "@" + hex(m.local, digits);
        }
      }
      Json row{{"kind", "stripe"},
               {"name", s.name},
               {"base", hex(s.base, digits)},
               {"size", hex(end - s.base, digits)},
               {"stripe_bytes", s.stripe_bytes},
               {"members", std::move(members_json)},
               {"access", access},
               {"exclusive", mode},
               {"default_target", miss}};
      if (s.line_bytes)
        row["line_bytes"] = *s.line_bytes;
      if (restricted)
        row["source_paths"] = from;
      std::string line;
      if (csv)
        line = source + "," + hex(s.base, digits) + "," + hex(end - s.base, digits) + "," + s.name +
               ",," + access + "," + mode + "," + (miss ? "true" : "false") + (modes ? "," : "") +
               (flows ? "," : "") + (restricted ? "," + format_paths(from) : "") + ",stripe," +
               std::to_string(s.stripe_bytes) + "," + members_csv + "\n";
      rows.push_back({s.base, std::move(row), std::move(line)});
    }
    if (has_stripes)
      std::ranges::stable_sort(rows, {}, &EmittedRow::base);
    for (auto &r : rows) {
      entry["windows"].push_back(std::move(r.json));
      if (csv)
        out.csv += r.csv_line;
    }
    out.json["initiators"].push_back(std::move(entry));
  }
  return out;
}
Diagnostic input_error(const std::string &message) {
  return detail::error("NCL_ADDRESS_TABLE_INPUT", "artifacts", message);
}
void write_table(const Table &table, detail::OutputFiles &output) {
  const auto module = table.json.at("module").get<std::string>();
  output.add(module + ".address_table.json", "address_table",
             detail::output_license_json(table.json.dump(2)));
  output.add(module + ".address_table.csv", "address_table",
             detail::output_license_comment("#") + table.csv);
}
} // namespace

namespace detail {
Json address_table(const Json &map) { return build(map, false).json; }

Status process_address_table(const Json &map, OutputFiles *output) {
  try {
    const auto table = build(map, output != nullptr);
    if (output)
      write_table(table, *output);
    return Status::success({});
  } catch (const std::exception &e) {
    return Status::failure(
        input_error(std::string("The map cannot be read as a NocLoom map: ") + e.what()));
  }
}
} // namespace detail

Result<ArtifactSet> add_address_table(ArtifactSet artifacts) {
  const auto with = [&](std::string_view suffix) {
    std::vector<Artifact *> out;
    for (auto &a : artifacts)
      if (a.path.ends_with(suffix))
        out.push_back(&a);
    return out;
  };
  const auto maps = with(".map.json"), bundles = with(".bundle.json");
  if (maps.size() != 1 || bundles.size() != 1 || !with(".address_table.json").empty() ||
      !with(".address_table.csv").empty())
    return Result<ArtifactSet>::failure(input_error(
        "An address table needs one generated map and bundle and no address table yet"));
  try {
    const auto table = build(Json::parse(maps.front()->text), true);
    auto bundle = Json::parse(bundles.front()->text);
    const auto bundle_path = bundles.front()->path;
    detail::OutputFiles output{bundle, artifacts};
    write_table(table, output);
    std::ranges::find(artifacts, bundle_path, &Artifact::path)->text = bundle.dump(2) + "\n";
  } catch (const std::exception &e) {
    return Result<ArtifactSet>::failure(
        input_error(std::string("The map cannot be read as a NocLoom map: ") + e.what()));
  }
  std::ranges::sort(artifacts, {}, &Artifact::path);
  return Result<ArtifactSet>::success(std::move(artifacts));
}
} // namespace nocloom
