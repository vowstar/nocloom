// The verify manifest: the netlist of a composed network split by lowering step.
#include "backends/verify_manifest.hpp"
#include <algorithm>
#include <iterator>
#include <nlohmann/json.hpp>
#include <set>

namespace nocloom::detail {
namespace {
// The values that value i reads: its operands, or the next value, clock and reset of a register.
std::vector<std::size_t> reads(const HardwareIR &ir, std::size_t i) {
  const auto &v = ir.values[i];
  std::vector<std::size_t> out;
  if (v.op == Op::State) {
    const auto &s = ir.states.at(v.state.index);
    out = {s.next.index, s.clock.index};
    if (s.reset)
      out.push_back(s.reset->signal.index);
  } else if (v.op != Op::Input && v.op != Op::Constant) {
    for (unsigned k = 0; k < operand_count(v.op); ++k)
      out.push_back(v.operands[k].index);
  }
  return out;
}
// The kind of a step: its innermost name up to the first '/', or glue outside every step.
std::string kind(const std::string &step) {
  if (step.empty())
    return "glue";
  const auto colon = step.rfind(':');
  const auto inner = colon == std::string::npos ? step : step.substr(colon + 1);
  return inner.substr(0, inner.find('/'));
}
// Bindings that only check the composition itself (cut/<name>/ir/...).
bool internal_binding(const std::string &name) {
  return name.starts_with("cut/") && name.find("/ir/") != std::string::npos;
}
} // namespace

std::string emit_verify_manifest(const ExchangeHardware &h) {
  using Json = nlohmann::json;
  const auto &ir = h.ir;
  const auto count = ir.emitted.value_or(ir.values.size());
  const auto emitted = [&](ValueId id) { return id.index < count; };
  const auto ref = [&](ValueId id) { return emitted(id) ? Json(id.index) : Json(nullptr); };
  const auto parts_of = ir.origins.size();
  std::vector<std::set<std::size_t>> registers(parts_of), inputs(parts_of), outputs(parts_of),
      clocks(parts_of), resets(parts_of);
  std::vector<bool> used(parts_of, false);
  for (std::size_t i = 0; i < count; ++i) {
    const auto part = ir.values[i].origin;
    used[part] = true;
    if (ir.values[i].op == Op::State) {
      const auto &s = ir.states.at(ir.values[i].state.index);
      registers[part].insert(i);
      clocks[part].insert(s.clock.index);
      if (s.reset)
        resets[part].insert(s.reset->signal.index);
    }
    for (const auto a : reads(ir, i))
      if (const auto owner = ir.values[a].origin; owner != part) {
        inputs[part].insert(a);
        outputs[owner].insert(a);
      }
  }
  Json ports = Json::array();
  for (std::size_t i = 0; i < count; ++i)
    if (ir.values[i].op == Op::Input) {
      const auto &port = ir.ports.at(ir.values[i].input_port.index);
      ports.push_back({{"name", port.name}, {"input", true}, {"width", port.width}, {"value", i}});
    }
  for (const auto &driver : ir.drivers) {
    const auto &port = ir.ports.at(driver.port.index);
    outputs[ir.values[driver.value.index].origin].insert(driver.value.index);
    ports.push_back({{"name", port.name},
                     {"input", false},
                     {"width", port.width},
                     {"value", driver.value.index}});
  }
  // Steps that added no emitted value are left out; parts are numbered in step order.
  std::vector<std::size_t> number(parts_of, 0);
  Json parts = Json::array();
  for (std::size_t p = 0; p < parts_of; ++p) {
    if (!used[p])
      continue;
    number[p] = parts.size();
    parts.push_back({{"step", ir.origins[p]},
                     {"kind", kind(ir.origins[p])},
                     {"registers", registers[p]},
                     {"clocks", clocks[p]},
                     {"resets", resets[p]},
                     {"inputs", inputs[p]},
                     {"outputs", outputs[p]}});
  }
  Json origins = Json::array();
  for (std::size_t i = 0; i < count; ++i)
    origins.push_back(number[ir.values[i].origin]);
  Json channels = Json::array();
  std::set<std::size_t> in_channels;
  for (const auto &c : h.channels) {
    if (!emitted(c.valid) || !emitted(c.ready))
      continue;
    Json fields = Json::array();
    for (std::size_t f = 0; f < c.data.size(); ++f) {
      fields.push_back(
          {{"name", c.fields.at(f)}, {"width", c.widths.at(f)}, {"value", ref(c.data[f])}});
      if (emitted(c.data[f]))
        in_channels.insert(c.data[f].index);
    }
    in_channels.insert({c.valid.index, c.ready.index});
    channels.push_back({{"name", c.name},
                        {"valid", c.valid.index},
                        {"ready", c.ready.index},
                        {"clock", ref(c.clock)},
                        {"reset", ref(c.reset)},
                        {"fields", fields}});
  }
  // Named internal values that no channel already names, directly or as the driver of a channel
  // wire (an OR with a zero constant).
  for (auto pending = std::vector(in_channels.begin(), in_channels.end()); !pending.empty();) {
    const auto &v = ir.values[pending.back()];
    pending.pop_back();
    const auto &zero = ir.values[v.operands[1].index];
    if (v.op == Op::BitOr && zero.op == Op::Constant && zero.literal == 0 &&
        in_channels.insert(v.operands[0].index).second)
      pending.push_back(v.operands[0].index);
  }
  Json signals = Json::object();
  for (const auto &[name, id] : h.bindings) {
    // The pool's named boundary can coincide with a pipe or a switch channel.
    const bool pool_boundary =
        (name.starts_with("burst_service/") && name.find("/pool_") != std::string::npos) ||
        (name.starts_with("source/") && name.find("/request.pool_") != std::string::npos);
    const bool shared_payload =
        name.starts_with("pipe/") && name.find("/shared_payload/") != std::string::npos;
    if (emitted(id) && !internal_binding(name) &&
        (pool_boundary || shared_payload || !in_channels.contains(id.index)))
      signals[name] = id.index;
  }
  const Json manifest = {{"format_version", 1},
                         {"module", ir.name},
                         {"netlist", ir.name + ".netlist.txt"},
                         {"map", ir.name + ".map.json"},
                         {"reset", ir.synchronous_reset ? "synchronous" : "asynchronous"},
                         {"ports", ports},
                         {"parts", parts},
                         {"origins", origins},
                         {"channels", channels},
                         {"signals", signals}};
  return manifest.dump(2) + "\n";
}
} // namespace nocloom::detail
