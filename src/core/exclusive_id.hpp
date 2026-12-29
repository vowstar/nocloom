#pragma once
#include "axi4_outlet.hpp"
#include "logic.hpp"

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace nocloom::detail {

// The transport source number includes a direction bit. The target monitor
// must see the same number on the read and the write of an exclusive pair.
inline ValueId exclusive_sequence(logic::Logic &l, const ExclusiveIdPlan &plan, ValueId source,
                                  std::optional<ValueId> id, ValueId user, unsigned direction,
                                  unsigned width) {
  const auto plain = [](const auto &s) { return s.flags.empty(); };
  const auto owner = [&](const ExclusiveIdPlan::Source &s) {
    if (plain(s))
      return id ? l.fit(*id, plan.owner_bits) : l.num(plan.owner_bits, 0);
    auto low = s.axid_bits ? std::optional{l.fit(*id, s.axid_bits)} : std::nullopt;
    for (auto flag : s.flags) {
      const auto bit = l.b.slice(user, flag, 1);
      low = low ? l.b.concat(bit, *low) : bit;
    }
    return l.fit(*low, plan.owner_bits);
  };
  const auto selected = [&](unsigned k) {
    return l.eq(source, 2 * plan.sources[k].index + direction);
  };
  std::optional<ValueId> low;
  if (plan.owner_bits) {
    const bool same = std::ranges::all_of(plan.sources, plain);
    low = owner(plan.sources.front());
    for (unsigned k = 1; !same && k < plan.sources.size(); ++k)
      low = l.pick(selected(k), owner(plan.sources[k]), *low);
  }
  if (plan.sources.size() == 1)
    return l.fit(*low, width);
  const auto high = width - plan.owner_bits;
  auto index = l.num(high, 0);
  for (unsigned k = 1; k < plan.sources.size(); ++k)
    index = l.pick(selected(k), l.num(high, k), index);
  return low ? l.b.concat(index, *low) : index;
}

// Entries of the tables below, selected by the high bits of the target ID.
inline unsigned exclusive_index_bits(const Axi4OutletProfile &p) {
  return std::min(4U, static_cast<unsigned>(p.exclusive_target.id_flags.size()));
}

inline ValueId exclusive_index(logic::Logic &l, const Axi4OutletProfile &p, ValueId port) {
  const auto bits = exclusive_index_bits(p);
  return l.b.slice(port, l.width(port) - bits, bits);
}

// A narrow port cannot represent every owner. Track the reader of each shared
// target ID. A collision in this bounded table can only lose a reservation.
// The complete tag is compared before allowing a write: the target ID with all
// owner flags, the initiator and the AxID. Owners of one initiator and AxID
// that differ in a flag keep separate entries.
// Acceptance records the owner and clears valid until every beat of the read
// returns EXOKAY from the target.
class ExclusiveReaders {
  struct Slot {
    ValueId valid, tag;
  };
  struct PendingStart {
    ValueId active, key, index;
  };
  logic::Logic &l;
  const Axi4OutletProfile &p;
  std::vector<Slot> slots;
  std::optional<PendingStart> started;

  ValueId tag(const logic::Fields &request, ValueId port) const {
    auto result = port;
    if (p.source_bits > 1)
      result = l.b.concat(result, l.b.slice(request.at("source"), 1, p.source_bits - 1));
    if (p.id_bits)
      result = l.b.concat(result, request.at("id"));
    return result;
  }

public:
  ExclusiveReaders(logic::Logic &logic, const Axi4OutletProfile &profile) : l(logic), p(profile) {
    const auto bits =
        axi4_outlet_id_bits(p) + (p.source_bits > 1 ? p.source_bits - 1 : 0) + p.id_bits;
    for (unsigned k = 0; k < (1U << exclusive_index_bits(p)); ++k) {
      const auto prefix = "exclusive.reader" + std::to_string(k);
      slots.push_back({l.state(prefix + ".valid", 1), l.state(prefix + ".tag", bits)});
    }
  }

  ValueId matches(const logic::Fields &w, ValueId port) const {
    const auto key = tag(w, port);
    const auto at = exclusive_index(l, p, port);
    auto found = l.bit(0);
    for (unsigned k = 0; k < slots.size(); ++k) {
      const auto &s = slots[k];
      found = l.either(found, l.both(l.eq(at, k), l.both(s.valid, l.same(s.tag, key))));
    }
    return found;
  }

  void start(const logic::Fields &r, ValueId port, ValueId accepted) {
    started =
        PendingStart{l.both(accepted, r.at("lock")), tag(r, port), exclusive_index(l, p, port)};
  }

  void commit(ValueId port, ValueId succeeded) {
    if (!started)
      throw std::logic_error("ExclusiveReaders::commit called before start");
    const auto at = exclusive_index(l, p, port);
    for (unsigned k = 0; k < slots.size(); ++k) {
      const auto &s = slots[k];
      const auto clear = l.both(started->active, l.eq(started->index, k));
      const auto validate = l.both(succeeded, l.eq(at, k));
      l.b.update(s.valid, l.b.select(clear, l.bit(0), l.either(validate, s.valid)));
      l.b.update(s.tag, l.b.select(clear, started->key, s.tag));
    }
  }
};

// Marks each entry whose exclusive write is at the target. A read of that
// entry waits, so the entry keeps its reader and a second write cannot start.
// One bit per entry is enough. The mark belongs to the entry, not to its reader.
class ExclusiveWrites {
  logic::Logic &l;
  const Axi4OutletProfile &p;
  std::vector<ValueId> pending;

public:
  ExclusiveWrites(logic::Logic &logic, const Axi4OutletProfile &profile) : l(logic), p(profile) {
    for (unsigned k = 0; k < (1U << exclusive_index_bits(p)); ++k)
      pending.push_back(l.state("exclusive.write" + std::to_string(k), 1));
  }

  ValueId blocks(ValueId port) const {
    const auto at = exclusive_index(l, p, port);
    auto found = l.bit(0);
    for (unsigned k = 0; k < pending.size(); ++k)
      found = l.either(found, l.both(l.eq(at, k), pending[k]));
    return found;
  }

  void update(ValueId issued, ValueId issued_port, ValueId answered, ValueId answered_port) {
    const auto start = exclusive_index(l, p, issued_port);
    const auto end = exclusive_index(l, p, answered_port);
    for (unsigned k = 0; k < pending.size(); ++k)
      l.b.update(pending[k], l.either(l.both(issued, l.eq(start, k)),
                                      l.both(pending[k], l.inv(l.both(answered, l.eq(end, k))))));
  }
};
} // namespace nocloom::detail
