#include "../mesh_cell.hpp"
#include "core/network_plan.hpp"
#include <algorithm>
#include <array>
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <limits>
#include <nocloom/generation.hpp>
#include <nocloom/topology.hpp>
#include <numeric>
#include <set>
#include <string_view>
#include <tuple>
#include <unordered_map>

using namespace nocloom;
namespace {
std::vector<MeshEndpoint> endpoints(unsigned rows, unsigned columns, const std::string &prefix) {
  std::vector<MeshEndpoint> result;
  for (unsigned row = 0; row < rows; ++row)
    for (unsigned column = 0; column < columns; ++column)
      result.push_back({prefix + std::to_string(row) + "_" + std::to_string(column), row, column});
  return result;
}
constexpr std::array all_orders{MeshOrders{}, MeshOrders{MeshOrder::XThenY, MeshOrder::YThenX},
                                MeshOrders{MeshOrder::YThenX, MeshOrder::XThenY},
                                MeshOrders{MeshOrder::YThenX, MeshOrder::YThenX}};
Definition definition(const std::vector<MeshEndpoint> &sources,
                      const std::vector<MeshEndpoint> &targets, const Connectivity &connected,
                      MeshOrders orders = {}) {
  Definition d;
  d.schema_version = 10;
  d.name = "mesh_test";
  d.reset_ports = {{"reset_n"}};
  d.test_ports = {{"test"}};
  d.clock_domains = {{"main", "clk_main", "reset_n", "test"}};
  for (const auto &source : sources) {
    d.initiators.push_back({source.name, "main"});
    auto &i = d.initiators.back();
    i.protocol = Protocol::Axi4;
    i.data_width = 32;
    i.id_width = 2;
    i.len_width = 8;
    if (source.flows > 1) {
      for (unsigned f = 0; f < source.flows; ++f) {
        i.route_classes.push_back("f" + std::to_string(f));
        i.id_ranges.push_back({f, f, "f" + std::to_string(f)});
      }
      i.default_class = "f0";
    }
  }
  unsigned base = 0;
  for (const auto &target : targets) {
    d.targets.push_back({target.name, "main", {}});
    auto &t = d.targets.back();
    t.protocol = Protocol::Axi4;
    t.data_width = 32;
    t.id_width = 8;
    t.len_width = 8;
    t.attributes = TargetAttributes::amba();
    t.flows = target.flows;
    for (unsigned f = 0; f < target.flows; ++f) {
      t.mappings.push_back({base, 4096});
      t.mappings.back().flow = f;
      base += 4096;
    }
  }
  d.connectivity = connected;
  const auto topology = mesh_topology(3, 3, sources, targets, connected, "main", orders);
  REQUIRE(topology);
  d.topology = topology.value();
  return d;
}
void rejected(const Result<ExchangeTopology> &result, const std::string &code,
              const std::string &field) {
  REQUIRE_FALSE(result);
  REQUIRE(result.diagnostics().size() == 1);
  CHECK(result.diagnostics()[0].code == code);
  CHECK(result.diagnostics()[0].field == field);
}
std::string node(unsigned row, unsigned column) {
  return "mesh_r" + std::to_string(row) + "_c" + std::to_string(column);
}
// The cells of a path in hop order: every hop of the first dimension of the order, then the rest.
void shape(const std::vector<std::string> &path, const MeshEndpoint &from, const MeshEndpoint &to,
           MeshOrder order = MeshOrder::XThenY) {
  REQUIRE(path.size() == 1 + std::max(from.row, to.row) - std::min(from.row, to.row) +
                             std::max(from.column, to.column) - std::min(from.column, to.column));
  CHECK(path.front() == node(from.row, from.column));
  CHECK(path.back() == node(to.row, to.column));
  const unsigned x_hops = std::max(from.column, to.column) - std::min(from.column, to.column);
  const unsigned y_hops = std::max(from.row, to.row) - std::min(from.row, to.row);
  for (unsigned hop = 0; hop < path.size(); ++hop) {
    const bool x_first = order == MeshOrder::XThenY;
    const unsigned x = x_first ? std::min(hop, x_hops) : hop - std::min(hop, y_hops);
    const unsigned y = hop - x;
    CHECK(path[hop] == node(from.row < to.row ? from.row + y : from.row - y,
                            from.column < to.column ? from.column + x : from.column - x));
  }
}
} // namespace

