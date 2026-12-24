#pragma once
#include "exclusive.hpp"
#include "logic.hpp"

namespace nocloom::detail {
// Exclusive access monitor of a target outlet (exclusive: network, AXI
// A7.2.3). It sits where every access to the target passes, so it observes
// every write the target receives.
//
// A reservation records the owner of an exclusive read and its region: the access rounded out
// to the granule, base aligned to its size. The owner is the initiator and AxID (an AHB5 source:
// its HMASTER) or the value of its selected user flags. One key holds one
// reservation: a new exclusive read of the key replaces it (A7.2.1). A full
// table replaces the slot a free-running 5-bit LFSR selects, so two keys that
// keep evicting each other do not lock into one order.
//
// Events, decided at a packet head (descriptor capture):
// - exclusive read: replaces the key's reservation with the new region,
//   whatever the read answers, unless a write that reaches the target is in
//   flight over it (from its descriptor capture until its response leaves
//   the outlet; a failed exclusive write or a write answered locally does
//   not count), in which case the read still answers EXOKAY but leaves the
//   monitor unchanged: it records nothing, so the following exclusive write
//   fails, and the key keeps its earlier reservation;
// - exclusive write: succeeds when the key holds a reservation of exactly its
//   region; a success reaches the target, a failure does not;
// - any write that reaches the target (a normal write or a successful
//   exclusive write): drops every reservation its range overlaps, its own
//   included.
// The common reset drops every reservation.
struct ExclusiveMonitorProfile {
  unsigned monitors = 1;      // 1..16
  unsigned granule = 1;       // bytes, power of two 1..128
  unsigned address_bits = 32; // transport address width
  // Bits of the user field forming the key, the low bit of the key first.
  std::vector<unsigned> key_flags{};
  // With no flags, use the packet source code without its direction bit and the packet AxID,
  // OR the HMASTER of master_bits at master_offset in the user field (ExclusiveTarget).
  unsigned source_bits = 0;
  unsigned id_bits = 0;
  unsigned master_bits = 0, master_offset = 0;
  AhbExclusivePair ahb_pair{};
  unsigned key_bits() const { return owner_bits() + ahb_pair.bits + ahb_pair.address_bits; }
  unsigned owner_bits() const {
    return key_flags.empty() ? (source_bits ? source_bits - 1 : 0) + std::max(id_bits, master_bits)
                             : static_cast<unsigned>(key_flags.size());
  }
};
// The monitor of a target's network exclusive support over packets of these fields.
inline ExclusiveMonitorProfile monitor_profile(const ExclusiveTarget &x, unsigned address_bits,
                                               unsigned source_bits, unsigned id_bits) {
  ExclusiveMonitorProfile p{x.monitors, x.granule, address_bits, x.id_flags, source_bits, id_bits};
  if (x.id_flags.empty()) {
    p.master_bits = x.master_bits;
    p.master_offset = x.master_offset;
  }
  p.ahb_pair = x.ahb_pair;
  return p;
}
// The byte range [low, high) of a packet from its descriptor fields address
// (its first beat container base), length, size and burst: the WRAP
// container, the FIXED beat, or the INCR span. One bit wider than the
// address so the top of the space does not wrap.
struct ExclusiveRange {
  ValueId low, high;
};
ExclusiveRange packet_range(logic::Logic &l, ValueId address, ValueId length, ValueId size,
                            ValueId burst);

class ExclusiveMonitor {
public:
  ExclusiveMonitor(logic::Logic &l, std::string prefix, const ExclusiveMonitorProfile &p);
  // An exclusive write compares the whole key. Reads replace by owner alone.
  ValueId key(const std::map<std::string, ValueId> &request) const;
  // An exclusive access's region (base, log2 bytes) from its descriptor.
  std::pair<ValueId, ValueId> region(ValueId address, ValueId length, ValueId size) const;
  // True when the owner holds a reservation of exactly this region.
  ValueId holds(ValueId owner, std::pair<ValueId, ValueId> bounds) const;
  // True when [low, high) overlaps the region.
  ValueId overlaps(ExclusiveRange range, std::pair<ValueId, ValueId> bounds) const;
  // Applies one cycle's events: an exclusive read that records its key's
  // reservation at its request (record), whatever it answers, and a write
  // that drops every reservation its range overlaps. A recorded slot keeps
  // its new reservation over a drop.
  void update(ValueId record, ValueId read_key, std::pair<ValueId, ValueId> read_region,
              ValueId write, ExclusiveRange write_range);
  // Every state word of the monitor, for the outlet's storage records.
  static std::vector<std::string> state_names(const std::string &prefix,
                                              const ExclusiveMonitorProfile &p);

private:
  ValueId owner_key(const std::map<std::string, ValueId> &request) const;
  logic::Logic &l_;
  std::string prefix_;
  ExclusiveMonitorProfile p_;
  unsigned key_bits_ = 0;
  struct Slot {
    ValueId valid, key, base, log;
  };
  std::vector<Slot> slots_;
  ValueId lfsr_;
};
} // namespace nocloom::detail
