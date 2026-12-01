#pragma once
#include "logic.hpp"
#include <array>
#include <bit>
#include <vector>

// Shareable transactions of AXI5 and ACE5-Lite ports (IHI 0022 Issue L, A7 and A8;
// docs/ace5-lite.md).
namespace nocloom::detail::shareable {
// The AxDOMAIN of a request without AxDOMAIN signals, from its AxCACHE (A8.3.4): System for a
// Device or Non-cacheable request (AxCACHE[3:2] zero), Non-shareable for a Cacheable one.
inline ValueId default_domain(logic::Logic &l, ValueId cache) {
  const auto system = l.eq(l.b.slice(cache, 2, 2), 0);
  return l.b.concat(system, system);
}
// Whether AxDOMAIN is Shareable: 0b01 or 0b10 (table A8.5).
inline ValueId shareable(logic::Logic &l, ValueId domain) {
  return l.inv(l.same(l.b.slice(domain, 0, 1), l.b.slice(domain, 1, 1)));
}
constexpr unsigned line_bytes = 64;
constexpr unsigned line_size(unsigned bytes) {
  return std::countr_zero(std::min(bytes, line_bytes));
}
constexpr unsigned line_length(unsigned bytes) {
  return line_bytes / std::min(bytes, line_bytes) - 1;
}
inline ValueId line_base(logic::Logic &l, ValueId address) {
  const auto bits = l.width(address);
  const unsigned low = std::min(bits, line_size(line_bytes));
  return low == bits ? l.num(bits, 0)
                     : l.b.concat(l.b.slice(address, low, bits - low), l.num(low, 0));
}
// Whether a burst on a port of `bytes` bytes is one Regular 64-byte cache line by its length and
// size (A3.1.8, A8.2): full-width beats, or one beat of 64 bytes on a wider port.
inline ValueId line_shape(logic::Logic &l, ValueId len, ValueId size, unsigned bytes) {
  const auto word = static_cast<unsigned>(std::countr_zero(bytes));
  if (bytes <= line_bytes) {
    // A length field too narrow for the beats of a line never holds one.
    const unsigned beats = line_bytes / bytes;
    if (static_cast<unsigned>(std::bit_width(beats - 1)) > l.width(len))
      return l.bit(0);
    return l.both(l.eq(size, word), l.eq(len, beats - 1));
  }
  return l.both(l.eq(size, std::countr_zero(line_bytes)), l.eq(len, 0));
}
// Whether a request is one Regular line from an address aligned to the line. An initiator passes
// the WriteUniqueFull opcode only for this shape. A FIXED burst never gets here: a Shareable
// request is not FIXED (A8.3.3).
inline ValueId source_line(logic::Logic &l, ValueId address, ValueId len, ValueId size,
                           unsigned bytes) {
  const unsigned low =
      std::min(l.width(address), static_cast<unsigned>(std::countr_zero(line_bytes)));
  return l.both(line_shape(l, len, size, bytes), l.eq(l.b.slice(address, 0, low), 0));
}

// Issue L A3.1.8 and A9.3: INCR starts at the line base. WRAP starts on any beat
// in the line and has at least two beats (A3.1.5).
inline ValueId cmo_line(logic::Logic &l, ValueId address, ValueId len, ValueId size, ValueId burst,
                        unsigned bytes) {
  const auto aligned = [&](unsigned width) {
    return l.eq(l.b.slice(address, 0, std::min(l.width(address), width)), 0);
  };
  const auto incr = l.both(l.eq(burst, 1), aligned(line_size(line_bytes)));
  const auto wrap =
      bytes < line_bytes ? l.both(l.eq(burst, 2), aligned(line_size(bytes))) : l.bit(0);
  return l.both(line_shape(l, len, size, bytes), l.either(incr, wrap));
}

// Zero is a data read. Codes 1..3 encode ARSNOOP 8, 9 and 13 (A9.7); with persist, code 4 encodes
// ARSNOOP 10 (CleanSharedPersist).
inline ValueId cmo_code(logic::Logic &l, ValueId opcode, bool persist = false) {
  const auto invalid = l.eq(opcode, 13);
  const auto low =
      l.b.concat(l.either(l.eq(opcode, 9), invalid), l.either(l.eq(opcode, 8), invalid));
  if (!persist)
    return low;
  const auto csp = l.eq(opcode, 10);
  return l.b.concat(csp, l.pick(csp, l.num(2, 0), low));
}
inline ValueId cmo_opcode(logic::Logic &l, ValueId code) {
  if (l.width(code) <= 2) {
    const auto valid = l.inv(l.eq(code, 0));
    const auto make_invalid = l.eq(code, 3);
    const auto invalidate = l.b.slice(code, 1, 1);
    return l.b.concat(valid, l.b.concat(make_invalid, l.b.concat(l.bit(0), invalidate)));
  }
  const auto low = l.b.slice(code, 0, 2);
  const auto valid = l.inv(l.eq(low, 0));
  const auto make_invalid = l.eq(low, 3);
  const auto invalidate = l.b.slice(low, 1, 1);
  auto out = l.b.concat(valid, l.b.concat(make_invalid, l.b.concat(l.bit(0), invalidate)));
  out = l.pick(l.eq(code, 4), l.num(4, 10), out);
  return out;
}
// Whether a request opcode field equals `code`, returning 0 when the field is narrower than `code`.
inline ValueId eq_op(logic::Logic &l, ValueId field, unsigned code) {
  return l.width(field) < static_cast<unsigned>(std::bit_width(code)) ? l.bit(0)
                                                                      : l.eq(field, code);
}
// Whether a read_op code (Axi5Attributes::cmo) is a dataless read CMO (codes 1..4).
// For two-bit fields this keeps the exact `code != 0` check of two-bit read CMOs.
inline ValueId is_read_cmo(logic::Logic &l, ValueId code) {
  const auto w = l.width(code);
  const auto nz = l.inv(l.eq(code, 0));
  return w <= 2 ? nz : l.both(nz, l.below(code, l.num(w, 5)));
}
// Whether a burst of INCR or WRAP stays within one 64-byte cache line (size <= 64 bytes and
// total span does not cross a 64-byte boundary).
inline ValueId inside_one_line(logic::Logic &l, ValueId address, ValueId len, ValueId size,
                               ValueId burst, unsigned bytes) {
  const unsigned max_s = static_cast<unsigned>(std::countr_zero(bytes));
  const auto size_ok =
      bytes <= line_bytes
          ? l.bit(1)
          : l.below(size, l.num(3, static_cast<unsigned>(std::countr_zero(line_bytes)) + 1));
  const auto len_ext = l.zext(len, 14);
  std::array<ValueId, 8> spans{};
  spans[0] = len_ext;
  for (unsigned k = 1; k < 8; ++k) {
    const unsigned n = std::min(k, std::min(max_s, 6U));
    spans[k] = l.b.concat(l.b.slice(len_ext, 0, 14 - n), l.num(n, 0));
  }
  auto span = spans[7];
  for (unsigned k = 7; k-- > 0;)
    span = l.b.select(l.eq(size, k), spans[k], span);
  const auto size_mask =
      l.per_size(size, std::min(max_s, 6U), [&](unsigned n) { return l.num(6, (1U << n) - 1); });
  const auto addr_low = l.b.slice(address, 0, std::min(l.width(address), 6U));
  const auto addr6 = l.width(address) < 6 ? l.zext(addr_low, 6) : addr_low;
  const auto base_off = l.pick(l.eq(burst, 2), size_mask, l.either(addr6, size_mask));
  const auto reach = l.plus(l.zext(base_off, 14), span);
  return l.both(size_ok, l.eq(l.b.slice(reach, 6, 8), 0));
}
} // namespace nocloom::detail::shareable