TEST_CASE("Mesh routes follow the order of their graph", "[mesh-topology]") {
  for (const auto orders : all_orders)
    for (unsigned side : {1U, 3U, 4U}) {
      const auto sources = endpoints(side, side, "i"), targets = endpoints(side, side, "t");
      const auto result = mesh_topology(side, side, sources, targets, {.all = true}, {}, orders);
      REQUIRE(result);
      const auto &topology = result.value();
      for (const auto *graph : {&topology.request, &topology.response}) {
        CHECK(graph->nodes.size() == side * side);
        CHECK(graph->links.size() == 4 * side * (side - 1));
        CHECK(graph->entries.size() == side * side);
        CHECK(graph->exits.size() == side * side);
        for (const auto &node : graph->nodes) {
          CHECK_FALSE(node.clock_domain);
          CHECK_FALSE(node.transport_word_bytes);
          CHECK(node.arbitration.empty());
        }
      }
      CHECK(topology.routes.size() == side * side * side * side);
      for (const auto &route : topology.routes) {
        const auto source = std::ranges::find(sources, route.initiator, &MeshEndpoint::name);
        const auto target = std::ranges::find(targets, route.target, &MeshEndpoint::name);
        REQUIRE(source != sources.end());
        REQUIRE(target != targets.end());
        shape(route.request, *source, *target, orders.request);
        shape(route.response, *target, *source, orders.response);
      }
    }
  const auto sources = endpoints(3, 3, "i"), targets = endpoints(3, 3, "t");
  for (const auto orders : all_orders) {
    auto d = definition(sources, targets, {.all = true}, orders);
    const auto planned = detail::build_network_plan(d);
    REQUIRE(planned);
    CHECK(planned.value().dependency_report.cycle_sets == 0);
    CHECK(planned.value().dependency_report.findings.empty());
    REQUIRE(make_plan(d));
  }
}

TEST_CASE("Mesh Y-then-X routes reach every quadrant and axis", "[mesh-topology]") {
  // Hand-written paths on a 3 by 3 grid, from the center and from corners.
  const std::vector<std::tuple<MeshEndpoint, MeshEndpoint, std::vector<std::string>>> expected{
      {{"i", 0, 0}, {"t", 2, 2}, {node(0, 0), node(1, 0), node(2, 0), node(2, 1), node(2, 2)}},
      {{"i", 0, 2}, {"t", 2, 0}, {node(0, 2), node(1, 2), node(2, 2), node(2, 1), node(2, 0)}},
      {{"i", 2, 0}, {"t", 0, 2}, {node(2, 0), node(1, 0), node(0, 0), node(0, 1), node(0, 2)}},
      {{"i", 2, 2}, {"t", 0, 0}, {node(2, 2), node(1, 2), node(0, 2), node(0, 1), node(0, 0)}},
      {{"i", 1, 1}, {"t", 0, 1}, {node(1, 1), node(0, 1)}},
      {{"i", 1, 1}, {"t", 2, 1}, {node(1, 1), node(2, 1)}},
      {{"i", 1, 1}, {"t", 1, 0}, {node(1, 1), node(1, 0)}},
      {{"i", 1, 1}, {"t", 1, 2}, {node(1, 1), node(1, 2)}},
      {{"i", 1, 1}, {"t", 1, 1}, {node(1, 1)}}};
  for (const auto &[source, target, path] : expected) {
    const MeshOrders yx{MeshOrder::YThenX, MeshOrder::YThenX};
    const auto result = mesh_topology(3, 3, {source}, {target}, {.all = true}, {}, yx);
    REQUIRE(result);
    REQUIRE(result.value().routes.size() == 1);
    const auto &route = result.value().routes.front();
    CHECK(route.request == path);
    auto reverse = path;
    std::ranges::reverse(reverse);
    const auto back = mesh_topology(3, 3, {source}, {target}, {.all = true}, {},
                                    {MeshOrder::YThenX, MeshOrder::XThenY});
    REQUIRE(back);
    // An X-then-Y response retraces a Y-then-X request in reverse. A Y-then-X response
    // differs whenever the route turns.
    CHECK(back.value().routes.front().response == reverse);
    const bool turns = source.row != target.row && source.column != target.column;
    CHECK((route.response == reverse) == !turns);
    // The pair alone keeps different middle cells in its two graphs, and still plans.
    const auto d = definition({source}, {target}, {.all = true}, yx);
    REQUIRE(validate(d));
    REQUIRE(make_plan(d));
  }
}

