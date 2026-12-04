#pragma once

#include "logic.hpp"
#include <algorithm>
#include <cstdint>

// Shared AXI4 narrow-to-wide burst planning and packed INCR read byte-mask arithmetic used by both
// the standalone upsize adapter (`axi4_upsize.cpp`) and the fused compact target outlet
// (`axi4_compact_outlet.cpp`).
namespace nocloom::detail {

struct Axi4WidthPlan {
  ValueId mode{}, length{}, size{}, start{}, kind{}, container{}, base{};
};

// Upper lane mask for an INCR word read: keeps every byte lane up to the last requested beat
// starting at `address` with `left` source beats remaining after the current beat.
inline ValueId axi4_incr_read_upper_lanes(logic::Logic &l, ValueId size, ValueId address,
                                          ValueId left, ValueId one, unsigned bytes, unsigned t,
                                          unsigned lb) {
  return l.per_size(size, t, [&](unsigned n) {
    if (n == t)
      return l.b.unary(Op::BitNot, l.num(bytes, 0), bytes);
    const unsigned reach = std::max(lb + 1, t - n + 1);
    const auto last = l.plus(l.zext(l.b.slice(address, n, t - n), reach), l.zext(left, reach));
    auto lanes = one;
    for (unsigned byte = 1; byte < bytes; ++byte)
      lanes = l.b.concat(l.inv(l.below(last, l.num(reach, byte >> n))), lanes);
    return lanes;
  });
}

// Burst plan from a descriptor: mode 0 pass, 1 INCR (including a WRAP contained in one word), 2
// target WRAP; plus target length/size/start/kind and WRAP container span/base. When
// `passthrough_unaligned_wrap_read` is set (fused compact read path), multi-word narrow WRAP reads
// whose start is not aligned to the target word remain mode 0 native passthrough.
inline Axi4WidthPlan axi4_width_plan(logic::Logic &l, const logic::Fields &f, bool write,
                                     unsigned bytes, unsigned t, unsigned lb, unsigned ab,
                                     ValueId word, bool passthrough_unaligned_wrap_read = false) {
  auto floor_word = [&](ValueId address) { return l.floor(address, word); };
  auto word_offset = [&](ValueId address) { return l.both(address, l.num(ab, bytes - 1)); };
  auto floor_size = [&](ValueId address, ValueId sz) {
    const auto w = l.width(address);
    const auto low = l.per_size(sz, t, [&](unsigned n) { return l.num(w, (1ULL << n) - 1); });
    return l.both(address, l.b.unary(Op::BitNot, low, w));
  };

  Axi4WidthPlan r;
  const auto size = f.at("size");
  const auto raw_a = f.at(f.contains("start_address") ? "start_address" : "address");
  const unsigned in_ab = l.width(raw_a);
  const auto a = in_ab == ab ? raw_a : l.fit(raw_a, ab);
  const auto length = l.zext(f.at("length"), ab);
  const auto beats = l.plus(length, l.num(ab, 1));
  ValueId span = beats, mask = length; // N * B and N * B - 1 (B = 1 byte at size 0)
  for (unsigned n = 1; n <= t; ++n) {
    span = l.pick(l.eq(size, n), l.b.concat(l.b.slice(beats, 0, ab - n), l.num(n, 0)), span);
    mask = l.pick(l.eq(size, n),
                  l.b.concat(l.b.slice(length, 0, ab - n), l.num(n, (1ULL << n) - 1)), mask);
  }
  const auto narrow = l.below(size, l.num(3, t));
  const auto fixed = l.eq(f.at("burst"), 0), wrap = l.eq(f.at("burst"), 2);
  // Every INCR goes through the merge (a full-width single word still takes its covering size);
  // WRAP only when narrower than the target.
  const auto fits = l.inv(l.below(l.num(3, t), size)); // wider beats never arrive
  auto merge = l.both(l.both(l.inv(fixed), fits), l.either(narrow, l.inv(wrap)));
  const auto big_wrap = l.both(wrap, l.inv(l.below(mask, word)));
  if (passthrough_unaligned_wrap_read && !write)
    merge = l.both(merge, l.inv(l.both(big_wrap, l.inv(l.eq(word_offset(a), 0)))));
  // INCR: target words from the start word to the burst end, and the size covering the bytes of
  // a burst inside one word.
  const auto start = floor_size(a, size);
  // The profile keeps lb + t + 2 at most 17 bits, below the 32-bit minimum address.
  const unsigned reach = lb + t + 2;
  const auto offset = l.b.slice(word_offset(start), 0, reach);
  const auto words = l.plus(l.plus(offset, l.b.slice(span, 0, reach)), l.num(reach, bytes - 1));
  const auto word_count = l.b.slice(words, t, reach - t);
  const auto several = l.below(l.num(reach - t, 1), word_count);
  // Inside one word only the bits below t can differ between the start and the last byte.
  const auto last = l.plus(l.b.slice(offset, 0, t), l.b.slice(mask, 0, t));
  ValueId cover = l.num(3, t);
  for (unsigned q = t; q-- > 0;)
    cover = l.pick(l.same(l.b.slice(a, q, t - q), l.b.slice(last, q, t - q)), l.num(3, q), cover);
  const auto incr_size = l.pick(several, l.num(3, t), cover);
  // WRAP: the container base, one word or C / T words. The base has no bit of the mask, so its
  // last byte is base | mask and a container inside one word is covered by the size above the
  // mask's highest bit.
  const auto base = l.both(a, l.b.unary(Op::BitNot, mask, ab));
  ValueId wrap_cover = l.num(3, t);
  for (unsigned q = t; q-- > 0;)
    wrap_cover = l.pick(l.eq(l.b.slice(mask, q, ab - q), 0), l.num(3, q), wrap_cover);
  ValueId shifted = floor_word(a);
  if (write) {
    // The word after the start word, inside the container: only the mask's bits matter.
    const auto after = l.zext(l.plus(l.b.slice(floor_word(a), 0, reach), l.num(reach, bytes)), ab);
    shifted = l.pick(l.eq(word_offset(a), 0), floor_word(a), l.either(base, l.both(mask, after)));
  }
  r.mode = l.pick(merge, l.pick(big_wrap, l.num(2, 2), l.num(2, 1)), l.num(2, 0));
  const auto incr_len = l.minus(l.b.slice(word_count, 0, lb), l.num(lb, 1));
  const auto big_len = l.minus(l.b.slice(span, t, lb), l.num(lb, 1));
  r.length = l.pick(wrap, l.pick(big_wrap, big_len, l.num(lb, 0)), incr_len);
  // A WRAP container inside one word is read or written at its own size.
  r.size = l.pick(wrap, l.pick(big_wrap, l.num(3, t), wrap_cover), incr_size);
  r.start = l.pick(wrap, l.pick(big_wrap, shifted, base), a);
  if (in_ab != ab)
    r.start = l.fit(r.start, in_ab);
  r.kind = l.pick(big_wrap, l.num(2, 2), l.num(2, 1));
  r.container = span;
  r.base = base;
  return r;
}

} // namespace nocloom::detail
