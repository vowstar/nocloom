// The JSON and CSV text of the link load report.
#include "backends/output_license.hpp"
#include "rational.hpp"
#include <nlohmann/json.hpp>
#include <nocloom/traffic.hpp>

namespace nocloom {
namespace {
using Json = nlohmann::json;
const char *status_name(LoadStatus status) {
  return status == LoadStatus::Exact     ? "exact"
         : status == LoadStatus::Bounded ? "bounded"
                                         : "unknown";
}
Json bound_json(const std::optional<Rational> &value, bool decimal) {
  if (!value)
    return nullptr;
  return decimal ? decimal_text(*value) : fraction_text(*value);
}
// An exact value has value and decimal. A bounded one has low and high with their decimals, null
// where a bound is not known. An unknown one has a null value. reason says why it is not exact.
Json value_json(const LoadValue &v) {
  Json out{{"status", status_name(v.status)}};
  if (v.status == LoadStatus::Exact) {
    out["value"] = bound_json(v.low, false);
    out["decimal"] = bound_json(v.low, true);
    return out;
  }
  out["reason"] = v.reason;
  if (v.status == LoadStatus::Unknown) {
    out["value"] = nullptr;
    return out;
  }
  out["low"] = bound_json(v.low, false);
  out["low_decimal"] = bound_json(v.low, true);
  out["high"] = bound_json(v.high, false);
  out["high_decimal"] = bound_json(v.high, true);
  return out;
}
void contributors_json(Json &row, const char *key, const std::vector<LoadContributor> &list,
                       unsigned limit) {
  row[key] = Json::array();
  for (std::size_t i = 0; i < list.size() && (limit == 0 || i < limit); ++i)
    row[key].push_back({{"name", list[i].name}, {"transfers", value_json(list[i].transfers)}});
  row[std::string(key) + "_total"] = list.size();
}
Json occupancy_json(const OccupancyLoad &o, const char *rate) {
  return {{"name", o.name},
          {rate, value_json(o.rate)},
          {"bytes", value_json(o.bytes)},
          {"entries", value_json(o.entries)},
          {"limit", o.limit},
          {"byte_limit", value_json(o.byte_limit)}};
}
// The lower and the upper bound of a value as two CSV cells, empty where not known.
std::string cells(const LoadValue &v) {
  return (v.low ? decimal_text(*v.low) : std::string{}) + "," +
         (v.high ? decimal_text(*v.high) : std::string{});
}
} // namespace

std::string link_loads_json(const LoadReport &report, unsigned contributor_limit) {
  Json out{
      {"format", "nocloom.link_loads"},
      {"format_version", 1},
      {"module", report.module},
      {"scope", "Demand and capacity limits per second. No queueing delay, stability, "
                "fairness or sustained throughput is stated."},
      {"flows", Json::array()},
      {"links", Json::array()},
      {"outputs", Json::array()},
      {"cuts", Json::array()},
      {"initiators", Json::array()},
      {"targets", Json::array()},
      {"caches", Json::array()},
      {"cache_backs", Json::array()},
      {"peak",
       {{"load", value_json(report.peak_load)},
        {"link", report.peak_link.empty() ? Json(nullptr) : Json(report.peak_link)},
        {"link_load", report.peak_link.empty() ? Json(nullptr) : value_json(report.peak_link_load)},
        {"position", report.peak_position.empty() ? Json(nullptr) : Json(report.peak_position)},
        {"position_load",
         report.peak_position.empty() ? Json(nullptr) : value_json(report.peak_position_load)}}}};
  for (const auto &f : report.flows)
    out["flows"].push_back({{"name", f.name},
                            {"initiator", f.initiator},
                            {"direction", f.direction},
                            {"transactions", value_json(f.transactions)},
                            {"bytes", value_json(f.bytes)},
                            {"packets", value_json(f.packets)}});
  for (const auto &l : report.links) {
    Json row{{"link", l.link},
             {"graph", l.graph},
             {"carries", l.carries},
             {"kind", l.kind},
             {"from", l.from},
             {"from_kind", l.from_kind},
             {"to", l.to},
             {"to_kind", l.to_kind},
             {"positions", Json::array()},
             {"load", value_json(l.load)}};
    row["peak"] = l.peak.empty() ? Json(nullptr) : Json(l.peak);
    row["peak_load"] = l.peak.empty() ? Json(nullptr) : value_json(l.peak_load);
    for (const auto &p : l.positions) {
      Json position{{"side", p.side},
                    {"index", p.index},
                    {"word_bytes", p.word_bytes},
                    {"clock_domain", p.clock_domain},
                    {"half_rate", p.half_rate},
                    {"transfers", value_json(p.transfers)},
                    {"read_transfers", value_json(p.read_transfers)},
                    {"write_transfers", value_json(p.write_transfers)},
                    {"useful_bytes", value_json(p.useful_bytes)},
                    {"wasted_bytes", value_json(p.wasted_bytes)},
                    {"capacity", value_json(p.capacity)},
                    {"byte_capacity", value_json(p.byte_capacity)},
                    {"load", value_json(p.load)}};
      contributors_json(position, "contributors", p.contributors, contributor_limit);
      row["positions"].push_back(std::move(position));
    }
    if (l.crossing)
      row["crossing"] = {{"kind", l.crossing->kind},
                         {"depth", l.crossing->depth},
                         {"capacity", value_json(l.crossing->capacity)},
                         {"load", value_json(l.crossing->load)}};
    out["links"].push_back(std::move(row));
  }
  for (const auto &o : report.outputs) {
    Json row{{"graph", o.graph},
             {"node", o.node},
             {"link", o.link},
             {"shared", o.shared},
             {"transfers", value_json(o.transfers)}};
    contributors_json(row, "inputs", o.inputs, contributor_limit);
    out["outputs"].push_back(std::move(row));
  }
  for (const auto &c : report.cuts)
    out["cuts"].push_back({{"name", c.name},
                           {"graph", c.graph},
                           {"carries", c.carries},
                           {"nodes", c.nodes},
                           {"links", c.links},
                           {"word_bytes", c.word_bytes},
                           {"demand", value_json(c.demand)},
                           {"useful_bytes", value_json(c.useful_bytes)},
                           {"capacity", value_json(c.capacity)},
                           {"load", value_json(c.load)},
                           {"routed", value_json(c.routed)}});
  for (const auto &o : report.initiators)
    out["initiators"].push_back(occupancy_json(o, "bursts"));
  for (const auto &o : report.targets) {
    out["targets"].push_back(occupancy_json(o, "packets"));
    out["targets"].back()["response_storage"] = value_json(o.response_storage);
  }
  for (const auto &c : report.caches)
    out["caches"].push_back({{"name", c.name},
                             {"front", c.front},
                             {"back", c.back},
                             {"front_reads", value_json(c.front_reads)},
                             {"fills", value_json(c.fills)},
                             {"read_bytes", value_json(c.read_bytes)},
                             {"write_bytes", value_json(c.write_bytes)},
                             {"entries", value_json(c.entries)},
                             {"listed", c.listed}});
  for (const auto &b : report.cache_backs)
    out["cache_backs"].push_back({{"initiator", b.initiator},
                                  {"read_bytes", value_json(b.read_bytes)},
                                  {"write_bytes", value_json(b.write_bytes)},
                                  {"listed", b.listed}});
  return detail::output_license_json(out.dump(2) + "\n");
}

std::string link_loads_csv(const LoadReport &report) {
  std::string out = detail::output_license_comment("#") +
                    "link,graph,carries,kind,side,index,word_bytes,clock_domain,half_rate,"
                    "transfers_low,transfers_high,read_transfers_low,read_transfers_high,"
                    "write_transfers_low,write_transfers_high,useful_bytes,wasted_bytes_low,"
                    "wasted_bytes_high,capacity,byte_capacity,load_low,load_high,status\n";
  const auto decimal = [](const LoadValue &v) {
    return v.status == LoadStatus::Exact ? decimal_text(*v.low) : std::string{};
  };
  // One row of a position. A crossing row repeats the transfers of the last sender position, with
  // the capacity and the load of the crossing and no clock domain.
  const auto row = [&](const LinkLoad &l, const PositionLoad &p, const char *side,
                       const std::string &domain, const LoadValue &capacity,
                       const LoadValue &byte_capacity, const LoadValue &load) {
    out += l.link + "," + l.graph + "," + l.carries + "," + l.kind + "," + side + "," +
           std::to_string(p.index) + "," + std::to_string(p.word_bytes) + "," + domain + "," +
           (p.half_rate ? "true" : "false") + "," + cells(p.transfers) + "," +
           cells(p.read_transfers) + "," + cells(p.write_transfers) + "," +
           decimal(p.useful_bytes) + "," + cells(p.wasted_bytes) + "," + decimal(capacity) + "," +
           decimal(byte_capacity) + "," + cells(load) + "," + status_name(load.status) + "\n";
  };
  for (const auto &l : report.links)
    for (std::size_t i = 0; i < l.positions.size(); ++i) {
      const auto &p = l.positions[i];
      row(l, p, p.side.c_str(), p.clock_domain, p.capacity, p.byte_capacity, p.load);
      const bool last_sender = p.side == "sender" &&
                               (i + 1 == l.positions.size() || l.positions[i + 1].side != "sender");
      if (!last_sender || !l.crossing)
        continue;
      auto crossing = p;
      crossing.index = 0;
      crossing.half_rate = false;
      const auto &c = *l.crossing;
      auto bytes = c.capacity;
      if (bytes.status == LoadStatus::Exact)
        bytes.low = bytes.high = detail::operator*(*bytes.low, Rational{p.word_bytes, 1});
      row(l, crossing, "crossing", "", c.capacity, bytes, c.load);
    }
  return out;
}
} // namespace nocloom