TEST_CASE("Mesh orders leave straight grids and the default unchanged", "[mesh-topology]") {
  for (const auto &[rows, columns] : {std::pair{1U, 1U}, {1U, 5U}, {5U, 1U}}) {
    const auto sources = endpoints(rows, columns, "i"), targets = endpoints(rows, columns, "t");
    const auto plain = mesh_topology(rows, columns, sources, targets, {.all = true}, "main");
    REQUIRE(plain);
    for (const auto orders : all_orders) {
      const auto ordered =
          mesh_topology(rows, columns, sources, targets, {.all = true}, "main", orders);
      REQUIRE(ordered);
      CHECK(ordered.value() == plain.value());
    }
  }
  // The default argument is X then Y in both graphs, for every fixture shape of this file.
  std::vector<MeshEndpoint> classes{{"i", 0, 0, 2}, {"j", 2, 2}};
  std::vector<MeshEndpoint> flows{{"a", 0, 2, 2}, {"b", 2, 0}};
  for (const auto &[sources, targets] :
       {std::pair{endpoints(3, 3, "i"), endpoints(3, 3, "t")}, std::pair{classes, flows}}) {
    const auto old_call = mesh_topology(3, 3, sources, targets, {.all = true}, "main");
    const auto default_orders = mesh_topology(3, 3, sources, targets, {.all = true}, "main", {});
    const auto explicit_orders = mesh_topology(3, 3, sources, targets, {.all = true}, "main",
                                               {MeshOrder::XThenY, MeshOrder::XThenY});
    REQUIRE(old_call);
    REQUIRE(default_orders);
    REQUIRE(explicit_orders);
    CHECK(default_orders.value() == old_call.value());
    CHECK(explicit_orders.value() == old_call.value());
  }
  CHECK(MeshOrders{} == MeshOrders{MeshOrder::XThenY, MeshOrder::XThenY});
  // Each route class and target flow pair keeps one route under every order.
  for (const auto orders : all_orders) {
    const auto result = mesh_topology(3, 3, classes, flows, {.all = true}, "main", orders);
    REQUIRE(result);
    CHECK(result.value().routes.size() == 9);
    std::set<std::tuple<std::string, std::string, unsigned, unsigned>> keys;
    for (const auto &route : result.value().routes) {
      CHECK(
          keys.emplace(route.initiator, route.target, route.source_path, route.target_path).second);
      const auto source = std::ranges::find(classes, route.initiator, &MeshEndpoint::name);
      const auto target = std::ranges::find(flows, route.target, &MeshEndpoint::name);
      shape(route.request, *source, *target, orders.request);
      shape(route.response, *target, *source, orders.response);
    }
    REQUIRE(make_plan(definition(classes, flows, {.all = true}, orders)));
  }
}

