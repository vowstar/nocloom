#pragma once
#include "logic.hpp"
#include <algorithm>
#include <bit>
#include <iterator>
#include <nocloom/definition.hpp>
#include <numeric>
#include <optional>
#include <span>
#include <vector>

namespace nocloom::detail::mapping_decode {
// One member entry of a striped address region decoded at a target outlet.
struct StripeMemberMapping {
  std::uint64_t base = 0, size = 0, stripe_bytes = 0, local_address = 0;
  unsigned members = 0, member_index = 0, flow = 0;
  bool operator==(const StripeMemberMapping &) const = default;
};
// Whether mappings are disjoint in base order inside the transport space (`bits` wide) with every
// local interval inside the port (`local_bits` wide): whole 4 KiB pages, or with a sub-page
// minimum a power of two from it below 4 KiB, base and local address aligned to it.
inline bool valid(const std::vector<AddressMapping> &mappings, unsigned bits, unsigned local_bits,
                  std::optional<std::uint64_t> subpage) {
  const auto space = std::uint64_t{1} << bits, local = std::uint64_t{1} << local_bits;
  for (std::size_t k = 0; k < mappings.size(); ++k) {
    const auto &m = mappings[k];
    const bool page = m.size % 4096 == 0;
    const auto align = page ? 4096 : m.size;
    if (!m.size || m.base >= space || m.size > space - m.base || m.base % align ||
        m.local_address % align || m.local_address >= local || m.size > local - m.local_address ||
        (!page && (!subpage || m.size < *subpage || !std::has_single_bit(m.size))) ||
        (k && mappings[k - 1].base + mappings[k - 1].size > m.base))
      return false;
  }
  return true;
}
// Whether an arrival block (AddressBlock) is at least a page, aligned inside the transport space
// and holds every mapping; a block without keep bits always holds.
inline bool holds(const AddressBlock &block, const std::vector<AddressMapping> &mappings,
                  unsigned bits) {
  if (!block.keep)
    return true;
  const auto size = std::uint64_t{1} << block.keep;
  const auto inside = [&](const AddressMapping &m) {
    return m.base >= block.base && m.base - block.base + m.size <= size;
  };
  return block.keep >= 12 && block.keep < bits && block.base % size == 0 &&
         block.base < (std::uint64_t{1} << bits) && std::ranges::all_of(mappings, inside);
}
// The decode of a target's address mappings (definition.hpp) at its outlet, over addresses of
// `bits` bits; mappings in base order, never overlapping. Inside an arrival block (Logic::block)
// the offset takes only the block's low bits.
inline ValueId hit(logic::Logic &l, ValueId address, unsigned bits, const AddressMapping &m) {
  if (const auto k = l.block.keep; l.narrows(bits) && m.size < std::uint64_t{1} << k) {
    const auto low = l.b.slice(address, 0, k);
    const auto offset = l.b.binary(Op::Subtract, low, l.b.constant(k, m.base - l.block.base));
    return l.b.binary(Op::UnsignedLess, offset, l.b.constant(k, m.size));
  }
  const auto offset = l.b.binary(Op::Subtract, address, l.b.constant(bits, m.base));
  return l.b.binary(Op::UnsignedLess, offset, l.b.constant(bits, m.size));
}
inline ValueId any(logic::Logic &l, ValueId address, unsigned bits,
                   const std::vector<AddressMapping> &mappings) {
  return std::accumulate(std::next(mappings.begin()), mappings.end(),
                         hit(l, address, bits, mappings.front()),
                         [&](ValueId out, const AddressMapping &m) {
                           return l.either(out, hit(l, address, bits, m));
                         });
}
// The local address: address - base + local_address of the mapping holding it, else of the last.
// With kept, its low kept bits alone.
inline ValueId local(logic::Logic &l, ValueId address, unsigned bits,
                     const std::vector<AddressMapping> &mappings, unsigned kept = 0) {
  const auto width = kept ? kept : bits;
  const auto mask = (std::uint64_t{1} << width) - 1;
  const auto low = kept ? l.b.slice(address, 0, kept) : address;
  auto shift = [&](const AddressMapping &m) {
    return l.b.binary(Op::Subtract, low, l.b.constant(width, (m.base - m.local_address) & mask));
  };
  auto out = shift(mappings.back());
  for (auto k = mappings.size() - 1; k-- > 0;)
    out = l.pick(hit(l, address, bits, mappings[k]), shift(mappings[k]), out);
  return out;
}
// The target flow (AddressMapping::flow, `width` bits) of the mapping holding address, else of the
// last.
inline ValueId flow(logic::Logic &l, ValueId address, unsigned bits,
                    const std::vector<AddressMapping> &mappings, unsigned width) {
  auto out = l.b.constant(width, mappings.back().flow);
  for (auto k = mappings.size() - 1; k-- > 0;)
    out = l.pick(hit(l, address, bits, mappings[k]), l.b.constant(width, mappings[k].flow), out);
  return out;
}
// The region (AddressMapping::region, four bits) of the mapping holding address, else of the last.
inline ValueId region(logic::Logic &l, ValueId address, unsigned bits,
                      const std::vector<AddressMapping> &mappings) {
  auto out = l.b.constant(4, mappings.back().region);
  for (auto k = mappings.size() - 1; k-- > 0;)
    out = l.pick(hit(l, address, bits, mappings[k]), l.b.constant(4, mappings[k].region), out);
  return out;
}
// The end of the first mapping that ends above address (`wide` bits, one more than the address
// space), else of the last.
inline ValueId end(logic::Logic &l, ValueId address, unsigned wide,
                   const std::vector<AddressMapping> &mappings) {
  auto out = l.b.constant(wide, mappings.back().base + mappings.back().size);
  for (auto k = mappings.size() - 1; k-- > 0;) {
    const auto e = l.b.constant(wide, mappings[k].base + mappings[k].size);
    out = l.pick(l.below(address, e), e, out);
  }
  return out;
}
inline bool valid(const std::vector<AddressMapping> &mappings,
                  std::span<const StripeMemberMapping> stripes, unsigned bits, unsigned local_bits,
                  std::optional<std::uint64_t> subpage) {
  if (!valid(mappings, bits, local_bits, subpage))
    return false;
  const auto space = std::uint64_t{1} << bits, local_space = std::uint64_t{1} << local_bits;
  for (const auto &s : stripes) {
    if (s.members < 2 || s.members > 256 || !std::has_single_bit(s.members) ||
        s.member_index >= s.members || !s.stripe_bytes || !std::has_single_bit(s.stripe_bytes) ||
        s.stripe_bytes > space / s.members)
      return false;
    const auto stride = s.stripe_bytes * s.members;
    const auto slice = s.size / s.members;
    if (!s.size || s.size < stride || s.size % stride || s.base >= space ||
        s.size > space - s.base || s.base % stride || s.local_address % s.stripe_bytes ||
        s.local_address >= local_space || slice > local_space - s.local_address)
      return false;
  }
  return true;
}
inline bool holds(const AddressBlock &block, const std::vector<AddressMapping> &mappings,
                  std::span<const StripeMemberMapping> stripes, unsigned bits) {
  if (!block.keep)
    return true;
  if (!holds(block, mappings, bits))
    return false;
  const auto size = std::uint64_t{1} << block.keep;
  return std::ranges::all_of(stripes, [&](const StripeMemberMapping &s) {
    return s.base >= block.base && s.base - block.base + s.size <= size;
  });
}
// Whether `address` (`bits` wide) lies in striped region `window` (aligned to 2^(stripe_bits + k)),
// comparing only bits inside `block` when `block.keep` narrows the address space.
inline ValueId stripe_hit(Builder &b, ValueId address, unsigned bits, const AddressWindow &window,
                          unsigned stripe_bits, unsigned members, const AddressBlock &block = {}) {
  if (bits < 64 && window.size == (std::uint64_t{1} << bits))
    return b.constant(1, 1);
  const unsigned shift = stripe_bits + static_cast<unsigned>(std::countr_zero(members));
  const bool narrowed =
      block.keep > shift && block.keep < bits && window.size < (std::uint64_t{1} << block.keep);
  const unsigned w = (narrowed ? block.keep : bits) - shift;
  const auto hi = b.slice(address, shift, w);
  const auto base_q = (narrowed ? window.base - block.base : window.base) >> shift;
  const auto off = base_q ? b.binary(Op::Subtract, hi, b.constant(w, base_q)) : hi;
  return b.binary(Op::UnsignedLess, off, b.constant(w, window.size >> shift));
}
// Balanced log2(N) mux tree over constant values (`table.size()` = N = 2^k) indexed by `sel`.
inline ValueId balanced_mux(Builder &b, ValueId sel, std::span<const unsigned> table,
                            unsigned out_bits) {
  std::vector<ValueId> level;
  level.reserve(table.size());
  std::ranges::transform(table, std::back_inserter(level),
                         [&](unsigned v) { return b.constant(out_bits, v); });
  const unsigned k = static_cast<unsigned>(std::countr_zero(table.size()));
  for (unsigned bit = 0; bit < k; ++bit) {
    const auto s = k == 1 ? sel : b.slice(sel, bit, 1);
    std::vector<ValueId> next;
    next.reserve(level.size() / 2);
    for (std::size_t j = 0; j < level.size(); j += 2)
      next.push_back(level[j].index == level[j + 1].index ? level[j]
                                                          : b.select(s, level[j + 1], level[j]));
    level = std::move(next);
  }
  return level.front();
}
// Constant table lookup for a striped region indexed by address[stripe_bits + k - 1 : stripe_bits].
inline ValueId member_table(Builder &b, ValueId address, unsigned stripe_bits,
                            std::span<const unsigned> table, unsigned out_bits) {
  const unsigned k = static_cast<unsigned>(std::countr_zero(table.size()));
  return balanced_mux(b, b.slice(address, stripe_bits, k), table, out_bits);
}
inline ValueId hit(logic::Logic &l, ValueId address, unsigned bits, const StripeMemberMapping &s) {
  const unsigned g = static_cast<unsigned>(std::countr_zero(s.stripe_bytes));
  const unsigned m_bits = static_cast<unsigned>(std::countr_zero(s.members));
  const auto member = l.eq(l.b.slice(address, g, m_bits), s.member_index);
  if (s.size == (std::uint64_t{1} << bits))
    return member;
  const auto in_region = stripe_hit(l.b, address, bits, {s.base, s.size}, g, s.members,
                                    l.narrows(bits) ? l.block : AddressBlock{});
  return l.both(in_region, member);
}
inline ValueId local_stripe(logic::Logic &l, ValueId address, unsigned bits,
                            const StripeMemberMapping &s, unsigned kept = 0) {
  const unsigned g = static_cast<unsigned>(std::countr_zero(s.stripe_bytes));
  const unsigned m_bits = static_cast<unsigned>(std::countr_zero(s.members));
  const unsigned shift = g + m_bits;
  const unsigned hi_bits = bits - shift;
  ValueId upper = l.b.constant(m_bits, 0);
  if (hi_bits) {
    const auto hi = l.b.slice(address, shift, hi_bits);
    const auto base_q = s.base >> shift;
    const auto round = base_q ? l.b.binary(Op::Subtract, hi, l.b.constant(hi_bits, base_q)) : hi;
    upper = l.b.concat(upper, round);
  }
  const auto local_q = s.local_address >> g;
  if (local_q)
    upper = l.plus(upper, l.b.constant(bits - g, local_q));
  const auto full = l.b.concat(upper, l.b.slice(address, 0, g));
  return kept && kept < bits ? l.b.slice(full, 0, kept) : full;
}
inline ValueId any(logic::Logic &l, ValueId address, unsigned bits,
                   const std::vector<AddressMapping> &mappings,
                   std::span<const StripeMemberMapping> stripes) {
  if (stripes.empty())
    return any(l, address, bits, mappings);
  auto out = std::accumulate(std::next(stripes.begin()), stripes.end(),
                             hit(l, address, bits, stripes.front()),
                             [&](ValueId acc, const StripeMemberMapping &s) {
                               return l.either(acc, hit(l, address, bits, s));
                             });
  return std::accumulate(mappings.begin(), mappings.end(), out,
                         [&](ValueId acc, const AddressMapping &m) {
                           return l.either(acc, hit(l, address, bits, m));
                         });
}
inline ValueId local(logic::Logic &l, ValueId address, unsigned bits,
                     const std::vector<AddressMapping> &mappings,
                     std::span<const StripeMemberMapping> stripes, unsigned kept = 0) {
  if (stripes.empty())
    return local(l, address, bits, mappings, kept);
  auto out = local_stripe(l, address, bits, stripes.back(), kept);
  for (auto k = stripes.size() - 1; k-- > 0;)
    out = l.pick(hit(l, address, bits, stripes[k]),
                 local_stripe(l, address, bits, stripes[k], kept), out);
  if (!mappings.empty()) {
    const auto width = kept ? kept : bits;
    const auto mask = (std::uint64_t{1} << width) - 1;
    const auto low = kept ? l.b.slice(address, 0, kept) : address;
    for (auto k = mappings.size(); k-- > 0;) {
      const auto &m = mappings[k];
      const auto shift =
          l.b.binary(Op::Subtract, low, l.b.constant(width, (m.base - m.local_address) & mask));
      out = l.pick(hit(l, address, bits, m), shift, out);
    }
  }
  return out;
}
inline ValueId flow(logic::Logic &l, ValueId address, unsigned bits,
                    const std::vector<AddressMapping> &mappings,
                    std::span<const StripeMemberMapping> stripes, unsigned width) {
  if (stripes.empty())
    return flow(l, address, bits, mappings, width);
  auto out = l.b.constant(width, stripes.back().flow);
  for (auto k = stripes.size() - 1; k-- > 0;)
    out = l.pick(hit(l, address, bits, stripes[k]), l.b.constant(width, stripes[k].flow), out);
  for (auto k = mappings.size(); k-- > 0;)
    out = l.pick(hit(l, address, bits, mappings[k]), l.b.constant(width, mappings[k].flow), out);
  return out;
}
inline ValueId region(logic::Logic &l, ValueId address, unsigned bits,
                      const std::vector<AddressMapping> &mappings,
                      std::span<const StripeMemberMapping> stripes) {
  if (stripes.empty())
    return region(l, address, bits, mappings);
  auto out = l.b.constant(4, 0);
  for (auto k = mappings.size(); k-- > 0;)
    out = l.pick(hit(l, address, bits, mappings[k]), l.b.constant(4, mappings[k].region), out);
  return out;
}
} // namespace nocloom::detail::mapping_decode
