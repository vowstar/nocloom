#include "axi4_outlet.hpp"
#include "beat_stage.hpp"
#include "ir_component.hpp"
#include "logic.hpp"
#include <algorithm>
#include <bit>
#include <string>
#include <vector>

namespace nocloom::detail {
unsigned axi4_target_id_slots(unsigned width, unsigned capacity) {
  const auto capacity_bits = static_cast<unsigned>(std::bit_width(capacity - 1));
  return width >= capacity_bits ? capacity : 1U << width;
}

unsigned axi4_target_id_payload_bits(unsigned width, unsigned capacity, unsigned key_bits) {
  return axi4_target_id_slots(width, capacity) * key_bits;
}

namespace {
using logic::Fields;
using logic::Logic;

struct IdPool {
  Logic &l;
  std::vector<ValueId> &wires;
  std::string stem;
  const unsigned capacity, width, key_bits;
  const bool two_part_b, target_persist;
  IdPool(Logic &logic, std::vector<ValueId> &placeholders, std::string direction,
         const Axi4OutletProfile &profile)
      : l(logic), wires(placeholders), stem(std::move(direction)),
        capacity(profile.max_outstanding), width(profile.pooled_id_bits),
        key_bits(axi4_outlet_id_bits(profile)),
        two_part_b(profile.two_part_b && !profile.read_only),
        target_persist(profile.axi5_ports.write_cmo && profile.axi5_ports.persist_cmo &&
                       !profile.read_only) {}
  struct Return {
    ValueId valid, transfer, id, last, bcomp, btagmatch;
  };
  Return response_stage(const Fields &pins, const Fields &internal, const std::string &response);
  void connect(const Fields &pins, const Fields &internal, const std::string &address,
               const std::string &response, bool read,
               std::optional<ValueId> b_complete = std::nullopt,
               std::optional<ValueId> b_complete_id = std::nullopt);
  ValueId placeholder(unsigned bits) { return wires.emplace_back(l.num(bits, 0)); }
  // The zero is added before the placeholder is rewritten: a new value may move the value list.
  void drive(ValueId into, ValueId value) {
    const auto bits = l.width(into);
    const auto zero = l.num(bits, 0);
    l.b.ir.values.at(into.index) = {bits, Op::BitOr, {value, zero, {}}};
  }
};

// Whether the stage is connected: every placeholder (wires) is driven, and every register that
// the pool and its return stages declare (stems) is read by an output port, directly or through
// the next value of a register that one reads. A lost drive leaves its placeholder a constant and
// the register behind it unread.
bool connected(const Logic &l, const std::vector<ValueId> &wires,
               const std::vector<std::string> &stems) {
  const auto &ir = l.b.ir;
  if (std::ranges::any_of(
          wires, [&](ValueId wire) { return ir.values.at(wire.index).op == Op::Constant; }))
    return false;
  std::vector<bool> read(ir.values.size());
  std::vector<std::size_t> todo(ir.drivers.size());
  std::ranges::transform(ir.drivers, todo.begin(),
                         [](const Driver &driver) { return driver.value.index; });
  while (!todo.empty()) {
    const auto at = todo.back();
    todo.pop_back();
    if (read[at])
      continue;
    read[at] = true;
    const auto &v = ir.values[at];
    if (v.op == Op::State)
      todo.push_back(ir.states.at(v.state.index).next.index);
    else
      for (unsigned k = 0; k < operand_count(v.op); ++k)
        todo.push_back(v.operands[k].index);
  }
  return std::ranges::none_of(l.bindings, [&](const auto &binding) {
    const auto &[name, value] = binding;
    return ir.values.at(value.index).op == Op::State && !read[value.index] &&
           std::ranges::any_of(stems, [&](const auto &stem) { return name.starts_with(stem); });
  });
}

IdPool::Return IdPool::response_stage(const Fields &pins, const Fields &internal,
                                      const std::string &response) {
  const auto name = stem + ".id_return.";
  const auto full = l.state(name + "full", 1), spare = l.state(name + "spare", 1);
  const auto room = l.active(l.inv(spare));
  const auto take = l.both(room, pins.at(response + "valid"));
  const auto pop = placeholder(1);
  const auto stage = beat_stage::stage(l, full, spare, take, pop);
  ValueId returned{}, last{}, bcomp{}, btagmatch{};
  for (const auto &[signal, pin] : pins) {
    if (!signal.starts_with(response) || signal == response + "valid" ||
        signal == response + "loop" || signal == response + "idunq")
      continue;
    const auto saved = beat_stage::staged(l, stage, name + signal, name + "spare_" + signal, pin);
    if (signal == response + "id")
      returned = saved;
    else
      drive(internal.at(signal), saved);
    if (signal == "rlast")
      last = saved;
    if (signal == "bcomp")
      bcomp = saved;
    if (signal == "btagmatch")
      btagmatch = saved;
  }
  l.out("axi", response + "ready", room);
  return {full, pop, returned, last, bcomp, btagmatch};
}

void IdPool::connect(const Fields &pins, const Fields &internal, const std::string &address,
                     const std::string &response, bool read, std::optional<ValueId> b_complete,
                     std::optional<ValueId> b_complete_id) {
  const auto slots = axi4_target_id_slots(width, capacity);
  const auto index_bits = std::bit_width(slots - 1);
  const bool persist_write = !read && two_part_b && target_persist;
  const bool two_part_write = !read && two_part_b && !target_persist;
  const auto count_bits = std::bit_width(two_part_write ? 2 * capacity : capacity);
  const auto key = internal.at(address + "id");
  const auto incoming = response_stage(pins, internal, response);
  std::vector<ValueId> counts, keys, indices, match, free, owner;
  for (unsigned k = 0; k < slots; ++k) {
    const auto name = stem + ".id_pool" + std::to_string(k);
    counts.push_back(l.state(name + ".count", count_bits));
    keys.push_back(l.state(name + ".key", key_bits));
    indices.push_back(l.num(index_bits, k));
    free.push_back(l.eq(counts.back(), 0));
    match.push_back(l.both(l.inv(free.back()), l.same(key, keys.back())));
    owner.push_back(l.both(l.inv(free.back()), l.eq(incoming.id, k)));
  }
  const auto available = l.either(l.any(match), l.any(free));
  const auto held = l.state(stem + ".id_pool_held", 1);
  const auto chosen = l.first_hit(match, indices, l.first_hit(free, indices, l.num(index_bits, 0)));
  const auto hold_index = l.state(stem + ".id_pool_index", index_bits);
  const auto selected = l.pick(held, hold_index, chosen);
  const auto offer = l.either(held, available);
  const auto valid = l.both(internal.at(address + "valid"), offer);
  const auto ready = pins.at(address + "ready");
  const auto take = l.both(valid, ready);
  const auto wait = l.both(valid, l.inv(ready));
  l.b.update(held, wait);
  l.b.update(hold_index, l.pick(l.both(wait, l.inv(held)), chosen, hold_index));
  drive(internal.at(address + "ready"), l.both(offer, ready));
  l.out("axi", address + "valid", valid);
  l.out("axi", address + "id", l.fit(selected, width));

  const auto owned = l.any(owner);
  const auto response_valid = l.both(owned, incoming.valid);
  const auto response_ready = internal.at(response + "ready");
  const auto transfer = l.both(response_valid, response_ready);
  drive(incoming.transfer, transfer);
  const auto done = read ? l.both(transfer, incoming.last) : transfer;
  drive(internal.at(response + "valid"), response_valid);
  drive(internal.at(response + "id"), l.first_hit(owner, keys, l.num(key_bits, 0)));
  const auto combined_b =
      two_part_write ? l.both(incoming.bcomp, l.inv(l.eq(incoming.btagmatch, 1))) : ValueId{};
  for (unsigned k = 0; k < slots; ++k) {
    const auto add = l.both(take, l.eq(selected, k));
    const auto sub =
        persist_write ? l.both(*b_complete, l.both(l.inv(free[k]), l.same(*b_complete_id, keys[k])))
                      : l.both(done, owner[k]);
    if (two_part_write) {
      const auto delta_add = l.pick(add, l.num(count_bits, 2), l.num(count_bits, 0));
      const auto delta_sub =
          l.pick(sub, l.pick(combined_b, l.num(count_bits, 2), l.num(count_bits, 1)),
                 l.num(count_bits, 0));
      l.b.update(counts[k], l.minus(l.plus(counts[k], delta_add), delta_sub));
    } else {
      l.b.update(counts[k], l.pick(l.same(add, sub), counts[k],
                                   l.pick(add, l.inc(counts[k]), l.dec(counts[k]))));
    }
    l.b.update(keys[k], l.pick(l.both(add, free[k]), key, keys[k]));
  }
}
} // namespace

Result<NodeHardware> lower_axi4_target_id_pool(const NodeHardware &outlet,
                                               const Axi4OutletProfile &p) {
  Logic l;
  IrComponent component(l.b, outlet.ir);
  Fields pins, internal;
  std::vector<ValueId> wires;
  for (const auto &value : outlet.ir.values) {
    if (value.op != Op::Input)
      continue;
    const auto &port = outlet.ir.ports.at(value.input_port.index);
    const auto &name = port.signal;
    ValueId replacement;
    if (port.endpoint.starts_with("domain:")) {
      replacement = name == "clock" ? l.clock : l.reset;
    } else {
      const bool axi = port.endpoint == "axi";
      const bool id = axi && (name == "bid" || name == "rid");
      replacement = l.b.input(port.name, id ? p.pooled_id_bits : port.width, port.endpoint, name);
      if (axi) {
        pins[name] = replacement;
        const bool returned = (name.starts_with("b") || name.starts_with("r")) &&
                              !name.ends_with("loop") && !name.ends_with("idunq");
        if (returned || name == "awready" || name == "arready")
          replacement = internal[name] = wires.emplace_back(l.num(port.width, 0));
      }
    }
    component.replace(ValueId{static_cast<std::size_t>(&value - outlet.ir.values.data())},
                      replacement);
  }
  for (const auto &driver : outlet.ir.drivers) {
    const auto &port = outlet.ir.ports.at(driver.port.index);
    const auto &name = port.signal;
    const auto value = component.get(driver.value);
    if (port.endpoint == "axi" && (name == "awid" || name == "arid" || name == "awvalid" ||
                                   name == "arvalid" || name == "bready" || name == "rready"))
      internal[name] = value;
    else
      l.b.output(port.name, value, port.endpoint, name);
  }
  for (const auto &[name, value] : outlet.bindings)
    l.bind(name, component.get(value));
  component.finish();
  std::vector<std::string> stems;
  if (internal.contains("awid")) {
    const auto b_comp = outlet.bindings.contains("w.b_complete")
                            ? std::optional{component.get(outlet.bindings.at("w.b_complete"))}
                            : std::nullopt;
    const auto b_comp_id = outlet.bindings.contains("w.b_complete_id")
                               ? std::optional{component.get(outlet.bindings.at("w.b_complete_id"))}
                               : std::nullopt;
    IdPool{l, wires, "w", p}.connect(pins, internal, "aw", "b", false, b_comp, b_comp_id);
    stems.insert(stems.end(), {"w.id_return.", "w.id_pool"});
  }
  if (internal.contains("arid")) {
    IdPool{l, wires, "r", p}.connect(pins, internal, "ar", "r", true);
    stems.insert(stems.end(), {"r.id_return.", "r.id_pool"});
  }
  if (!connected(l, wires, stems))
    return Result<NodeHardware>::failure({{"NCL_INTERNAL_IR",
                                           outlet.ir.name,
                                           "A pooled ID stage left a signal or a register "
                                           "unconnected",
                                           {},
                                           {}}});
  return l.finish_wired(outlet.ir.name);
}
} // namespace nocloom::detail