TEST_CASE("Mesh prunes unused objects and expands only admitted flow pairs", "[mesh-topology]") {
  std::vector<MeshEndpoint> sources{{"i", 0, 0, 2}, {"j", 2, 2}};
  std::vector<MeshEndpoint> targets{{"a", 0, 0, 2}, {"b", 2, 2}};
  const Connectivity connected{.pairs = {{"i", "a", 1, {}}, {"j", "b"}}};
  const auto result = mesh_topology(3, 3, sources, targets, connected, "main");
  REQUIRE(result);
  CHECK(result.value().routes.size() == 3);
  for (const auto *graph : {&result.value().request, &result.value().response}) {
    CHECK(graph->nodes.size() == 2);
    CHECK(graph->links.empty());
    for (const auto &node : graph->nodes)
      CHECK(node.clock_domain == "main");
  }
  CHECK(result.value().routes[0].source_path == 1);
  CHECK(result.value().routes[0].target_path == 0);
  CHECK(result.value().routes[1].target_path == 1);
  const auto sparse_plan = make_plan(definition(sources, targets, connected));
  INFO((sparse_plan ? "" : sparse_plan.diagnostics().front().message));
  REQUIRE(sparse_plan);
  const auto all = mesh_topology(3, 3, sources, targets, {.all = true});
  REQUIRE(all);
  CHECK(all.value().routes.size() == 9);
  REQUIRE(make_plan(definition(sources, targets, {.all = true})));
  // An omitted index expands that side independently.
  const auto partial =
      mesh_topology(1, 1, {{"i", 0, 0, 3}}, {{"t", 0, 0, 2}}, {.pairs = {{"i", "t", {}, 1}}});
  REQUIRE(partial);
  CHECK(partial.value().routes.size() == 3);
  for (const auto &route : partial.value().routes)
    CHECK(route.target_path == 1);
  const auto line = mesh_topology(1, 128, {{"i", 0, 0}}, {{"t", 0, 127}}, {.all = true});
  REQUIRE(line);
  CHECK(line.value().request.nodes.size() == 128);
  CHECK(line.value().request.links.size() == 127);
  const auto column = mesh_topology(128, 1, {{"i", 0, 0}}, {{"t", 127, 0}}, {.all = true});
  REQUIRE(column);
  CHECK(column.value().response.nodes.size() == 128);
}

TEST_CASE("Mesh input permutations preserve topology and artifact bytes", "[mesh-topology]") {
  for (const auto orders : all_orders) {
    auto sources = std::vector<MeshEndpoint>{{"i", 0, 0}, {"j", 2, 2}};
    auto targets = std::vector<MeshEndpoint>{{"a", 0, 2}, {"b", 2, 0}};
    Connectivity connected{.pairs = {{"j", "b"}, {"i", "a"}, {"i", "b"}, {"j", "a"}}};
    const auto original = mesh_topology(3, 3, sources, targets, connected, "main", orders);
    REQUIRE(original);
    auto d = definition(sources, targets, connected, orders);
    const auto expected = generate(d);
    REQUIRE(expected);
    for (unsigned permutation = 0; permutation < 8; ++permutation) {
      if (permutation & 1)
        std::ranges::reverse(sources);
      if (permutation & 2)
        std::ranges::reverse(targets);
      std::ranges::rotate(connected.pairs, connected.pairs.begin() + 1);
      const auto reordered = mesh_topology(3, 3, sources, targets, connected, "main", orders);
      REQUIRE(reordered);
      CHECK(reordered.value() == original.value());
      d.topology = reordered.value();
      const auto generated = generate(d);
      REQUIRE(generated);
      CHECK(generated.value() == expected.value());
    }
  }
}

