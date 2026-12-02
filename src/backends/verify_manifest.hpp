#pragma once
#include "core/exchange_composition.hpp"
#include <string>

namespace nocloom::detail {
// The verify manifest of a composed network (docs/netlist.md#verify-manifest): the ports, the
// lowering step of every netlist value, the registers, clocks, resets and boundary values of each
// step, the channels at step boundaries and named internal signals, as netlist value numbers.
std::string emit_verify_manifest(const ExchangeHardware &h);
} // namespace nocloom::detail
