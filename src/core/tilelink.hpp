#pragma once
#include "ahb_outlet.hpp"
#include "axi4_initiator.hpp"
#include "logic.hpp"

namespace nocloom::detail {
// Byte lanes of an aligned transfer on an eight-byte TileLink beat.
ValueId tilelink_mask64(logic::Logic &logic, ValueId address, ValueId size);

// Single-beat channel adaptation onto the AXI initiator kernel.
class TileLinkIngress {
public:
  TileLinkIngress(logic::Logic &logic, const Axi4InitiatorProfile &profile);
  logic::Fields inputs;
  void response_ready(const logic::Fields &outputs);
  void finish(const logic::Fields &outputs);

private:
  logic::Logic &l;
  const Axi4InitiatorProfile &p;
  const unsigned word_size;
  logic::Fields a, held;
  ValueId pending, aw, w, ar, full, turn, drain, local, local_left;
  ValueId ready, take, first, free_slot, d_take, local_response;
  logic::Fields d;
  struct Slot {
    ValueId busy, source, size;
  };
  std::vector<Slot> slots;
  ValueId select_size(ValueId source);
  void request();
  void response(const logic::Fields &outputs);
};
Result<NodeHardware> lower_tilelink_outlet(const BurstOutletProfile &profile, unsigned source_bits,
                                           unsigned size_bits, unsigned sink_bits);
std::vector<Diagnostic> check_tilelink(const Definition &definition);
} // namespace nocloom::detail