TEST_CASE("Mesh accepts up to 256 attachments per endpoint role", "[mesh-topology]") {
  for (const bool initiators : {true, false})
    for (const unsigned count : {255U, 256U, 257U}) {
      DYNAMIC_SECTION((initiators ? "initiators" : "targets") << " count " << count) {
        std::vector<MeshEndpoint> attachments;
        for (unsigned i = 0; i < count; ++i)
          attachments.push_back({"endpoint_" + std::to_string(i), 0, 0});
        const std::vector<MeshEndpoint> single{{"single", 0, 0}};
        const auto result = mesh_topology(1, 1, initiators ? attachments : single,
                                          initiators ? single : attachments, {.all = true});
        if (count <= 256) {
          REQUIRE(result);
          CHECK(result.value().routes.size() == count);
        } else {
          rejected(result, "NCL_MESH_ENDPOINT", initiators ? "mesh.initiators" : "mesh.targets");
        }
      }
    }
}

TEST_CASE("Mesh rejects invalid dimensions attachments and connectivity", "[mesh-topology]") {
  const std::vector<MeshEndpoint> sources{{"i", 0, 0}}, targets{{"t", 0, 0}};
  for (const auto &[rows, columns] :
       {std::pair{0U, 1U}, {1U, 0U}, {3U, 43U}, {std::numeric_limits<unsigned>::max(), 2U}})
    rejected(mesh_topology(rows, columns, sources, targets, {.all = true}), "NCL_MESH_DIMENSIONS",
             "mesh");
  rejected(mesh_topology(1, 1, {}, targets, {.all = true}), "NCL_MESH_ENDPOINT", "mesh.initiators");
  rejected(mesh_topology(1, 1, sources, {}, {.all = true}), "NCL_MESH_ENDPOINT", "mesh.targets");
  rejected(mesh_topology(1, 1, {{"i", 1, 0}}, targets, {.all = true}), "NCL_MESH_ENDPOINT",
           "mesh.initiators[0]");
  rejected(mesh_topology(1, 1, sources, {{"t", 0, 1}}, {.all = true}), "NCL_MESH_ENDPOINT",
           "mesh.targets[0]");
  rejected(mesh_topology(1, 1, {{"i"}, {"i"}}, targets, {.all = true}), "NCL_MESH_ENDPOINT",
           "mesh.initiators[1].name");
  rejected(mesh_topology(1, 1, sources, {{"t"}, {"t"}}, {.all = true}), "NCL_MESH_ENDPOINT",
           "mesh.targets[1].name");
  rejected(mesh_topology(1, 1, {{"module"}}, targets, {.all = true}), "NCL_NAME_INVALID",
           "mesh.initiators[0].name");
  rejected(mesh_topology(1, 1, sources, {{"nl_reserved"}}, {.all = true}), "NCL_NAME_INVALID",
           "mesh.targets[0].name");
  for (unsigned flows : {0U, 33U})
    rejected(mesh_topology(1, 1, {{"i", 0, 0, flows}}, targets, {.all = true}), "NCL_MESH_ENDPOINT",
             "mesh.initiators[0].flows");
  for (const auto &connected :
       {Connectivity{.all = true, .pairs = {{"i", "t"}}}, Connectivity{},
        Connectivity{.pairs = {{"unknown", "t"}}}, Connectivity{.pairs = {{"i", "unknown"}}},
        Connectivity{.pairs = {{"i", "t", 1, {}}}}, Connectivity{.pairs = {{"i", "t", {}, 1}}},
        Connectivity{.pairs = {{"i", "t"}, {"i", "t"}}}}) {
    const auto result = mesh_topology(1, 1, sources, targets, connected);
    REQUIRE_FALSE(result);
    CHECK(result.diagnostics()[0].code == "NCL_MESH_CONNECTIVITY");
  }
  const auto max_flows =
      mesh_topology(1, 1, {{"same", 0, 0, 32}}, {{"same", 0, 0, 32}}, {.all = true});
  REQUIRE(max_flows);
  CHECK(max_flows.value().routes.size() == 1024);
}

