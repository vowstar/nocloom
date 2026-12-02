#pragma once
#include "network_plan.hpp"
#include "rational.hpp"
#include <map>
#include <optional>
#include <string>
#include <vector>

// The traffic model behind the link load report: every flow of the matrix
// expanded into packets on its routes.
namespace nocloom::detail {
// A demand per second that lies between two values.
struct Demand {
  Rational low, high;
  Demand &operator+=(const Demand &other) {
    low += other.low;
    high += other.high;
    return *this;
  }
};
// The packets of one flow that take one pair of routes: one target flow and one route class.
struct LoadVariant {
  unsigned flow = 0, source = 0, target = 0, target_flow = 0, route_class = 0;
  bool read = false;
  // Packets per second by start offset in a 128-byte word and by packet bytes.
  std::map<std::pair<unsigned, std::uint64_t>, Rational> packets;
  // Transactions per second whose first packet takes these routes.
  Rational starts;
  // The links of the request route and of the response route, as indices of NetworkPlan::links.
  std::vector<unsigned> request, response;
  // The beat of the initiator and the word of the target, in bytes.
  unsigned source_word = 0, target_word = 0;
  bool contiguous = false;
  // Whether the whole write beats of a packet join into wider words. Without it each beat of an
  // initiator narrower than the target travels alone (the merge gate of the request adapters).
  bool writes_join = true;
};
struct LoadModel {
  const NetworkPlan &plan;
  const Definition &definition;
  const TrafficMatrix &traffic;
  std::vector<LoadVariant> variants;
  // Transactions per second by the variants that their packets take, as indices of variants. A
  // burst that crosses into another window takes more than one.
  std::map<std::vector<unsigned>, Rational> bursts;
  // The period of each clock domain in ps, absent when it is not known.
  std::map<std::string, std::optional<Rational>> periods;
  // The diagnostics field that the work in progress belongs to.
  std::string field;
  std::vector<Diagnostic> problems;
};
// Transfers per second of a variant at a position of `word` bytes of its request or response
// route, with its useful bytes per second.
struct WordDemand {
  Demand transfers;
  Rational useful;
};
WordDemand word_demand(const LoadVariant &variant, bool response, unsigned word);
// What a link carries: "reads", "writes" or "both".
const char *link_carries(const LinkPlan &link);
// The value forms of the report.
LoadValue exact_value(const Rational &value);
LoadValue demand_value(const Demand &demand, const char *reason);
LoadValue range_value(std::optional<Rational> low, std::optional<Rational> high,
                      std::string reason);
LoadValue unknown_value(std::string reason);
LoadValue ratio_value(const LoadValue &demand, const LoadValue &capacity);
// Capacity limits of the slowest place on a link, including its clock crossing.
LoadValue link_capacity(const LoadModel &model, const LinkPlan &link);
// The declared cuts, the occupancy of initiators and targets, and the cache stages.
void resource_loads(LoadModel &model, LoadReport &report);
} // namespace nocloom::detail
