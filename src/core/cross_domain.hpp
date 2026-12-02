#pragma once
#include "clock_period.hpp"
#include "hardware.hpp"
#include <algorithm>

namespace nocloom::detail {
// Generation-time identities and dependencies; these are not a configuration ABI.
enum class CrossWaitKind { Capacity, Completion, ReservedWrite, Startup = 4, Environment };
// Registers in a domain reset synchronizer.
inline constexpr unsigned reset_release_stages = 2;
// A domain's clock and reset input ports; release_stages is reset_release_stages when the reset
// deasserts through the domain's own resynchronizer and 0 when it resets the flip-flops directly.
enum class DomainEdges { Direct, Divided, Enabled };

struct DomainPlan {
  std::string name;
  std::string clock_port = "clk_" + name, reset_port = "reset_n";
  unsigned release_stages = reset_release_stages;
  // The test port input of the domain's clock gates (empty: none) and whether it is gated.
  std::string test_port = {};
  bool gated = true;
  // A divided domain counts parent edges. A qualified domain uses the enable input.
  DomainEdges type = DomainEdges::Direct;
  unsigned ratio = 1;
  std::string enable_port = {};
  // The ungate port input of the domain's clock gates (empty: none).
  std::string ungate_port = {};
  // Explicit physical root, edge ancestry and nominal division from the root.
  std::string clock_root = {}, edge_parent = {};
  std::uint64_t edge_ratio = 1;
  std::optional<ClockPeriod> effective_period_ps = std::nullopt;
  bool period_declared = false;
  bool qualified = false;
  // The link parity error output of the domain (empty: none).
  std::string parity_error_port = {};
  bool operator==(const DomainPlan &) const = default;
};

// The root and every qualified ancestor with a period promise bound this domain's edge rate.
inline std::optional<ClockPeriod> clock_period_bound(const std::vector<DomainPlan> &domains,
                                                     const DomainPlan &domain,
                                                     const std::optional<ClockPeriod> &root_period,
                                                     auto parent_period) {
  auto bound = root_period ? std::optional{*root_period * domain.edge_ratio} : std::nullopt;
  for (auto edge = &domain; domain.qualified && !edge->edge_parent.empty();) {
    const auto parent = std::ranges::find(domains, edge->edge_parent, &DomainPlan::name);
    if (parent->qualified)
      if (const auto period = parent_period(*parent)) {
        const auto limit = *period * (domain.edge_ratio / parent->edge_ratio);
        bound = bound ? std::max(*bound, limit) : limit;
      }
    edge = &*parent;
  }
  return bound;
}

inline bool edge_ancestor(const std::vector<DomainPlan> &domains, const std::string &ancestor,
                          const DomainPlan &child) {
  auto parent = child.edge_parent;
  while (!parent.empty()) {
    if (parent == ancestor)
      return true;
    parent = std::ranges::find(domains, parent, &DomainPlan::name)->edge_parent;
  }
  return false;
}
struct CrossResource {
  std::string id, storage, domain, role, owner, release;
  unsigned payload_bits = 0;
  // Words the resource holds at once; a crossing FIFO holds its depth.
  unsigned capacity = 1;
  // Present for link and endpoint pipeline resources.
  std::optional<LinkPipeline> pipe = std::nullopt;
  bool operator==(const CrossResource &) const = default;
};
struct CrossWait {
  std::string from, to, condition;
  CrossWaitKind kind{};
  bool operator==(const CrossWait &) const = default;
};
struct CrossGraph {
  std::vector<CrossResource> resources;
  std::vector<CrossWait> waits;
  bool operator==(const CrossGraph &) const = default;
};
// The storage of one resource in generated hardware: its clock, payload and
// control registers, and the acquire and release events.
struct CrossStorageBinding {
  std::string resource;
  ValueId clock;
  std::vector<ValueId> payload, control;
  ValueId acquire, release;
};
// Reserved writes record an existing exclusive receive permit, not a wait for empty storage.
Result<std::vector<std::string>> order_cross_domain_graph(const CrossGraph &graph);
} // namespace nocloom::detail
