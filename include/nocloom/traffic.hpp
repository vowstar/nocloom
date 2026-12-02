#pragma once

#include "nocloom/definition.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// Traffic matrices: the flows that initiators send, with assumptions for targets and clocks.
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
enum class TrafficRateUnit { Transactions, Bytes };
enum class TrafficBurst { Incr, Wrap, Fixed };
// Weighted start addresses: every multiple of the flow alignment in [base, base + size) whose
// burst stays in the range and in its 4 KiB page, each with the same share of the weight.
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

} // namespace nocloom
