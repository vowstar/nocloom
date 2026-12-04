#pragma once

#include "axi4_outlet.hpp"

namespace nocloom::detail {

// Lower a shared AXI4 or AXI3 row table, or separate read and write tables for a split.
// Read-capable outlets share two response words across their reads.
Result<NodeHardware> lower_axi4_compact_outlet(const Axi4OutletProfile &profile,
                                               unsigned address_bits, unsigned sizes);

// Exact (write, read) payload state bit counts of the compact outlet for plan obligation checks.
std::pair<unsigned, unsigned>
axi4_compact_outlet_outstanding_bits(const Axi4OutletProfile &profile);

} // namespace nocloom::detail
