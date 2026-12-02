#pragma once

#include "nocloom/definition.hpp"
#include "nocloom/result.hpp"

namespace nocloom {
// Convert a rooted tree to explicit request and reverse response graphs.
// Accepts 1..128 nodes, matching the explicit graph structure limit.
// Every named initiator attaches to the unique root. Targets may attach to
// any node; every declared node must carry a route. Input order does not
// affect the result, and clock-domain fields are copied without defaults.
// This checks structure only. The complete Definition still validates actual
// endpoints, clock domains, connectivity, protocols and resource limits.
// No file I/O or console side effects.
Result<ExchangeTopology> tree_topology(const std::vector<TreeNode> &nodes,
                                       const std::vector<std::string> &initiators);

// A zero-based grid attachment. Initiator route class counts match
// route_classes (one when absent), and target flows match Target::flows.
struct MeshEndpoint {
  std::string name;
  unsigned row = 0, column = 0;
  unsigned flows = 1;
  bool operator==(const MeshEndpoint &) const = default;
};
// The dimension order of every route of one mesh graph: all X hops before the
// Y hops, or all Y hops before the X hops.
enum class MeshOrder { XThenY, YThenX };
// One order for the request graph and one for the response graph. They are
// independent. The default keeps X before Y in both graphs.
struct MeshOrders {
  MeshOrder request = MeshOrder::XThenY;
  MeshOrder response = MeshOrder::XThenY;
  bool operator==(const MeshOrders &) const = default;
};
// Convert a grid of 1..128 cells to explicit graphs and routes. Columns are
// X and rows are Y. A request route starts at the initiator cell and follows
// orders.request. A response route starts at the target cell and follows
// orders.response. Routes depend only on coordinates and orders.
// Only routed nodes and directed links are retained. Each admitted flow pair
// gets a route. Endpoint and connectivity order do not affect the result.
// clock_domain is copied to every retained node, without a default domain.
// MeshEndpoint::flows must match the endpoint declarations. Validate the complete
// Definition to check routes, clocks, protocols, mappings and resource limits. No file I/O or
// console effects.
Result<ExchangeTopology>
mesh_topology(unsigned rows, unsigned columns, const std::vector<MeshEndpoint> &initiators,
              const std::vector<MeshEndpoint> &targets, const Connectivity &connectivity,
              std::optional<std::string> clock_domain = std::nullopt, MeshOrders orders = {});
} // namespace nocloom
