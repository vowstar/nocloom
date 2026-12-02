// Prints the routes of the mesh helper as Lean theorems for formal/lean/GenericNoC/MeshRank.lean.
// Usage: nocloom_mesh_rank_table ROWS COLUMNS. One endpoint of each role sits on every cell. The
// helper runs once for each of the four order pairs, so every ordered cell pair has a request and
// a response route of each order. A route goes into the table by the cells of its endpoints: a
// request from the initiator cell to the target cell, a response back. Its path must start and
// end there, and every hop must join adjacent cells. All routes of one order and endpoint pair
// must be equal. A cell is the number row * COLUMNS + column. A route is the number whose
// base-256 digits, lowest first, are its cells plus one, written in hexadecimal.
#include "mesh_cell.hpp"
#include <array>
#include <cstdio>
#include <iostream>
#include <map>
#include <nocloom/topology.hpp>
#include <string>
#include <tuple>
#include <vector>

namespace {
// The encoded route, or nothing when the path leaves the grid, does not start at `first`, does not
// end at `last`, or takes a hop between cells that are not adjacent.
std::optional<std::string> code(const std::vector<std::string> &path, unsigned rows,
                                unsigned columns, unsigned first, unsigned last) {
  std::vector<unsigned> cells;
  for (const auto &node : path) {
    const auto cell = mesh_cell(node, rows, columns);
    if (!cell)
      return std::nullopt;
    if (!cells.empty()) {
      const auto previous = cells.back();
      const unsigned row = previous / columns, column = previous % columns;
      const unsigned steps =
          (row > cell->row ? row - cell->row : cell->row - row) +
          (column > cell->column ? column - cell->column : cell->column - column);
      if (steps != 1)
        return std::nullopt;
    }
    cells.push_back(cell->row * columns + cell->column);
  }
  if (cells.empty() || cells.front() != first || cells.back() != last)
    return std::nullopt;
  std::string text = "0x";
  for (auto cell = cells.rbegin(); cell != cells.rend(); ++cell) {
    char digits[3];
    std::snprintf(digits, sizeof digits, "%02x", *cell + 1);
    text += digits;
  }
  return text;
}
const char *order_name(nocloom::MeshOrder order) {
  return order == nocloom::MeshOrder::XThenY ? "xThenY" : "yThenX";
}
} // namespace

int main(int argc, char **argv) {
  if (argc != 3)
    return 2;
  const auto rows = static_cast<unsigned>(std::stoul(argv[1]));
  const auto columns = static_cast<unsigned>(std::stoul(argv[2]));
  if (rows == 0 || columns == 0 || rows * columns > 128)
    return 2;
  std::vector<nocloom::MeshEndpoint> sources, targets;
  std::map<std::string, unsigned> cell_of;
  for (unsigned row = 0; row < rows; ++row)
    for (unsigned column = 0; column < columns; ++column) {
      const auto suffix = std::to_string(row * columns + column);
      sources.push_back({"i" + suffix, row, column});
      targets.push_back({"t" + suffix, row, column});
      cell_of["i" + suffix] = cell_of["t" + suffix] = row * columns + column;
    }
  using nocloom::MeshOrder;
  constexpr std::array<nocloom::MeshOrders, 4> pairs{
      nocloom::MeshOrders{MeshOrder::XThenY, MeshOrder::XThenY},
      nocloom::MeshOrders{MeshOrder::XThenY, MeshOrder::YThenX},
      nocloom::MeshOrders{MeshOrder::YThenX, MeshOrder::XThenY},
      nocloom::MeshOrders{MeshOrder::YThenX, MeshOrder::YThenX}};
  // (order, first cell) -> last cell -> route
  std::map<std::pair<std::string, unsigned>, std::map<unsigned, std::string>> routes;
  for (const auto &orders : pairs) {
    const auto result = nocloom::mesh_topology(rows, columns, sources, targets,
                                               nocloom::Connectivity{.all = true}, {}, orders);
    if (!result) {
      for (const auto &diagnostic : result.diagnostics())
        std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
      return 1;
    }
    for (const auto &route : result.value().routes) {
      const auto source = cell_of.find(route.initiator), target = cell_of.find(route.target);
      if (source == cell_of.end() || target == cell_of.end()) {
        std::cerr << "unknown endpoint of route " << route.initiator << " to " << route.target
                  << '\n';
        return 1;
      }
      for (const auto &[order, path, first, last] :
           {std::tuple{order_name(orders.request), &route.request, source->second, target->second},
            std::tuple{order_name(orders.response), &route.response, target->second,
                       source->second}}) {
        const auto text = code(*path, rows, columns, first, last);
        if (!text) {
          std::cerr << "route " << route.initiator << " to " << route.target
                    << " leaves its endpoints or the grid\n";
          return 1;
        }
        const auto [kept, fresh] = routes[{order, first}].emplace(last, *text);
        if (!fresh && kept->second != *text) {
          std::cerr << "two " << order << " routes from cell " << first << " to cell " << last
                    << '\n';
          return 1;
        }
      }
    }
  }
  const auto name = std::to_string(rows) + "x" + std::to_string(columns);
  std::cout << "import GenericNoC.MeshRank\nopen MeshRank\nnamespace MeshRankTable" << name
            << "\n\ndef columns : Nat := " << columns << "\ndef cells : Nat := " << rows * columns
            << "\n\n-- The Lean routes from one cell to every cell, in the encoding of the table.\n"
               "def code (p : List Cell) : Nat :=\n"
               "  p.foldr (fun x acc => acc * 256 + (x.row * columns + x.col + 1)) 0\n"
               "def routes (o : Order) (s : Nat) : List Nat :=\n"
               "  (List.range cells).map fun t =>\n"
               "    code (path o ⟨s / columns, s % columns⟩ ⟨t / columns, t % columns⟩)\n\n"
               "-- The helper routes from one cell, by last cell.\n";
  for (const auto &[key, ends] : routes) {
    std::cout << "theorem " << key.first << "_" << key.second << " : routes ." << key.first << ' '
              << key.second << " = [";
    for (const auto &[end, text] : ends)
      std::cout << (end ? ", " : "") << text;
    std::cout << "] := by decide +kernel\n";
  }
  std::cout << "\nend MeshRankTable" << name << '\n';
  return 0;
}
