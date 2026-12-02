#pragma once

#include "nocloom/generation.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// Traffic matrices and the static link load report. The report states
// demand and capacity limits. It states no queueing delay, stability, fairness or sustained
// throughput.
namespace nocloom {
using RationalWord = __uint128_t;
// An exact fraction that is not negative. The functions of this header return it in lowest terms.
struct Rational {
  RationalWord numerator = 0, denominator = 1;
  bool operator==(const Rational &) const = default;
};
// "3/4", or "12" for a whole number.
std::string fraction_text(const Rational &value);
// The value with 9 significant digits, half rounded up, without an exponent: "0.75", "1200000".
std::string decimal_text(const Rational &value);

enum class TrafficDirection { Read, Write };
enum class TrafficAddressSpace { Physical, Virtual };
enum class TrafficRateUnit { Transactions, Bytes };
enum class TrafficBurst { Incr, Wrap, Fixed };
// Each start meets the flow alignment and the initiator's transaction rules. The entire burst
// fits in [base, base + size), and the legal starts share the range's weight equally.
struct TrafficRange {
  std::uint64_t base = 0, size = 0, weight = 1;
  bool operator==(const TrafficRange &) const = default;
};
struct TrafficIds {
  std::uint64_t first = 0, last = 0;
  bool operator==(const TrafficIds &) const = default;
};
// Transactions of one initiator, direction and size. Only full AXI initiators that send INCR
// bursts of full-width beats are supported. link_loads rejects any other shape.
struct TrafficFlow {
  std::string name, initiator;
  TrafficDirection direction = TrafficDirection::Read;
  // Per second: transactions, or bytes (transactions times `bytes`).
  Rational rate;
  TrafficRateUnit rate_unit = TrafficRateUnit::Transactions;
  // Bytes of one transaction and the alignment of its start address, both in bytes.
  std::uint64_t bytes = 0, alignment = 0;
  std::vector<TrafficRange> addresses;
  // The AXI IDs used, uniform. Absent: every ID of the initiator.
  std::optional<TrafficIds> ids = std::nullopt;
  // The route class index that carries the whole flow. Absent: the classes of the IDs.
  std::optional<unsigned> route_class = std::nullopt;
  TrafficBurst burst = TrafficBurst::Incr;
  // Bytes of one beat. Absent: the initiator data width.
  std::optional<std::uint64_t> beat_bytes = std::nullopt;
  bool exclusive = false;
  // Absent: virtual for AXI5 untranslated v1/v2, physical for other initiators.
  std::optional<TrafficAddressSpace> address_space = std::nullopt;
  bool operator==(const TrafficFlow &) const = default;
};
enum class TrafficResponses { Gaps, Contiguous };
// Timing assumptions for a target. occupancy_ns is the time from the admission of a packet to
// its final response leaving the target adapter. Contiguous: every read packet answers with
// consecutive full words of one response code.
struct TrafficTarget {
  std::string name;
  std::optional<Rational> occupancy_ns = std::nullopt;
  TrafficResponses responses = TrafficResponses::Gaps;
  bool operator==(const TrafficTarget &) const = default;
};
struct TrafficClock {
  std::string clock_domain;
  std::uint64_t period_ps = 0;
  bool operator==(const TrafficClock &) const = default;
};
// A set of switches of one graph. The report compares the traffic that must leave the set with
// the links that leave it.
struct TrafficCut {
  std::string name;
  LinkGraph graph = LinkGraph::Request;
  std::vector<std::string> nodes;
  bool operator==(const TrafficCut &) const = default;
};
// A cache component between a front target and a back initiator of one external component.
// fill_bytes is required: a hit ratio alone gives no back bytes.
struct TrafficCache {
  std::string name, front, back;
  Rational read_hit;
  std::optional<std::uint64_t> fill_bytes = std::nullopt;
  // The back writes equal the front writes in bytes.
  bool write_through = false;
  std::optional<Rational> miss_occupancy_ns = std::nullopt;
  bool operator==(const TrafficCache &) const = default;
};
struct TrafficMatrix {
  unsigned traffic_version = 1;
  std::vector<TrafficFlow> flows;
  std::vector<TrafficTarget> targets;
  std::vector<TrafficClock> clocks;
  std::vector<TrafficCut> cuts;
  std::vector<TrafficCache> caches;
  bool operator==(const TrafficMatrix &) const = default;
};

enum class LoadStatus { Exact, Bounded, Unknown };
// One number of the report. Exact: low equals high. Bounded: low and high are bounds, and an
// absent one is not known. Unknown: neither is known. reason says why a value is not exact.
struct LoadValue {
  LoadStatus status = LoadStatus::Unknown;
  std::optional<Rational> low = std::nullopt, high = std::nullopt;
  std::string reason = {};
  bool operator==(const LoadValue &) const = default;
};
struct LoadContributor {
  std::string name;
  LoadValue transfers;
  bool operator==(const LoadContributor &) const = default;
};
// One position of a link. All rates are per second. A transfer is one fragment handshake.
struct PositionLoad {
  std::string side;
  unsigned index = 0, word_bytes = 0;
  std::string clock_domain;
  bool half_rate = false;
  // transfers is the sum of read_transfers and write_transfers: requests on a request link,
  // responses on a response link.
  LoadValue transfers, read_transfers, write_transfers, useful_bytes, wasted_bytes;
  LoadValue capacity, byte_capacity, load;
  // In descending demand, then by flow name.
  std::vector<LoadContributor> contributors;
  bool operator==(const PositionLoad &) const = default;
};
struct CrossingLoad {
  std::string kind;
  unsigned depth = 0;
  LoadValue capacity, load;
  bool operator==(const CrossingLoad &) const = default;
};
// A hardware link: a switch link or the attachment of an endpoint. load joins the bounds of
// its positions and its clock crossing. peak and peak_load describe one ranked position.
struct LinkLoad {
  std::string link, graph, carries, kind, from, from_kind, to, to_kind;
  std::vector<PositionLoad> positions;
  std::optional<CrossingLoad> crossing = std::nullopt;
  LoadValue load;
  std::string peak;
  LoadValue peak_load;
  bool operator==(const LinkLoad &) const = default;
};
// The output of a switch that drives `link`, with the demand of each input that feeds it.
struct OutputLoad {
  std::string graph, node, link;
  bool shared = false;
  LoadValue transfers;
  std::vector<LoadContributor> inputs;
  bool operator==(const OutputLoad &) const = default;
};
// demand counts the transfers of the packets that enter the graph inside the set and leave it
// outside, at the widest word of the links that leave the set. No route can need fewer. capacity
// is the sum over those links. routed is the demand that the routes put on those links. When some
// of the links carry only reads or only writes, a cut has a row for reads and a row for writes,
// each with the links that carry them (carries).
struct CutLoad {
  std::string name, graph, carries;
  std::vector<std::string> nodes, links;
  unsigned word_bytes = 0;
  LoadValue demand, useful_bytes, capacity, load, routed;
  bool operator==(const CutLoad &) const = default;
};
// Entries in use by Little's law: a rate times a time.
struct OccupancyLoad {
  std::string name;
  // Per second: source bursts, target packets or cache fills.
  LoadValue rate, bytes, entries;
  // The entries the endpoint has, and the byte rate at which the needed entries reach them.
  unsigned limit = 0;
  LoadValue byte_limit;
  // Response words that wait in a target adapter. Unknown: a matrix states no initiator stall.
  LoadValue response_storage;
  bool operator==(const OccupancyLoad &) const = default;
};
struct CacheLoad {
  std::string name, front, back;
  LoadValue front_reads, fills, read_bytes, write_bytes, entries;
  // Whether the matrix lists flows of this back initiator. CacheBackLoad gives the total demand.
  bool listed = false;
  bool operator==(const CacheLoad &) const = default;
};
struct CacheBackLoad {
  std::string initiator;
  LoadValue read_bytes, write_bytes;
  bool listed = false;
  bool operator==(const CacheBackLoad &) const = default;
};
struct FlowLoad {
  std::string name, initiator, direction;
  LoadValue transactions, bytes, packets;
  bool operator==(const FlowLoad &) const = default;
};
struct LoadReport {
  std::string module;
  std::vector<FlowLoad> flows;
  std::vector<LinkLoad> links;
  std::vector<OutputLoad> outputs;
  std::vector<CutLoad> cuts;
  std::vector<OccupancyLoad> initiators, targets;
  std::vector<CacheLoad> caches;
  std::vector<CacheBackLoad> cache_backs;
  // The network-wide maximum, followed by the ranked link and its ranked position.
  LoadValue peak_load;
  std::string peak_link, peak_position;
  LoadValue peak_link_load, peak_position_load;
  bool operator==(const LoadReport &) const = default;
};
// The loads that the matrix puts on the plan. It changes no artifact and reads no file. Source
// locations affect diagnostics only.
Result<LoadReport> link_loads(const Plan &plan, const TrafficMatrix &traffic,
                              const SourceMap *sources = nullptr);
// The text of <top>.link_loads.json and <top>.link_loads.csv. Each list of contributors holds at
// most contributor_limit entries, or every entry with 0.
std::string link_loads_json(const LoadReport &report, unsigned contributor_limit = 8);
std::string link_loads_csv(const LoadReport &report);
} // namespace nocloom
