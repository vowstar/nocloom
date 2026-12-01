#pragma once

#include <cstdint>
#include <optional>

namespace nocloom::detail {

// Internal Weft atomic operation code width in bits (message.hpp point 22):
//   [0]   returns read data (AtomicLoad, AtomicSwap, AtomicCompare)
//   [1]   big-endian arithmetic (AtomicStore and AtomicLoad)
//   [5:2] operation code (AtomicOp)
inline constexpr unsigned atomic_code_bits = 6;

enum class AtomicOp : unsigned {
  None = 0,
  Add = 1,
  Set = 2,
  Clr = 3,
  Eor = 4,
  Umin = 5,
  Umax = 6,
  Smin = 7,
  Smax = 8,
  Swap = 9,
  CompareLow = 10,
  CompareHigh = 11,
};

inline constexpr unsigned atomic_code(AtomicOp op, bool big_endian, bool returns_data) {
  return (static_cast<unsigned>(op) << 2) | (big_endian ? 2U : 0U) | (returns_data ? 1U : 0U);
}

inline constexpr AtomicOp atomic_op(unsigned code) {
  return static_cast<AtomicOp>((code >> 2) & 0xFU);
}

inline constexpr bool atomic_returns_data(unsigned code) { return (code & 1U) != 0U; }

inline constexpr bool atomic_big_endian(unsigned code) { return (code & 2U) != 0U; }

inline constexpr bool atomic_is_alu(unsigned code) {
  const auto op = static_cast<unsigned>(atomic_op(code));
  return op >= static_cast<unsigned>(AtomicOp::Add) && op <= static_cast<unsigned>(AtomicOp::Smax);
}

inline constexpr bool atomic_is_compare(unsigned code) {
  const auto op = atomic_op(code);
  return op == AtomicOp::CompareLow || op == AtomicOp::CompareHigh;
}

// AXI5 AWATOP[5:0] transaction classes (AMBA AXI IHI 0022 Issue L, Table A6.8).
enum class AwatopClass : unsigned {
  None = 0,
  Store = 1,
  Load = 2,
  Swap = 3,
  Compare = 4,
  Reserved = 5,
};

inline constexpr AwatopClass awatop_class(unsigned awatop) {
  if (awatop > 0x3FU)
    return AwatopClass::Reserved;
  const unsigned top = (awatop >> 4) & 3U;
  if (top == 0U)
    return awatop == 0U ? AwatopClass::None : AwatopClass::Reserved;
  if (top == 1U)
    return AwatopClass::Store;
  if (top == 2U)
    return AwatopClass::Load;
  if (awatop == 0x30U)
    return AwatopClass::Swap;
  if (awatop == 0x31U)
    return AwatopClass::Compare;
  return AwatopClass::Reserved;
}

inline constexpr bool awatop_reserved(unsigned awatop) {
  return awatop_class(awatop) == AwatopClass::Reserved;
}

inline constexpr bool awatop_returns_data(unsigned awatop) {
  const auto cls = awatop_class(awatop);
  return cls == AwatopClass::Load || cls == AwatopClass::Swap || cls == AwatopClass::Compare;
}

// Maps an AXI5 AWATOP[2:0] arithmetic sub-operation (Table A6.9) to our internal AtomicOp.
inline constexpr AtomicOp awatop_alu_op(unsigned subop) {
  switch (subop & 7U) {
  case 0U:
    return AtomicOp::Add;
  case 1U:
    return AtomicOp::Clr;
  case 2U:
    return AtomicOp::Eor;
  case 3U:
    return AtomicOp::Set;
  case 4U:
    return AtomicOp::Smax;
  case 5U:
    return AtomicOp::Smin;
  case 6U:
    return AtomicOp::Umax;
  default:
    return AtomicOp::Umin;
  }
}

// Inverse of awatop_alu_op: maps an internal ALU AtomicOp back to AXI5 AWATOP[2:0].
inline constexpr std::optional<unsigned> atomic_op_to_awatop_subop(AtomicOp op) {
  switch (op) {
  case AtomicOp::Add:
    return 0U;
  case AtomicOp::Clr:
    return 1U;
  case AtomicOp::Eor:
    return 2U;
  case AtomicOp::Set:
    return 3U;
  case AtomicOp::Smax:
    return 4U;
  case AtomicOp::Smin:
    return 5U;
  case AtomicOp::Umax:
    return 6U;
  case AtomicOp::Umin:
    return 7U;
  default:
    return std::nullopt;
  }
}

// Translates a 6-bit AXI5 AWATOP value into the 6-bit internal Weft atomic code.
// Returns std::nullopt for reserved AWATOP encodings.
inline constexpr std::optional<unsigned> awatop_to_code(unsigned awatop,
                                                        bool compare_upper = false) {
  switch (awatop_class(awatop)) {
  case AwatopClass::None:
    return 0U;
  case AwatopClass::Store:
    return atomic_code(awatop_alu_op(awatop & 7U), ((awatop >> 3) & 1U) != 0U, false);
  case AwatopClass::Load:
    return atomic_code(awatop_alu_op(awatop & 7U), ((awatop >> 3) & 1U) != 0U, true);
  case AwatopClass::Swap:
    return atomic_code(AtomicOp::Swap, false, true);
  case AwatopClass::Compare:
    return atomic_code(compare_upper ? AtomicOp::CompareHigh : AtomicOp::CompareLow, false, true);
  case AwatopClass::Reserved:
    return std::nullopt;
  }
  return std::nullopt;
}

// Translates a 6-bit internal Weft atomic code back to a 6-bit AXI5 AWATOP value.
// Returns std::nullopt for unallocated internal codes.
inline constexpr std::optional<unsigned> code_to_awatop(unsigned code) {
  if (code > 0x3FU)
    return std::nullopt;
  if (code == 0U)
    return 0U;
  const auto op = atomic_op(code);
  const bool be = atomic_big_endian(code);
  const bool ret = atomic_returns_data(code);
  if (const auto subop = atomic_op_to_awatop_subop(op))
    return ((ret ? 2U : 1U) << 4) | ((be ? 1U : 0U) << 3) | *subop;
  if (op == AtomicOp::Swap && !be && ret)
    return 0x30U;
  if ((op == AtomicOp::CompareLow || op == AtomicOp::CompareHigh) && !be && ret)
    return 0x31U;
  return std::nullopt;
}

} // namespace nocloom::detail