TEST_CASE("Mesh route wait validation rejects a closed rectangle", "[mesh-topology]") {
  auto d = definition(endpoints(3, 3, "i"), endpoints(3, 3, "t"), {.all = true});
  REQUIRE(validate(d));
  for (const std::string direction : {"request", "response"}) {
    auto altered = d;
    const auto replace = [&](const std::string &source, const std::string &target,
                             std::vector<std::string> path) {
      auto route = std::ranges::find_if(altered.topology->routes, [&](const auto &r) {
        return r.initiator == source && r.target == target;
      });
      REQUIRE(route != altered.topology->routes.end());
      (direction == "request" ? route->request : route->response) = std::move(path);
    };
    // One Y-before-X turn alone does not close a channel wait cycle.
    replace(direction == "request" ? "i0_1" : "i1_0", direction == "request" ? "t1_0" : "t0_1",
            {"mesh_r0_c1", "mesh_r1_c1", "mesh_r1_c0"});
    REQUIRE(validate(altered));
    replace(direction == "request" ? "i1_0" : "i0_1", direction == "request" ? "t0_1" : "t1_0",
            {"mesh_r1_c0", "mesh_r0_c0", "mesh_r0_c1"});
    const auto checked = validate(altered);
    REQUIRE_FALSE(checked);
    CHECK(checked.diagnostics().front().code == "NCL_SWITCH_ROUTE_CYCLE");
  }
}

namespace {
using Cell = MeshCell;
// The cell of a node name, which must name a cell of the grid of rows by columns.
Cell cell(const std::string &name, unsigned rows, unsigned columns) {
  const auto parsed = mesh_cell(name, rows, columns);
  if (!parsed)
    FAIL("Not a cell of the " << rows << " by " << columns << " grid: " << name);
  return *parsed;
}
// The rank of one link along an axis of n cells: it rises along a route in both directions.
unsigned axis_rank(unsigned n, unsigned from, unsigned to) {
  return from < to ? from : n - 1 - from;
}
// Link ranks of a graph of one order. Every link of the first dimension ranks below every link of
// the second, so a route of that order takes links of rising rank.
unsigned link_rank(MeshOrder order, unsigned rows, unsigned columns, Cell a, Cell b) {
  if (a.row == b.row)
    return (order == MeshOrder::XThenY ? 0 : rows - 1) + axis_rank(columns, a.column, b.column);
  return (order == MeshOrder::XThenY ? columns - 1 : 0) + axis_rank(rows, a.row, b.row);
}
// A rank that ignores the link direction: west and north links fall along a route.
unsigned undirected_rank(MeshOrder order, unsigned rows, unsigned columns, Cell a, Cell b) {
  if (a.row == b.row)
    return (order == MeshOrder::XThenY ? 0 : rows - 1) + std::min(a.column, b.column);
  return (order == MeshOrder::XThenY ? columns - 1 : 0) + std::min(a.row, b.row);
}
using Rank = unsigned (*)(MeshOrder, unsigned, unsigned, Cell, Cell);
// The waits of the routes of one graph whose second link does not rank above the first.
std::size_t falling_waits(const ExchangeTopology &topology, bool response, MeshOrder order,
                          unsigned rows, unsigned columns, Rank rank = link_rank) {
  std::vector<std::string> cell_names;
  cell_names.reserve(static_cast<std::size_t>(rows) * columns);
  std::unordered_map<std::string_view, Cell> grid;
  grid.reserve(static_cast<std::size_t>(rows) * columns);
  for (unsigned row = 0; row < rows; ++row)
    for (unsigned column = 0; column < columns; ++column) {
      cell_names.push_back(node(row, column));
      grid.emplace(cell_names.back(), Cell{row, column});
    }
  const auto lookup = [&](const std::string &name) -> Cell {
    if (const auto it = grid.find(name); it != grid.end())
      return it->second;
    return cell(name, rows, columns);
  };
  std::size_t falling = 0;
  for (const auto &route : topology.routes) {
    const auto &path = response ? route.response : route.request;
    if (path.size() < 3)
      continue;
    const auto a = lookup(path[0]);
    auto b = lookup(path[1]);
    unsigned prev = rank(order, rows, columns, a, b);
    for (std::size_t i = 2; i < path.size(); ++i) {
      const auto c = lookup(path[i]);
      const unsigned next = rank(order, rows, columns, b, c);
      falling += prev >= next;
      b = c;
      prev = next;
    }
  }
  return falling;
}
// The helper routes of one grid with an endpoint of each role on every cell, for all four order
// pairs: counts the waits, the waits whose second link does not rank above the first, and the
// routes that do not start and end at the cells of their endpoints.
void check_shape(unsigned rows, unsigned columns, std::size_t &waits, std::size_t &falling,
                 std::size_t &misplaced) {
  const auto sources = endpoints(rows, columns, "i"), targets = endpoints(rows, columns, "t");
  std::unordered_map<std::string_view, std::string> source_nodes, target_nodes;
  source_nodes.reserve(sources.size());
  target_nodes.reserve(targets.size());
  for (const auto &source : sources)
    source_nodes.emplace(source.name, node(source.row, source.column));
  for (const auto &target : targets)
    target_nodes.emplace(target.name, node(target.row, target.column));
  for (const auto orders : all_orders) {
    const auto result = mesh_topology(rows, columns, sources, targets, {.all = true}, {}, orders);
    REQUIRE(result);
    const auto &routes = result.value().routes;
    REQUIRE(routes.size() == rows * columns * rows * columns);
    for (const auto &route : routes) {
      const auto source = source_nodes.find(route.initiator);
      const auto target = target_nodes.find(route.target);
      if (source == source_nodes.end() || target == target_nodes.end()) {
        ++misplaced;
        continue;
      }
      misplaced +=
          route.request.empty() || route.response.empty() ||
          route.request.front() != source->second || route.request.back() != target->second ||
          route.response.front() != target->second || route.response.back() != source->second;
      waits += (route.request.size() > 2 ? route.request.size() - 2 : 0) +
               (route.response.size() > 2 ? route.response.size() - 2 : 0);
    }
    falling += falling_waits(result.value(), false, orders.request, rows, columns) +
               falling_waits(result.value(), true, orders.response, rows, columns);
  }
}
// Every grid shape with at most `cells` cells.
void check_ranks(unsigned cells, unsigned expected_shapes) {
  unsigned shapes = 0;
  std::size_t waits = 0, falling = 0, misplaced = 0;
  for (unsigned rows = 1; rows <= cells; ++rows)
    for (unsigned columns = 1; rows * columns <= cells; ++columns) {
      ++shapes;
      check_shape(rows, columns, waits, falling, misplaced);
    }
  CHECK(shapes == expected_shapes);
  CHECK(waits > 0);
  CHECK(falling == 0);
  CHECK(misplaced == 0);
}
} // namespace

