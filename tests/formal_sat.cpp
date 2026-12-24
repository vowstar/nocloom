// Incremental safety and reachability checks for zero-initialized ASCII AIGER.
#include <cadical.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace {
void require(bool ok) {
  if (!ok) {
    throw std::runtime_error("Invalid formal input or inconclusive solver result");
  }
}

struct Circuit {
  int inputs{}, nodes{};
  std::vector<int> next, bad, constraints;
  std::vector<std::array<int, 2>> gates;

  explicit Circuit(std::istream &file) {
    std::string text, format;
    std::getline(file, text);
    std::istringstream header(text);
    int states{}, outputs{}, count{}, properties{}, assumptions{}, justice{}, fairness{};
    require(bool(header >> format >> nodes >> inputs >> states >> outputs >> count >> properties));
    header >> assumptions >> justice >> fairness;
    require(format == "aag" && outputs == 0 && properties > 0 && justice == 0 && fairness == 0 &&
            inputs >= 0 && states >= 0 && count >= 0 && assumptions >= 0 &&
            nodes == std::int64_t{inputs} + states + count);
    int number = 0;
    auto literal = [&] {
      int value{};
      require(bool(file >> value) && value >= 0 && value / 2 <= nodes);
      return value;
    };
    for (int i = 0; i < inputs; ++i) {
      require(literal() == 2 * ++number);
    }
    for (int i = 0; i < states; ++i) {
      require(literal() == 2 * ++number);
      next.push_back(literal());
      std::getline(file, text);
      require(text.find_first_not_of(" 0\t\r") == std::string::npos);
    }
    for (int i = 0; i < properties; ++i) {
      bad.push_back(literal());
    }
    for (int i = 0; i < assumptions; ++i) {
      constraints.push_back(literal());
    }
    for (int i = 0; i < count; ++i) {
      require(literal() == 2 * ++number);
      int x = literal(), y = literal();
      require(x / 2 < number && y / 2 < number);
      gates.push_back({x, y});
    }
  }
};

class Frames {
  CaDiCaL::Solver solver;
  const Circuit &model;
  std::vector<int> state, node;
  std::unordered_map<std::uint64_t, int> cache;
  int last = 1;

  void unit(int x) {
    solver.add(x);
    solver.add(0);
  }

  int value(int literal) const {
    const int var = node[literal / 2];
    return literal % 2 ? -var : var;
  }

  int conjunction(int x, int y) {
    if (x == y || y == 1)
      return x;
    if (x == 1)
      return y;
    if (x == -1 || y == -1 || x == -y)
      return -1;
    if (x > y)
      std::swap(x, y);
    const auto key = (std::uint64_t(std::uint32_t(x)) << 32) | std::uint32_t(y);
    auto [it, inserted] = cache.emplace(key, last + 1);
    if (!inserted)
      return it->second;
    const int z = ++last;
    solver.add(-z);
    solver.add(x);
    solver.add(0);
    solver.add(-z);
    solver.add(y);
    solver.add(0);
    solver.add(-x);
    solver.add(-y);
    solver.add(z);
    solver.add(0);
    return z;
  }

public:
  Frames(const Circuit &circuit, bool initial) : model(circuit), node(model.nodes + 1) {
    unit(1);
    node[0] = -1;
    state.resize(model.next.size(), -1);
    if (!initial) {
      std::iota(state.begin(), state.end(), last + 1);
      last += static_cast<int>(state.size());
    }
    cache.reserve(model.gates.size());
  }

  std::vector<int> step() {
    cache.clear();
    int i = 1;
    for (int j = 0; j < model.inputs; ++j)
      node[i++] = ++last;
    for (int var : state)
      node[i++] = var;
    for (auto [x, y] : model.gates)
      node[i++] = conjunction(value(x), value(y));
    for (int x : model.constraints)
      unit(value(x));
    for (std::size_t j = 0; j < state.size(); ++j)
      state[j] = value(model.next[j]);
    std::vector<int> goals(model.bad.size());
    std::transform(model.bad.begin(), model.bad.end(), goals.begin(),
                   [this](int signal) { return value(signal); });
    return goals;
  }

  void assume_safe() {
    for (int goal : step())
      unit(-goal);
  }

  // Query the disjunction of failures. No solver state from an assumption
  // survives the query. Cover targets are queried individually below.
  int solve(int goal) {
    solver.assume(goal);
    const int result = solver.solve();
    require(result == 10 || result == 20);
    return result;
  }

  bool failure(const std::vector<int> &goals, bool report) {
    const int safe = std::accumulate(goals.begin(), goals.end(), 1,
                                     [this](int ok, int goal) { return conjunction(ok, -goal); });
    if (solve(-safe) == 20)
      return false;
    if (report) {
      bool found = false;
      for (std::size_t i = 0; i < goals.size(); ++i) {
        if (solver.val(goals[i]) == goals[i]) {
          found = true;
          std::cout << "FAIL " << i << '\n';
        }
      }
      require(found);
    }
    return true;
  }
};

int run(const Circuit &model, const std::string &mode, int depth) {
  require(depth > 0 && (mode == "cover" || mode == "bmc" || mode == "prove"));
  Frames base(model, true);
  std::vector<bool> hit(model.bad.size());
  for (int k = 0; k < depth; ++k) {
    auto goals = base.step();
    if (mode != "cover") {
      // Reject a vacuous base case with contradictory assumptions.
      require(base.solve(1) == 10);
    }
    if (mode == "cover") {
      for (std::size_t i = 0; i < goals.size(); ++i) {
        if (!hit[i] && base.solve(goals[i]) == 10) {
          hit[i] = true;
          std::cout << "HIT " << i << ' ' << k << '\n';
        }
      }
      if (std::all_of(hit.begin(), hit.end(), [](bool x) { return x; }))
        break;
    } else if (base.failure(goals, true)) {
      return 2;
    }
  }
  if (mode == "prove") {
    Frames arbitrary(model, false);
    for (int k = 0; k < depth; ++k)
      arbitrary.assume_safe();
    require(!arbitrary.failure(arbitrary.step(), false));
  }
  std::cout << "COMPLETE\n";
  return 0;
}
} // namespace

int main(int argc, char **argv) {
  try {
    require(argc == 4);
    std::ifstream file(argv[1]);
    return run(Circuit(file), argv[2], std::stoi(argv[3]));
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
