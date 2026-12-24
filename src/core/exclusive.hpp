#pragma once
#include <nocloom/definition.hpp>
#include <vector>

namespace nocloom::detail {
// Extra AHB5 pairing fields follow the named user flags, immediately
// below the existing presence bit, HPROT and HMASTER.
struct AhbExclusivePair {
  static constexpr unsigned control_bits = 5;              // HSIZE, HNONSEC and HBURST[0]
  static constexpr unsigned fixed_bits = control_bits + 8; // plus presence and HPROT
  unsigned offset = 0, bits = 0, address_bits = 0;
  bool operator==(const AhbExclusivePair &) const = default;
};

// Resolved exclusive access support of one target. Monitors and
// granule apply to ExclusiveAccess::Network; they are zero and one otherwise.
struct ExclusiveTarget {
  ExclusiveAccess mode = ExclusiveAccess::None;
  unsigned monitors = 0;
  unsigned granule = 1;
  // Bits of the network user field naming the owner, the low bit of the value first
  // (Target::exclusive_owner_flags). Empty uses the initiator and AxID in network mode.
  std::vector<unsigned> id_flags{};
  // Without id_flags in network mode: the HMASTER bits of the widest AHB5 source with exclusive
  // transfers that reaches the target, and where HMASTER sits in the network user field. An AHB5
  // source sends AxID zero and an AXI source HMASTER zero, so the owner is the initiator and
  // AxID | HMASTER.
  unsigned master_bits = 0, master_offset = 0;
  AhbExclusivePair ahb_pair{};
  bool operator==(const ExclusiveTarget &) const = default;
};
} // namespace nocloom::detail