TEST_CASE("Mesh routes take links of rising rank on small grids", "[mesh-topology]") {
  check_ranks(16, 50);
}

// Rows from 9 on with more than one column. The small grids above have one column there.
TEST_CASE("Mesh routes take links of rising rank on tall grids", "[mesh-topology]") {
  std::size_t waits = 0, falling = 0, misplaced = 0;
  for (const auto &[rows, columns] : {std::pair{9U, 2U}, {12U, 3U}, {16U, 2U}})
    check_shape(rows, columns, waits, falling, misplaced);
  CHECK(waits > 0);
  CHECK(falling == 0);
  CHECK(misplaced == 0);
}

// All 645 grid shapes of 1 to 128 cells. Hidden: test mesh_topology_ranks runs it.
TEST_CASE("Mesh routes take links of rising rank on every grid shape", "[.][mesh-topology-ranks]") {
  check_ranks(128, 645);
}

TEST_CASE("Mesh rank check finds routes against the graph order", "[mesh-topology]") {
  const auto sources = endpoints(3, 3, "i"), targets = endpoints(3, 3, "t");
  const auto xy = mesh_topology(3, 3, sources, targets, {.all = true});
  const auto yx = mesh_topology(3, 3, sources, targets, {.all = true}, {},
                                {MeshOrder::YThenX, MeshOrder::YThenX});
  REQUIRE(xy);
  REQUIRE(yx);
  for (const bool response : {false, true}) {
    CHECK(falling_waits(xy.value(), response, MeshOrder::XThenY, 3, 3) == 0);
    CHECK(falling_waits(yx.value(), response, MeshOrder::YThenX, 3, 3) == 0);
    // A rank that ignores direction, and ranks of the other order, both fail.
    CHECK(falling_waits(xy.value(), response, MeshOrder::XThenY, 3, 3, undirected_rank) > 0);
    CHECK(falling_waits(xy.value(), response, MeshOrder::YThenX, 3, 3) > 0);
    CHECK(falling_waits(yx.value(), response, MeshOrder::XThenY, 3, 3) > 0);
  }
  // Routes that take an order by the parity of the source cell mix both orders in one graph.
  auto mixed = xy.value();
  for (std::size_t i = 0; i < mixed.routes.size(); ++i) {
    const auto source = cell(mixed.routes[i].request.front(), 3, 3);
    if ((source.row + source.column) % 2)
      mixed.routes[i] = yx.value().routes[i];
  }
  CHECK(falling_waits(mixed, false, MeshOrder::XThenY, 3, 3) > 0);
  CHECK(falling_waits(mixed, false, MeshOrder::YThenX, 3, 3) > 0);
}

