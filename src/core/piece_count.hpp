#pragma once
#include "logic.hpp"
#include "message.hpp"
#include <string>

namespace nocloom::detail::piece_count {
// Pieces in flight. The bounded packet splitter and the wide-to-narrow
// cutter send the next piece (packet or target burst) of a burst without
// waiting for the previous one's response: a piece is counted when it is
// sent and uncounted when its response packet ends (a B, or the last R).
// At most kInFlight pieces are in flight per direction — except the pieces
// of a narrow-split burst. The source's shared in-flight pool limits those,
// and a packets pipe ahead of the pool holds more that the pool has not
// counted yet: a counter of such pieces has room for both. Every piece
// of one segment reaches one target over one route; a route splitter drains
// each routing segment before switching targets. A target that receives
// pieces serves one burst per direction in arrival order, so the responses
// come back in the order the pieces left. Every piece request produces
// exactly one response packet (message.hpp contract point 9).
inline constexpr unsigned kInFlight = 4;
inline constexpr unsigned kBits = 3;

inline ValueId counter(logic::Logic &l, const std::string &name, unsigned bits = kBits) {
  return l.state(name, bits);
}
// Each cycle the counter adds up and subtracts down, never below zero (a reset of this side).
inline void step(logic::Logic &l, ValueId count, ValueId up, ValueId down) {
  const unsigned bits = l.width(count);
  const auto one = l.num(bits, 1);
  down = l.both(down, l.inv(l.eq(count, 0)));
  const auto plus = l.plus(count, one), minus = l.minus(count, one);
  const auto next =
      l.pick(l.both(up, l.inv(down)), plus, l.pick(l.both(down, l.inv(up)), minus, count));
  l.b.update(count, next);
}
// Room for one more piece.
inline ValueId room(logic::Logic &l, ValueId count) {
  return l.below(count, l.num(kBits, kInFlight));
}
// Whether an internal read response result code is a successful data beat. Without extended read
// success codes only result_ok (0) succeeds; with them PREFETCHED (5) and OKAYDIRTY (6) also carry
// valid read data and byte groups.
inline ValueId read_result_ok(logic::Logic &l, ValueId code, bool extended_read_ok) {
  const auto ok = l.eq(code, result_ok);
  if (!extended_read_ok || l.width(code) < 3)
    return ok;
  return l.either(ok, l.either(l.eq(code, result_prefetched), l.eq(code, result_okaydirty)));
}
// Two internal result codes merged: network_miss (1) first, then target_error (2). With three-bit
// result codes, translation_fault (4) survives only when both contributions are translation_fault;
// a mix of translation_fault and success (0) yields target_error (2). With merge_prefetched,
// PREFETCHED (5) merges with PREFETCHED to PREFETCHED and with OKAY (0) to OKAY (IHI 0022 A8.6.2).
inline ValueId merge(logic::Logic &l, ValueId a, ValueId b, bool merge_prefetched = false) {
  const unsigned bits = l.width(a);
  if (bits == 2)
    return l.pick(l.either(l.eq(a, 1), l.eq(b, 1)), l.num(2, 1),
                  l.pick(l.either(l.inv(l.eq(a, 0)), l.inv(l.eq(b, 0))), l.num(2, 2), l.num(2, 0)));
  const auto miss = l.either(l.eq(a, result_network_miss), l.eq(b, result_network_miss));
  if (merge_prefetched) {
    const auto a_pf = l.eq(a, result_prefetched), b_pf = l.eq(b, result_prefetched);
    const auto a_od = l.eq(a, result_okaydirty), b_od = l.eq(b, result_okaydirty);
    const auto both_pf = l.both(a_pf, b_pf);
    const auto any_od = l.either(a_od, b_od);
    const auto a_ok = l.either(l.eq(a, result_ok), l.either(a_pf, a_od));
    const auto b_ok = l.either(l.eq(b, result_ok), l.either(b_pf, b_od));
    const auto both_ok = l.both(a_ok, b_ok);
    const auto both_tf =
        l.both(l.eq(a, result_translation_fault), l.eq(b, result_translation_fault));
    return l.pick(
        miss, l.num(bits, result_network_miss),
        l.pick(both_pf, l.num(bits, result_prefetched),
               l.pick(both_ok,
                      l.pick(any_od, l.num(bits, result_okaydirty), l.num(bits, result_ok)),
                      l.pick(both_tf, l.num(bits, result_translation_fault),
                             l.num(bits, result_target_error)))));
  }
  const auto both_ok = l.both(l.eq(a, result_ok), l.eq(b, result_ok));
  const auto both_tf = l.both(l.eq(a, result_translation_fault), l.eq(b, result_translation_fault));
  return l.pick(miss, l.num(bits, result_network_miss),
                l.pick(both_ok, l.num(bits, result_ok),
                       l.pick(both_tf, l.num(bits, result_translation_fault),
                              l.num(bits, result_target_error))));
}
// Two internal tag_match codes merged across packets or pieces of one write: Pass only when both
// pass, None when both are none, and Fail otherwise (a non-tag packet with a Match fails).
inline ValueId merge_tag_match(logic::Logic &l, ValueId a, ValueId b) {
  const auto both_pass = l.both(l.eq(a, tag_match_pass), l.eq(b, tag_match_pass));
  const auto both_none = l.both(l.eq(a, tag_match_none), l.eq(b, tag_match_none));
  return l.pick(both_pass, l.num(2, tag_match_pass),
                l.pick(both_none, l.num(2, tag_match_none), l.num(2, tag_match_fail)));
}
} // namespace nocloom::detail::piece_count
