// The cell of a mesh helper node name, mesh_r<row>_c<column>, for test tools. A name with another
// format, a leading zero or a cell outside the grid of rows by columns has no cell.
#pragma once

#include <algorithm>
#include <optional>
#include <string>

struct MeshCell {
  unsigned row, column;
};

inline std::optional<MeshCell> mesh_cell(const std::string &name, unsigned rows, unsigned columns) {
  const std::string prefix = "mesh_r";
  if (name.rfind(prefix, 0) != 0)
    return std::nullopt;
  const auto c = name.find("_c", prefix.size());
  if (c == std::string::npos)
    return std::nullopt;
  const auto number = [](const std::string &text) -> std::optional<unsigned> {
    if (text.empty() || text.size() > 3 || (text.size() > 1 && text[0] == '0') ||
        !std::ranges::all_of(text, [](char ch) { return ch >= '0' && ch <= '9'; }))
      return std::nullopt;
    return static_cast<unsigned>(std::stoul(text));
  };
  const auto row = number(name.substr(prefix.size(), c - prefix.size()));
  const auto column = number(name.substr(c + 2));
  if (!row || !column || *row >= rows || *column >= columns)
    return std::nullopt;
  return MeshCell{*row, *column};
}
