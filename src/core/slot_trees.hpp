#pragma once

#include "logic.hpp"
#include <algorithm>
#include <bit>
#include <optional>
#include <span>
#include <utility>
#include <vector>

// Logarithmic-depth combinational trees for compact target context tables:
// balanced popcount trees, grouped-by-8 dual allocators, one-hot index encoders,
// one-hot and indexed selectors, and borrow-enable decrements.
namespace nocloom::detail::slot_trees {

// Count the high bits in `bits` with a balanced adder tree, returning a `width`-bit value.
inline ValueId popcount(logic::Logic &l, std::span<const ValueId> bits, unsigned width) {
  if (bits.empty())
    return l.num(width, 0);
  if (bits.size() == 1)
    return l.fit(bits[0], width);
  std::vector<ValueId> cur(bits.begin(), bits.end());
  unsigned cur_width = 1;
  while (cur.size() > 1) {
    const unsigned next_width = std::min(width, cur_width + 1);
    std::vector<ValueId> next;
    next.reserve((cur.size() + 1) / 2);
    for (std::size_t i = 0; i + 1 < cur.size(); i += 2)
      next.push_back(l.plus(l.fit(cur[i], next_width), l.fit(cur[i + 1], next_width)));
    if (cur.size() & 1U)
      next.push_back(l.fit(cur.back(), next_width));
    cur = std::move(next);
    cur_width = next_width;
  }
  return l.fit(cur.front(), width);
}

// Binary index of the unique high bit in an at-most-one-hot vector (zero when none is set).
inline ValueId one_hot_index(logic::Logic &l, std::span<const ValueId> hits, unsigned width) {
  ValueId out = l.bit(0);
  for (unsigned bit = 0; bit < width; ++bit) {
    std::vector<ValueId> group;
    for (std::size_t k = 0; k < hits.size(); ++k)
      if ((k >> bit) & 1U)
        group.push_back(hits[k]);
    const auto bit_val = l.any(group);
    out = bit ? l.b.concat(bit_val, out) : bit_val;
  }
  return out;
}

// Two-level factored one-hot decoder gated by `enable` (low 3 bits x high groups).
inline std::vector<ValueId> decode_one_hot_factored(logic::Logic &l, ValueId index,
                                                    std::size_t count, ValueId enable) {
  const unsigned w = l.width(index);
  if (count <= 8 || w <= 3) {
    std::vector<ValueId> sel;
    sel.reserve(count);
    for (std::size_t k = 0; k < count; ++k)
      sel.push_back(l.both(enable, l.eq(index, k)));
    return sel;
  }
  const auto lo = l.b.slice(index, 0, 3);
  const auto hi = l.b.slice(index, 3, w - 3);
  std::vector<ValueId> lo_dec(8);
  for (unsigned b = 0; b < 8; ++b)
    lo_dec[b] = l.eq(lo, b);
  const std::size_t groups = (count + 7) / 8;
  std::vector<ValueId> hi_dec(groups);
  for (std::size_t g = 0; g < groups; ++g)
    hi_dec[g] = l.both(enable, l.eq(hi, g));
  std::vector<ValueId> sel;
  sel.reserve(count);
  for (std::size_t k = 0; k < count; ++k)
    sel.push_back(l.both(hi_dec[k >> 3], lo_dec[k & 7U]));
  return sel;
}

// Select from `values` using a pre-decoded one-hot mask with a balanced AND-OR tree.
inline ValueId select_one_hot(logic::Logic &l, std::span<const ValueId> values,
                              std::span<const ValueId> one_hot) {
  if (values.size() == 1)
    return values.front();
  const auto zero_val = l.num(l.width(values.front()), 0);
  std::vector<ValueId> terms;
  terms.reserve(values.size());
  for (std::size_t k = 0; k < values.size(); ++k)
    terms.push_back(l.pick(one_hot[k], values[k], zero_val));
  const auto result = l.any(terms);
  return l.global_addresses.contains(values.front().index) ? l.global(result) : result;
}

// Select `values[index]` via `Logic::by_index` (balanced mux tree, padded to a power of two).
inline ValueId select_by_index(logic::Logic &l, std::span<const ValueId> values, ValueId index) {
  if (values.size() == 1)
    return values.front();
  std::vector<ValueId> arms(values.begin(), values.end());
  const auto padded = std::bit_ceil(arms.size());
  if (arms.size() < padded)
    arms.resize(padded, values.back());
  const auto result = l.by_index(index, arms);
  return l.global_addresses.contains(values.front().index) ? l.global(result) : result;
}

// Two-level grouped-by-8 one-hot masks for the lowest and highest set bits in `flags`.
// When at least two bits are set, `first_mask` and `last_mask` pick two distinct positions even
// inside the same 8-slot group; when exactly one bit is set, both masks pick that bit.
struct DualMask {
  std::vector<ValueId> first_mask;
  std::vector<ValueId> last_mask;
  ValueId any{};
};

inline DualMask dual_free_masks(logic::Logic &l, std::span<const ValueId> flags) {
  const std::size_t n = flags.size();
  constexpr std::size_t group_size = 8;
  const std::size_t groups = (n + group_size - 1) / group_size;
  std::vector<ValueId> group_any;
  group_any.reserve(groups);
  for (std::size_t g = 0; g < groups; ++g) {
    const auto lo = g * group_size;
    const auto len = std::min(group_size, n - lo);
    group_any.push_back(l.any(flags.subspan(lo, len)));
  }
  DualMask out;
  out.first_mask.resize(n);
  out.last_mask.resize(n);
  out.any = l.any(group_any);
  for (std::size_t g = 0; g < groups; ++g) {
    const auto lo = g * group_size;
    const auto hi = std::min(lo + group_size, n);
    std::vector<ValueId> older_groups(group_any.begin(), group_any.begin() + static_cast<long>(g));
    std::vector<ValueId> younger_groups(group_any.begin() + static_cast<long>(g + 1),
                                        group_any.end());
    const auto older = older_groups.empty() ? l.bit(0) : l.any(older_groups);
    const auto younger = younger_groups.empty() ? l.bit(0) : l.any(younger_groups);
    for (std::size_t k = lo; k < hi; ++k) {
      const auto lower = k > lo ? l.any(flags.subspan(lo, k - lo)) : l.bit(0);
      const auto upper = k + 1 < hi ? l.any(flags.subspan(k + 1, hi - (k + 1))) : l.bit(0);
      out.first_mask[k] = l.both(flags[k], l.inv(l.either(older, lower)));
      out.last_mask[k] = l.both(flags[k], l.inv(l.either(younger, upper)));
    }
  }
  return out;
}

// One-hot mask of the lowest set bit in `flags`, grouped by 8.
inline std::vector<ValueId> first_mask_two_level(logic::Logic &l, std::span<const ValueId> flags) {
  const std::size_t n = flags.size();
  constexpr std::size_t group_size = 8;
  const std::size_t groups = (n + group_size - 1) / group_size;
  std::vector<ValueId> group_any;
  group_any.reserve(groups);
  for (std::size_t g = 0; g < groups; ++g) {
    const auto lo = g * group_size;
    const auto len = std::min(group_size, n - lo);
    group_any.push_back(l.any(flags.subspan(lo, len)));
  }
  std::vector<ValueId> mask(n);
  for (std::size_t g = 0; g < groups; ++g) {
    const auto lo = g * group_size;
    const auto hi = std::min(lo + group_size, n);
    std::vector<ValueId> older_groups(group_any.begin(), group_any.begin() + static_cast<long>(g));
    const auto older = older_groups.empty() ? l.bit(0) : l.any(older_groups);
    for (std::size_t k = lo; k < hi; ++k) {
      const auto lower = k > lo ? l.any(flags.subspan(lo, k - lo)) : l.bit(0);
      mask[k] = l.both(flags[k], l.inv(l.either(older, lower)));
    }
  }
  return mask;
}

// Borrow-enable XOR decrement for a `width`-bit rank register: when `enable` is high and `val !=
// 0`, returns `val - 1` using XOR with prefix-NOR borrows; otherwise returns `val` unchanged.
inline ValueId borrow_decrement(logic::Logic &l, ValueId val, ValueId enable,
                                std::optional<ValueId> is_zero = std::nullopt) {
  const unsigned w = l.width(val);
  const auto zero_val = is_zero.value_or(l.eq(val, 0));
  const auto dec = l.both(enable, l.inv(zero_val));
  if (w == 1)
    return l.b.binary(Op::BitXor, val, dec);
  ValueId flip = dec;
  ValueId lower_zero = l.inv(l.b.slice(val, 0, 1));
  for (unsigned bit = 1; bit < w; ++bit) {
    const auto f = l.both(dec, lower_zero);
    flip = l.b.concat(f, flip);
    if (bit + 1 < w)
      lower_zero = l.both(lower_zero, l.inv(l.b.slice(val, bit, 1)));
  }
  return l.b.binary(Op::BitXor, val, flip);
}

// Factored thermometer decoder: returns `mask[i] = (i < count)` for `i in [0, n)`, sharing one
// low-3-bit comparison table across 8-entry groups instead of emitting `n` full-width comparators.
inline std::vector<ValueId> thermometer_below(logic::Logic &l, ValueId count, std::size_t n) {
  const unsigned w = l.width(count);
  std::vector<ValueId> out(n);
  if (n <= 8 || w <= 3) {
    for (std::size_t i = 0; i < n; ++i)
      out[i] = l.below(l.num(w, i), count);
    return out;
  }
  const auto lo = l.b.slice(count, 0, 3);
  const auto hi = l.b.slice(count, 3, w - 3);
  const unsigned hi_w = w - 3;
  std::vector<ValueId> lo_lt(8);
  for (unsigned b = 0; b < 8; ++b)
    lo_lt[b] = l.below(l.num(3, b), lo);
  const std::size_t groups = (n + 7) / 8;
  for (std::size_t g = 0; g < groups; ++g) {
    const auto g_gt = l.below(l.num(hi_w, g), hi);
    const auto g_eq = l.eq(hi, g);
    const std::size_t base = g * 8;
    const std::size_t end = std::min(base + 8, n);
    for (std::size_t i = base; i < end; ++i)
      out[i] = l.either(g_gt, l.both(g_eq, lo_lt[i - base]));
  }
  return out;
}

// Factored thermometer decoder: returns `mask[i] = (i >= index)` for `i in [0, n)`, sharing one
// low-3-bit comparison table across 8-entry groups with 2-3 gate levels total.
inline std::vector<ValueId> thermometer_ge(logic::Logic &l, ValueId index, std::size_t n) {
  const unsigned w = l.width(index);
  std::vector<ValueId> out(n);
  if (n <= 8 || w <= 3) {
    for (std::size_t i = 0; i < n; ++i)
      out[i] = l.inv(l.below(l.num(w, i), index));
    return out;
  }
  const auto lo = l.b.slice(index, 0, 3);
  const auto hi = l.b.slice(index, 3, w - 3);
  const unsigned hi_w = w - 3;
  std::vector<ValueId> lo_ge(8);
  for (unsigned b = 0; b < 8; ++b)
    lo_ge[b] = l.inv(l.below(l.num(3, b), lo));
  const std::size_t groups = (n + 7) / 8;
  for (std::size_t g = 0; g < groups; ++g) {
    const auto g_gt = l.below(hi, l.num(hi_w, g));
    const auto g_eq = l.eq(hi, g);
    const std::size_t base = g * 8;
    const std::size_t end = std::min(base + 8, n);
    for (std::size_t i = base; i < end; ++i)
      out[i] = l.either(g_gt, l.both(g_eq, lo_ge[i - base]));
  }
  return out;
}

// Two-level grouped-by-8 inclusive prefix-OR: returns `ge[i] = OR_{j <= i} bits[j]`. For an
// at-most-one-hot vector `bits`, `ge[i]` equals `any(bits) && (i >= hit_index)`.
inline std::vector<ValueId> prefix_or_ge(logic::Logic &l, std::span<const ValueId> bits) {
  const std::size_t n = bits.size();
  constexpr std::size_t group_size = 8;
  const std::size_t groups = (n + group_size - 1) / group_size;
  std::vector<ValueId> group_any;
  group_any.reserve(groups);
  for (std::size_t g = 0; g < groups; ++g) {
    const auto lo = g * group_size;
    const auto len = std::min(group_size, n - lo);
    group_any.push_back(l.any(bits.subspan(lo, len)));
  }
  std::vector<ValueId> out(n);
  for (std::size_t g = 0; g < groups; ++g) {
    const auto lo = g * group_size;
    const auto hi = std::min(lo + group_size, n);
    const auto older = g ? l.any(std::span<const ValueId>(group_any.data(), g)) : l.bit(0);
    for (std::size_t i = lo; i < hi; ++i)
      out[i] = l.either(older, l.any(bits.subspan(lo, i - lo + 1)));
  }
  return out;
}

} // namespace nocloom::detail::slot_trees