TEST_CASE("Mesh routes of both orders in one graph can close a wait cycle", "[mesh-topology]") {
  // Cells a (0,0), b (0,1), c (1,0), d (1,1). The routes a to d and d to a come from an X-then-Y
  // result, b to c and c to b from a Y-then-X result. Together they close the cycle a b d c a.
  const std::vector<MeshEndpoint> sources{{"a", 0, 0}, {"b", 0, 1}, {"c", 1, 0}, {"d", 1, 1}};
  const std::vector<MeshEndpoint> targets{{"ta", 0, 0}, {"tb", 0, 1}, {"tc", 1, 0}, {"td", 1, 1}};
  const Connectivity connected{.pairs = {{"a", "td"}, {"d", "ta"}, {"b", "tc"}, {"c", "tb"}}};
  for (const bool response : {false, true}) {
    const auto order = [&](MeshOrder graph) {
      return response ? MeshOrders{MeshOrder::XThenY, graph} : MeshOrders{graph, MeshOrder::XThenY};
    };
    auto d = definition(sources, targets, connected, order(MeshOrder::XThenY));
    d.name = "mesh_mixed";
    const auto xy =
        mesh_topology(2, 2, sources, targets, connected, "main", order(MeshOrder::XThenY));
    const auto yx =
        mesh_topology(2, 2, sources, targets, connected, "main", order(MeshOrder::YThenX));
    REQUIRE(xy);
    REQUIRE(yx);
    auto mixed = xy.value();
    for (std::size_t i = 0; i < mixed.routes.size(); ++i)
      if (mixed.routes[i].initiator == "b" || mixed.routes[i].initiator == "c")
        mixed.routes[i] = yx.value().routes[i];
    auto &graph = response ? mixed.response : mixed.request;
    graph.links.clear();
    std::set<std::pair<std::string, std::string>> links;
    for (const auto &route : mixed.routes) {
      const auto &path = response ? route.response : route.request;
      for (std::size_t i = 1; i < path.size(); ++i)
        links.emplace(path[i - 1], path[i]);
    }
    for (const auto &[from, to] : links)
      graph.links.push_back({from, to});
    for (const auto *single : {&xy.value(), &yx.value()}) {
      d.topology = *single;
      REQUIRE(validate(d));
    }
    d.topology = mixed;
    const auto checked = validate(d);
    REQUIRE_FALSE(checked);
    CHECK(checked.diagnostics().front().code == "NCL_SWITCH_ROUTE_CYCLE");
    CHECK(checked.diagnostics().front().field ==
          (response ? "topology.response.links" : "topology.request.links"));
  }
}
