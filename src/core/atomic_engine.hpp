#pragma once
#include "axi4_outlet.hpp"
#include "hardware.hpp"
#include "logic.hpp"
#include "nocloom/result.hpp"
#include <string>

namespace nocloom::detail {

struct AtomicAluResult {
  // 128-bit computed write value, split into low and high 64-bit halves (lane-0 aligned).
  ValueId result_lo, result_hi;
  // 1-bit: 1 unless AtomicCompare does not match.
  ValueId do_write;
};

// Pure combinational atomic ALU (AMBA AXI5 A6.4.6 Table A6.6, Swap, and Compare).
// old_lo/old_hi: 128-bit memory bytes [0..15] from the operand address upward.
// arg_lo0/arg_lo1: 128-bit first-sent container half (operand for Store/Load/Swap; Compare for
//                  CompareLow; Swap for CompareHigh).
// arg_hi0/arg_hi1: 128-bit second-sent container half (Swap for CompareLow; Compare for
//                  CompareHigh).
// op4: 4-bit AtomicOp (1..11); be: 1-bit big-endian arithmetic flag; op_size: 3-bit log2(op_bytes)
//      in 0..4 (1, 2, 4, 8 or 16 bytes).
AtomicAluResult build_atomic_alu(logic::Logic &l, ValueId op4, ValueId be, ValueId op_size,
                                 ValueId old_lo, ValueId old_hi, ValueId arg_lo0, ValueId arg_lo1,
                                 ValueId arg_hi0, ValueId arg_hi1);

// Standalone combinational module wrapping build_atomic_alu for unit and formal verification.
Result<NodeHardware> lower_atomic_alu_module(const std::string &name = "nocloom_atomic_alu");

// Payload register bits added to an AXI4 outlet write engine when wrapped by lower_atomic_engine.
unsigned atomic_engine_payload_bits(const Axi4OutletProfile &p);

// Wrap a plain (non-atomic) AXI4 outlet on its Weft side with the atomic: network read-modify-write
// engine (hold, drain, read, compute, write, answer, release).
Result<NodeHardware> lower_atomic_engine(const NodeHardware &outlet, const Axi4OutletProfile &p);

} // namespace nocloom::detail
