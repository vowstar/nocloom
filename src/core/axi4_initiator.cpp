#include "axi4_initiator.hpp"
#include "atomic.hpp"
#include "attribute_map.hpp"
#include "axi5_attributes.hpp"
#include "beat_stage.hpp"
#include "burst_faces.hpp"
#include "byte_groups.hpp"
#include "diagnostic.hpp"
#include "logic.hpp"
#include "mapping_decode.hpp"
#include "network_plan.hpp"
#include "piece_count.hpp"
#include "shareable.hpp"
#include "strobe_lanes.hpp"
#include "tilelink.hpp"
#include "tilelink_uh.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <iterator>
#include <map>
#include <numeric>
#include <ranges>
#include <tuple>

namespace nocloom::detail {
namespace {

Diagnostic initiator_error(std::string code, std::string field, std::string message) {
  return error(std::move(code), std::move(field), std::move(message));
}

// 8-way constant select over the 3-bit AxSIZE encoding. Arms above the admitted bus size are
// unreachable on admitted bursts (size_ok gates them); they retain a defined fallback value.
ValueId select_size(logic::Logic &l, ValueId size, const std::array<std::uint64_t, 8> &arms,
                    unsigned width) {
  std::array<ValueId, 8> values{};
  for (unsigned k = 0; k < 8; ++k)
    values[k] = l.b.constant(width, arms[k]);
  return l.by_index(size, values);
}

// The bytes of each AxSIZE as an address step: 2^size up to the larger of 8 bytes and the word.
std::array<std::uint64_t, 8> size_steps(unsigned data_bits) {
  std::array<std::uint64_t, 8> out{};
  for (unsigned k = 0; k < 8; ++k)
    out[k] = std::min<std::uint64_t>(1U << k, std::max(8U, data_bits / 8));
  return out;
}

// Same shape for computed arms.
ValueId select_size(logic::Logic &l, ValueId size, const std::array<ValueId, 8> &arms) {
  return l.by_index(size, arms);
}

struct Descriptor {
  ValueId addr; // captured, zero-extended to the transport address width
  ValueId len, size, burst, lock, cache, prot, id;
  ValueId axi3_lock_high{};
  ValueId user;  // the network user flags the burst drives
  ValueId audit; // the audit flags the burst drives
  ValueId level; // the scheduling level from the AxQOS map
  // Whether AxSNOOP and AxDOMAIN form an admitted transaction, with AxDOMAIN or AxSNOOP ports.
  std::optional<ValueId> coherent;
  ValueId tag_op;              // internal tag_op code, with Axi4InitiatorProfile::mte
  ValueId echo;                // the response echoes (Axi4InitiatorProfile::echo)
  std::optional<ValueId> atop; // captured AWATOP[5:0] on an atomic write channel
  ValueId dataless;            // dataless write request (no W beats), with has_dataless_write()
  ValueId persist;             // persistent write CMO (CSP/CSDP), with write_cmo && persist_cmo
};

// The face inputs of one address channel (AW or AR), in port order.
struct AddressFace {
  ValueId id, addr, len, size, burst, lock, cache, prot, valid;
  ValueId user;                    // the network user flags, with Axi4InitiatorProfile::user_bits
  ValueId audit;                   // the audit flags, with Axi4InitiatorProfile::audit_bits
  ValueId level;                   // the AxQOS map's level, with Axi4InitiatorProfile::level_bits
  std::optional<ValueId> coherent; // Descriptor::coherent
  ValueId tag_op;                  // internal tag_op code, with Axi4InitiatorProfile::mte
  ValueId echo;                    // AxIDUNQ low, AxLOOP above it, with Axi4InitiatorProfile::echo
  std::optional<ValueId> atop;     // AWATOP[5:0] on an atomic write channel
  std::optional<ValueId> snoop_nonzero; // AWSNOOP != 0 on a write channel with AWSNOOP
  ValueId dataless;                     // Descriptor::dataless
  ValueId persist;                      // Descriptor::persist
};

// Admission checks over a captured descriptor. Invalid bursts complete locally with SLVERR.
struct Admission {
  ValueId admitted;
  // locked: an exclusive burst inside an exclusive window (the lock field).
  ValueId size_ok, exclusive_ok, locked, burst_ok, wrap_ok, fixed_ok, incr_ok;
  ValueId span_cross, budget, span;
  // A well-formed burst outside every admission window that leaves as an error request.
  ValueId missing{};
  ValueId local_miss{};
  // Optional local write completions answering OKAY (0) or UNSUPPORTED (7) instead of SLVERR.
  std::optional<ValueId> local_ok{};
  std::optional<ValueId> local_unsupported{};
  // WriteZero targeting a non-supporting subordinate expands into a full 64-byte zero write.
  std::optional<ValueId> expand_zero{};
  std::optional<ValueId> drop_clean_tags{};
  // Outside every admission window (with a miss window): the request fields of a burst that leaves
  // follow it without waiting for the other checks, since a burst failing them sends nothing.
  ValueId unmapped{};
  // The burst goes to the network, admitted or as an error request: admitted | missing. With a
  // miss window the route decode cancels out of that, so it stays off the request valid.
  ValueId sent{};
  // AXI5 atomic transaction decode on an atomic write channel.
  ValueId atomic_is{}, atomic_ret{}, atomic_compare{}, atomic_code{};
  ValueId atomic_base{}, atomic_total_mask{};
};

// Admission projects the captured transaction ID into a mask of route classes.
ValueId flow_in(logic::Logic &l, const std::vector<IdClassInterval> &ranges, ValueId id,
                std::uint64_t mask) {
  std::vector<ValueId> values;
  for (unsigned k = 0; k < 32; ++k)
    values.push_back(l.bit((mask >> k) & 1));
  return class_value(l.b, id, ranges, values);
}
ValueId untranslated_request(logic::Logic &l, const Axi4InitiatorProfile &p, const Descriptor &d) {
  if (p.translation_always)
    return l.bit(1);
  const auto &a = p.axi5_attributes;
  return l.b.slice(d.user, p.user_bits - a.bits() + a.mmu_valid_offset(), 1);
}
ValueId cmo_route_ok(logic::Logic &l, const Axi4InitiatorProfile &p, const Descriptor &d) {
  const auto &a = p.axi5_attributes;
  if (!a.cmo)
    return l.bit(1);
  const auto at = p.user_bits - a.snoop - a.domain - a.cmo;
  const auto opcode = l.b.slice(d.user, at, a.cmo);
  const auto non_shareable = a.domain ? l.eq(l.b.slice(d.user, at + a.cmo, a.domain), 0) : l.bit(1);
  std::vector<ValueId> routes, persist_routes, sc_routes;
  for (const auto &w : p.cmo_windows) {
    auto hit = l.within(d.addr, w.window.base, w.window.base + w.window.size);
    if (w.flows)
      hit = l.both(hit, flow_in(l, p.flows, d.id, w.flows));
    if (p.axi5_ports.read_cmo && w.cmo) {
      const auto dom_hit = w.shareable ? hit : l.both(hit, non_shareable);
      routes.push_back(dom_hit);
      if (p.axi5_ports.persist_cmo && w.persist)
        persist_routes.push_back(dom_hit);
    }
    if (p.axi5_ports.shareable_cache && w.shareable_cache)
      sc_routes.push_back(hit);
  }
  ValueId ok = l.bit(1);
  if (p.axi5_ports.read_cmo) {
    auto allowed = l.any(routes);
    if (p.translation_always || p.translation_by_valid) {
      const auto trans_ok = p.translation_cmo_shareable
                                ? (*p.translation_cmo_shareable ? l.bit(1) : non_shareable)
                                : l.bit(0);
      allowed = l.pick(untranslated_request(l, p, d), trans_ok, allowed);
    }
    if (p.axi5_ports.persist_cmo && a.cmo > 2) {
      auto p_allowed = l.any(persist_routes);
      if (p.translation_always || p.translation_by_valid) {
        const auto p_trans_ok = p.translation_cmo_shareable && p.translation_cmo_persist
                                    ? (*p.translation_cmo_shareable ? l.bit(1) : non_shareable)
                                    : l.bit(0);
        p_allowed = l.pick(untranslated_request(l, p, d), p_trans_ok, p_allowed);
      }
      allowed = l.pick(l.eq(opcode, read_op_clean_shared_persist), p_allowed, allowed);
    }
    const auto not_cmo = a.cmo <= 2 ? l.eq(opcode, 0) : l.inv(shareable::is_read_cmo(l, opcode));
    ok = l.either(not_cmo, allowed);
  }
  if (p.axi5_ports.shareable_cache) {
    auto sc_allowed = l.any(sc_routes);
    if (p.translation_always || p.translation_by_valid)
      sc_allowed = l.pick(untranslated_request(l, p, d),
                          l.bit(p.translation_shareable_cache ? 1U : 0U), sc_allowed);
    const auto is_sc = l.either(shareable::eq_op(l, opcode, read_op_read_shared),
                                shareable::eq_op(l, opcode, read_op_read_clean));
    const auto sc_ok = l.either(l.inv(is_sc), sc_allowed);
    ok = p.axi5_ports.read_cmo ? l.both(ok, sc_ok) : sc_ok;
  }
  return ok;
}
// Target capability check for extended ACE5-Lite write opcodes
// (Axi4InitiatorProfile::write_op_windows). route_ok joins size_ok (0 -> local SLVERR);
// local_ok and local_unsup request local OKAY (0) or UNSUPPORTED (7) for a legal mapped request
// at a non-supporting target.
struct WriteOpRoute {
  ValueId route_ok;
  std::optional<ValueId> local_ok, local_unsup, expand_zero, drop_clean_tags;
};
WriteOpRoute write_op_route(logic::Logic &l, const Axi4InitiatorProfile &p, const Descriptor &d) {
  const auto &ports = p.axi5_ports;
  const auto &attr = p.axi5_attributes;
  if (!attr.snoop)
    return {l.bit(1), {}, {}, {}, {}};
  const auto snoop = l.b.slice(d.user, p.user_bits - attr.snoop, attr.snoop);
  const auto is_shared =
      attr.domain ? shareable::shareable(
                        l, l.b.slice(d.user, p.user_bits - attr.snoop - attr.domain, attr.domain))
                  : l.bit(0);
  std::vector<ValueId> hits;
  hits.reserve(p.write_op_windows.size());
  for (const auto &w : p.write_op_windows) {
    auto hit = l.within(d.addr, w.window.base, w.window.base + w.window.size);
    if (w.flows)
      hit = l.both(hit, flow_in(l, p.flows, d.id, w.flows));
    hits.push_back(hit);
  }
  const auto has_cap = [&](unsigned mask) {
    std::vector<ValueId> ok;
    for (std::size_t i = 0; i < p.write_op_windows.size(); ++i)
      if ((p.write_op_windows[i].caps & mask) == mask)
        ok.push_back(hits[i]);
    auto allowed = l.any(ok);
    if (p.translation_always || p.translation_by_valid) {
      const auto trans_ok = l.bit((p.translation_write_caps & mask) == mask ? 1U : 0U);
      allowed = l.pick(untranslated_request(l, p, d), trans_ok, allowed);
    }
    return allowed;
  };
  const auto domain_cap = [&](unsigned mask) {
    return l.pick(is_shared, has_cap(mask | write_cap_shareable), has_cap(mask));
  };
  ValueId route_ok = l.bit(1);
  std::optional<ValueId> local_ok, local_unsup, expand_zero, drop_clean_tags;
  const auto add_local_ok = [&](ValueId cond) {
    local_ok = local_ok ? l.either(*local_ok, cond) : cond;
  };
  const auto persist_cap = [&](unsigned mask) {
    if (!ports.persist_cmo || !attr.cmo_type)
      return domain_cap(mask);
    const auto is_persist =
        l.b.slice(d.user, p.user_bits - attr.bits() + attr.cmo_type_offset() + 1, 1);
    return l.pick(is_persist, domain_cap(mask | write_cap_persist), domain_cap(mask));
  };
  if (ports.write_cmo) {
    const auto is_cmo = shareable::eq_op(l, snoop, write_op_cmo);
    route_ok =
        l.both(route_ok, l.either(l.inv(is_cmo), persist_cap(write_cap_cmo | write_cap_line_ok)));
  }
  if (ports.write_plus_cmo) {
    const auto is_wpcmo = shareable::eq_op(l, snoop, write_op_write_ptl_cmo);
    const auto is_wfcmo = shareable::eq_op(l, snoop, write_op_write_full_cmo);
    route_ok = l.both(route_ok, l.either(l.inv(is_wpcmo), persist_cap(write_cap_plus_cmo)));
    route_ok = l.both(
        route_ok, l.either(l.inv(is_wfcmo), persist_cap(write_cap_plus_cmo | write_cap_line_ok)));
  }
  if (ports.stash_basic || ports.stash_full) {
    const auto is_stash_once = l.either(shareable::eq_op(l, snoop, write_op_stash_once_shared),
                                        shareable::eq_op(l, snoop, write_op_stash_once_unique));
    add_local_ok(
        l.both(is_stash_once, l.inv(domain_cap(write_cap_stash_basic | write_cap_line_ok))));
  }
  if (ports.prefetch) {
    const auto is_pf = shareable::eq_op(l, snoop, write_op_prefetch);
    add_local_ok(l.both(is_pf, l.inv(domain_cap(write_cap_prefetch | write_cap_line_ok))));
  }
  if (ports.invalidate_hint) {
    const auto is_ih = shareable::eq_op(l, snoop, write_op_invalidate_hint);
    add_local_ok(l.both(is_ih, l.inv(domain_cap(write_cap_invalidate_hint | write_cap_line_ok))));
  }
  if (ports.write_zero) {
    const auto is_wz = shareable::eq_op(l, snoop, write_op_write_zero);
    route_ok = l.both(route_ok, l.either(l.inv(is_wz), has_cap(write_cap_line_ok)));
    expand_zero = l.both(is_wz, l.inv(domain_cap(write_cap_write_zero | write_cap_line_ok)));
  }
  if (ports.write_deferrable) {
    const auto is_def = shareable::eq_op(l, snoop, write_op_deferrable);
    local_unsup = l.both(is_def, l.inv(has_cap(write_cap_deferrable | write_cap_line_ok)));
  }
  if (ports.has_stash_translation()) {
    const auto is_st = shareable::eq_op(l, snoop, write_op_stash_translation);
    add_local_ok(l.both(is_st, l.inv(has_cap(write_cap_stash_trans))));
  }
  if (ports.unstash_translation) {
    const auto is_ust = shareable::eq_op(l, snoop, write_op_unstash_translation);
    add_local_ok(l.both(is_ust, l.inv(has_cap(write_cap_unstash_trans))));
  }
  if (ports.shareable_cache) {
    const auto is_wef = shareable::eq_op(l, snoop, write_op_write_evict_full);
    add_local_ok(l.both(is_wef, l.inv(has_cap(write_cap_shareable_cache | write_cap_line_ok))));
    if (p.mte == Axi5Tagging::Simplified || p.mte == Axi5Tagging::Standard) {
      const auto is_wbf = shareable::eq_op(l, snoop, write_op_write_back_full);
      drop_clean_tags =
          l.both(is_wbf, l.inv(has_cap(write_cap_shareable_cache | write_cap_line_ok)));
    }
  }
  if (p.mte == Axi5Tagging::Simplified && (ports.write_no_snoop_full || ports.shareable_cache)) {
    const auto is_wnsf = shareable::eq_op(l, snoop, write_op_no_snoop_full);
    const auto converts =
        l.both(is_wnsf, l.inv(has_cap(write_cap_no_snoop_full | write_cap_line_ok)));
    drop_clean_tags = drop_clean_tags ? l.either(*drop_clean_tags, converts) : converts;
  }
  if (drop_clean_tags)
    drop_clean_tags = l.both(*drop_clean_tags, l.eq(d.tag_op, tag_op_transfer));
  return {route_ok, local_ok, local_unsup, expand_zero, drop_clean_tags};
}
ValueId locked_packet_ok(logic::Logic &l, const Axi4InitiatorProfile &p, const Descriptor &d,
                         const Admission &a, unsigned transport_address_bits,
                         const std::string &prefix) {
  // A locked INCR past floor(start, align) + max_bytes or the next boundary of the splitter window
  // holding its start would be cut: it fails whole. An admitted INCR stays in its page, so with
  // m = 2^size - 1 the last byte less floor(start, align) is ((start | m) & (align - 1)) + span,
  // which reaches a power-of-two limit when a bit at or above it is set (no compare).
  const unsigned w = transport_address_bits + 1;
  const auto start = l.zext(d.addr, w);
  constexpr unsigned run = 14;
  const auto beat_last =
      l.zext(l.either(l.b.slice(d.addr, 0, 12),
                      l.per_size(d.size, 7, [&](unsigned n) { return l.num(12, (1U << n) - 1); })),
             run);
  const auto span = l.b.slice(a.span, 0, run);
  const auto past = [&](std::uint64_t align, std::uint64_t limit) {
    const auto k = static_cast<unsigned>(std::countr_zero(limit));
    if (k >= run)
      return l.bit(0);
    const auto reach = l.plus(l.both(beat_last, l.num(run, (align - 1) & 4095)), span);
    return l.inv(l.eq(l.b.slice(reach, k, run - k), 0));
  };
  // The first splitter window holding the start decides; windows of equal limits share one test.
  std::vector<AddressWindow> windows;
  std::vector<unsigned> classes;
  std::vector<ValueId> cuts;
  std::map<std::tuple<bool, std::uint64_t, std::uint64_t, std::uint64_t>, unsigned> seen;
  for (const auto &x : p.lock_windows) {
    windows.push_back(x.window);
    const auto [at, fresh] =
        seen.try_emplace({x.checked, x.align_bytes, x.max_bytes, x.boundary_bytes},
                         static_cast<unsigned>(cuts.size()));
    if (fresh)
      cuts.push_back(x.checked ? l.either(past(x.align_bytes, x.max_bytes),
                                          past(x.boundary_bytes, x.boundary_bytes))
                               : l.bit(0));
    classes.push_back(at->second);
  }
  auto cut = l.window_class(start, windows, classes, cuts, l.bit(0));
  if (p.translation_always || p.translation_by_valid) {
    const auto trans_cut = p.translation_lock_window && p.translation_lock_window->checked
                               ? l.either(past(p.translation_lock_window->align_bytes,
                                               p.translation_lock_window->max_bytes),
                                          past(p.translation_lock_window->boundary_bytes,
                                               p.translation_lock_window->boundary_bytes))
                               : l.bit(0);
    cut = l.pick(untranslated_request(l, p, d), trans_cut, cut);
  }
  const bool exclusive_cut =
      (p.translation_lock_window && p.translation_lock_window->checked &&
       (p.translation_lock_window->max_bytes < 128 ||
        p.translation_lock_window->boundary_bytes < 128) &&
       p.translation_exclusive.has_value()) ||
      std::ranges::any_of(p.lock_windows, [&](const auto &x) {
        return x.checked && (x.max_bytes < 128 || x.boundary_bytes < 128) &&
               std::ranges::any_of(p.exclusive_windows, [&](const ExclusiveWindow &e) {
                 return x.window.base - e.window.base < e.window.size ||
                        e.window.base - x.window.base < x.window.size;
               });
      });
  if (!exclusive_cut)
    return l.bind(prefix + ".lock_ok", l.inv(l.both(d.lock, l.both(l.eq(d.burst, 1), cut))));
  const auto lock_incr = l.either(l.eq(d.burst, 1), l.both(a.locked, l.eq(d.burst, 2)));
  return l.bind(prefix + ".lock_ok", l.inv(l.both(d.lock, l.both(lock_incr, cut))));
}
Admission check_admission(logic::Logic &l, const Axi4InitiatorProfile &p, const Descriptor &d,
                          const std::string &prefix) {
  const unsigned transport_address_bits =
      p.transport_address_bits ? p.transport_address_bits : std::max(32U, p.address_bits);
  Admission a;
  // AxSIZE must stay within the bus width: size < log2(data bytes) + 1.
  const unsigned size_limit = (p.data_bits == 1024  ? 7
                               : p.data_bits == 512 ? 6
                               : p.data_bits == 256 ? 5
                               : p.data_bits == 128 ? 4
                               : p.data_bits == 64  ? 3
                                                    : 2) +
                              1;
  a.size_ok = l.bind(prefix + ".size_ok",
                     p.data_bits == 1024
                         ? l.bit(1)
                         : l.b.binary(Op::UnsignedLess, d.size, l.b.constant(3, size_limit)));
  // AXI A7.2.4: at most 16 power-of-two beats, at most 128 bytes, aligned to total bytes.
  // Window limits and minimum beat sizes also apply. Outside these windows no target monitor
  // handles the access.
  if (p.exclusive_windows.empty() && !p.translation_exclusive) {
    a.locked = l.bind(prefix + ".locked", l.bit(0));
    a.exclusive_ok = l.bind(prefix + ".exclusive_ok", l.bit(1));
  } else {
    // A power-of-two beat count has len & (len + 1) == 0 (len is all ones below log2(beats)).
    const auto len_wide = l.b.unary(Op::ZeroExtend, d.len, p.axi_len_bits + 1);
    const auto beats_ok = l.both(
        p.axi_len_bits < 4 ? l.bit(1)
                           : l.b.binary(Op::UnsignedLess, len_wide, l.num(p.axi_len_bits + 1, 16)),
        l.eq(l.b.binary(Op::BitAnd, len_wide, l.plus(len_wide, l.num(p.axi_len_bits + 1, 1))), 0));
    // log2 of the beat count, defined on the power-of-two counts beats_ok admits.
    auto log_beats = l.b.constant(4, 0);
    for (unsigned k = 1; k <= p.axi_len_bits; ++k)
      log_beats = l.b.select(l.eq(d.len, (1U << k) - 1), l.b.constant(4, k), log_beats);
    // log2 of the total bytes: up to 8 + 7.
    const auto log_total = l.bind(prefix + ".exclusive_log_bytes",
                                  l.b.binary(Op::Subtract, log_beats,
                                             l.b.binary(Op::Subtract, l.b.constant(4, 0),
                                                        l.b.unary(Op::ZeroExtend, d.size, 4))));
    std::array<std::uint64_t, 16> masks{};
    for (unsigned t = 0; t < 16; ++t)
      masks[t] = t > 7 ? 0 : (std::uint64_t{1} << t) - 1;
    auto total_mask = l.b.constant(transport_address_bits, masks[15]);
    for (unsigned t = 15; t-- > 0;)
      total_mask = l.b.select(l.eq(log_total, t), l.b.constant(transport_address_bits, masks[t]),
                              total_mask);
    const auto aligned = l.eq(l.b.binary(Op::BitAnd, d.addr, total_mask), 0);
    const auto shape = l.bind(prefix + ".exclusive_shape",
                              l.both(beats_ok, l.both(aligned, l.inv(l.eq(d.burst, 0)))));
    const auto window_ok = [&](const ExclusiveWindow &w) {
      const auto limit = static_cast<unsigned>(std::bit_width(w.max_bytes) - 1);
      auto ok = l.b.binary(Op::UnsignedLess, log_total, l.b.constant(4, limit + 1));
      if (w.min_size)
        ok = l.both(ok, l.inv(l.b.binary(Op::UnsignedLess, d.size, l.b.constant(3, w.min_size))));
      if (w.single_beat)
        ok = l.both(ok, l.eq(d.len, 0));
      return ok;
    };
    std::vector<ValueId> insides, fitting;
    for (const auto &w : p.exclusive_windows) {
      const auto hit = l.within(d.addr, w.window.base, w.window.base + w.window.size);
      insides.push_back(hit);
      fitting.push_back(l.both(hit, window_ok(w)));
    }
    auto inside_val = l.any(insides);
    auto fits = l.any(fitting);
    if (p.translation_always || p.translation_by_valid) {
      const auto tr = untranslated_request(l, p, d);
      inside_val = l.pick(tr, p.translation_exclusive ? l.bit(1) : l.bit(0), inside_val);
      fits = l.pick(tr, p.translation_exclusive ? window_ok(*p.translation_exclusive) : l.bit(0),
                    fits);
    }
    const auto inside = l.bind(prefix + ".exclusive_window", inside_val);
    a.locked = l.bind(prefix + ".locked", l.both(d.lock, inside));
    a.exclusive_ok =
        l.bind(prefix + ".exclusive_ok", l.either(l.inv(a.locked), l.both(shape, fits)));
  }
  a.burst_ok = l.bind(prefix + ".burst_ok", l.inv(l.eq(d.burst, 3)));
  // WRAP: length 2/4/8/16 beats and the start address aligned to the beat size.
  auto wrap_len_ok =
      l.either(l.either(l.eq(d.len, 1), l.eq(d.len, 3)), l.either(l.eq(d.len, 7), l.eq(d.len, 15)));
  auto align_mask =
      select_size(l, d.size,
                  {0, 1, 3, 7, p.data_bits >= 128 ? 15U : 0U, p.data_bits >= 256 ? 31U : 0U,
                   p.data_bits >= 512 ? 63U : 0U, p.data_bits == 1024 ? 127U : 0U},
                  transport_address_bits);
  auto wrap_aligned = l.eq(l.b.binary(Op::BitAnd, d.addr, align_mask), 0);
  a.wrap_ok = l.bind(prefix + ".wrap_ok",
                     l.either(l.inv(l.eq(d.burst, 2)), l.both(wrap_len_ok, wrap_aligned)));
  // FIXED stays within 16 beats: AXI4 extends the burst length for INCR only.
  a.fixed_ok =
      l.bind(prefix + ".fixed_ok",
             p.axi_len_bits <= 4
                 ? l.bit(1)
                 : l.either(l.inv(l.eq(d.burst, 0)),
                            l.b.binary(Op::UnsignedLess, d.len, l.b.constant(p.axi_len_bits, 16))));
  // INCR span must not cross a 4 KiB boundary. With the aligned offset a = addr & mask and mask =
  // 4096 - 2^size, the burst crosses exactly when (len * 2^size) > mask - a; both sides fit the
  // transport address width. len * 2^size is len shifted left by size, modulo the transport
  // address space: wiring selected by size, no carry chain.
  const auto span0 = l.b.unary(Op::ZeroExtend, d.len, transport_address_bits);
  // Sizes above the bus width (refused by size_ok) keep the shift of the widest size, at least 3.
  const unsigned widest = std::max(3U, size_limit - 1);
  std::array<ValueId, 8> spans{};
  spans[0] = span0;
  for (unsigned k = 1; k < 8; ++k) {
    const unsigned n = std::min(k, widest);
    spans[k] = l.b.concat(l.b.slice(span0, 0, transport_address_bits - n), l.num(n, 0));
  }
  a.span = l.bind(prefix + ".span", select_size(l, d.size, spans));
  const auto size4_mask = p.data_bits >= 128 ? 4080U : 4088U;
  const auto size5_mask = p.data_bits >= 256 ? 4064U : size4_mask;
  const auto size6_mask = p.data_bits >= 512 ? 4032U : size5_mask;
  const auto wide_mask = p.data_bits == 1024 ? 3968U : size6_mask;
  auto mask = select_size(l, d.size,
                          {4095, 4094, 4092, 4088, size4_mask, size5_mask, size6_mask, wide_mask},
                          transport_address_bits);
  auto offset = l.b.binary(Op::BitAnd, d.addr, mask);
  a.budget = l.bind(prefix + ".budget", l.b.binary(Op::Subtract, mask, offset));
  a.span_cross = l.bind(prefix + ".span_cross", l.b.binary(Op::UnsignedLess, a.budget, a.span));
  a.incr_ok = l.bind(prefix + ".incr_ok", l.either(l.inv(l.eq(d.burst, 1)), l.inv(a.span_cross)));
  const auto lock_ok = locked_packet_ok(l, p, d, a, transport_address_bits, prefix);
  // The shareable pair check joins the size check, the shallowest one, so that no other check
  // gets a deeper path to the admission.
  auto size_ok = d.coherent ? l.both(a.size_ok, *d.coherent) : a.size_ok;
  if (p.mte != Axi5Tagging::None) {
    // IHI 0022 Issue L A12.2.4: a tagged transaction must be cache line sized (64 bytes) or
    // smaller and must not cross a cache line boundary. For INCR, (addr[5:0] | (2^size - 1)) +
    // len * 2^size < 64. For WRAP (aligned to (len + 1) * 2^size), (2^size - 1) + len * 2^size <
    // 64.
    constexpr unsigned line_run = 14;
    const auto size_mask =
        l.per_size(d.size, 5, [&](unsigned n) { return l.num(6, (1U << n) - 1); });
    const auto base_off =
        l.pick(l.eq(d.burst, 2), size_mask, l.either(l.b.slice(d.addr, 0, 6), size_mask));
    const auto tag_reach = l.plus(l.zext(base_off, line_run), l.b.slice(a.span, 0, line_run));
    const auto line_ok =
        l.either(l.eq(d.tag_op, tag_op_none), l.eq(l.b.slice(tag_reach, 6, line_run - 6), 0));
    size_ok = l.both(size_ok, line_ok);
  }
  if ((p.axi5_ports.read_cmo || p.axi5_ports.shareable_cache) && prefix == "rr")
    size_ok = l.both(size_ok, cmo_route_ok(l, p, d));
  std::optional<WriteOpRoute> w_route;
  if (p.needs_write_op_windows() && prefix == "wr") {
    w_route = write_op_route(l, p, d);
    size_ok = l.both(size_ok, w_route->route_ok);
    a.drop_clean_tags = w_route->drop_clean_tags;
  }
  const std::array checks{size_ok,   lock_ok,    a.exclusive_ok, a.burst_ok,
                          a.wrap_ok, a.fixed_ok, a.incr_ok};
  const auto shape_ok = l.every(checks);
  const auto ordinary_legal = p.axi3 ? l.both(shape_ok, l.inv(d.axi3_lock_high)) : shape_ok;
  auto legal = ordinary_legal;
  auto admitted = ordinary_legal;
  if (d.atop) {
    ValueId atomic_window_ok{};
    // AXI5 atomic transactions (IHI 0022 Issue L, A6.4): decode AWATOP[5:0], verify burst shape,
    // operand size, container alignment, and target atomic window limits.
    const auto atop = *d.atop;
    const auto top = l.b.slice(atop, 4, 2);
    const auto be = l.b.slice(atop, 3, 1);
    const auto sub = l.b.slice(atop, 0, 3);
    const auto is_atomic = l.bind(prefix + ".atomic_is", l.inv(l.eq(atop, 0)));
    const auto is_store = l.eq(top, 1);
    const auto is_load = l.eq(top, 2);
    const auto is_swap = l.eq(atop, 0x30U);
    const auto is_compare = l.eq(atop, 0x31U);
    const auto returns_data =
        l.bind(prefix + ".atomic_ret", l.either(is_load, l.either(is_swap, is_compare)));
    const auto is_known = l.either(is_store, returns_data);
    const auto word_size = static_cast<unsigned>(std::countr_zero(p.data_bits / 8));
    const auto len0 = l.eq(d.len, 0);
    const auto len1 = l.eq(d.len, 1);
    const auto len3 = l.eq(d.len, 3);
    const auto len7 = l.eq(d.len, 7);
    const auto beats_valid = l.either(l.either(len0, len1), l.either(len3, len7));
    const auto multi_size_ok = l.either(len0, l.eq(d.size, word_size));
    const auto log_beats =
        l.b.select(len7, l.num(2, 3),
                   l.b.select(len3, l.num(2, 2), l.b.select(len1, l.num(2, 1), l.num(2, 0))));
    const auto log_total = l.plus(l.zext(d.size, 4), l.zext(log_beats, 4));
    const auto total_size_ok =
        l.b.select(is_compare, l.both(l.inv(l.eq(log_total, 0)), l.below(log_total, l.num(4, 6))),
                   l.below(log_total, l.num(4, 4)));
    auto total_mask = l.num(transport_address_bits, 0);
    for (unsigned t = 1; t <= 5; ++t)
      total_mask =
          l.b.select(l.eq(log_total, t), l.num(transport_address_bits, (std::uint64_t{1} << t) - 1),
                     total_mask);
    auto half_mask = l.num(transport_address_bits, 0);
    for (unsigned t = 2; t <= 5; ++t)
      half_mask =
          l.b.select(l.eq(log_total, t),
                     l.num(transport_address_bits, (std::uint64_t{1} << (t - 1)) - 1), half_mask);
    auto upper_half = l.bit(0);
    for (unsigned t = 1; t <= 5; ++t)
      upper_half = l.b.select(l.eq(log_total, t), l.b.slice(d.addr, t - 1, 1), upper_half);
    const auto align_mask_eff = l.b.select(is_compare, half_mask, total_mask);
    const auto atomic_aligned = l.eq(l.both(d.addr, align_mask_eff), 0);
    const auto atomic_burst_ok = l.b.select(
        is_compare, l.b.select(upper_half, l.eq(d.burst, 2), l.eq(d.burst, 1)), l.eq(d.burst, 1));
    const auto atomic_legal =
        l.bind(prefix + ".atomic_legal",
               l.every(std::array{is_known, a.size_ok, d.coherent ? *d.coherent : l.bit(1),
                                  l.inv(d.lock), beats_valid, multi_size_ok, total_size_ok,
                                  atomic_aligned, atomic_burst_ok}));
    const auto container_base =
        l.bind(prefix + ".atomic_base",
               l.both(d.addr, l.b.unary(Op::BitNot, total_mask, transport_address_bits)));
    const auto container_last = l.either(container_base, total_mask);
    if (!p.atomic || p.atomic_windows.empty()) {
      atomic_window_ok = l.bind(prefix + ".atomic_window_ok", l.bit(0));
    } else {
      std::vector<ValueId> hits;
      for (const auto &w : p.atomic_windows) {
        const auto limit = std::min(w.max_bytes, w.boundary_bytes);
        if (!limit)
          continue;
        const auto max_log =
            std::min<unsigned>(5U, static_cast<unsigned>(std::bit_width(limit) - 1));
        auto hit = l.both(l.within(container_base, w.window.base, w.window.base + w.window.size),
                          l.within(container_last, w.window.base, w.window.base + w.window.size));
        hit = l.both(hit, l.below(log_total, l.num(4, max_log + 1)));
        if (w.flows)
          hit = l.both(hit, flow_in(l, p.flows, d.id, w.flows));
        if (w.tilelink_operations) {
          // TileLink 1.8.1 sections 8.2.1 and 8.2.2 have no compare and no byte order field.
          const auto bitwise = l.either(l.eq(sub, 1), l.either(l.eq(sub, 2), l.eq(sub, 3)));
          const auto big_arithmetic =
              l.every(std::array{l.either(is_store, is_load), be, l.inv(bitwise)});
          hit = l.both(hit, l.inv(l.either(is_compare, big_arithmetic)));
        }
        hits.push_back(hit);
      }
      atomic_window_ok =
          l.bind(prefix + ".atomic_window_ok", hits.empty() ? l.bit(0) : l.any(hits));
    }
    std::array<ValueId, 8> alu_arms{};
    for (unsigned k = 0; k < 8; ++k)
      alu_arms[k] = l.num(4, static_cast<unsigned>(awatop_alu_op(k)));
    const auto alu_op = l.by_index(sub, alu_arms);
    const auto cmp_op =
        l.b.select(upper_half, l.num(4, static_cast<unsigned>(AtomicOp::CompareHigh)),
                   l.num(4, static_cast<unsigned>(AtomicOp::CompareLow)));
    const auto op4 = l.b.select(l.either(is_store, is_load), alu_op,
                                l.b.select(is_swap, l.num(4, static_cast<unsigned>(AtomicOp::Swap)),
                                           l.b.select(is_compare, cmp_op, l.num(4, 0))));
    const auto be_bit = l.both(l.either(is_store, is_load), be);
    const auto own_code = l.b.select(is_known, l.b.concat(op4, l.b.concat(be_bit, returns_data)),
                                     l.num(atomic_code_bits, 0));
    a.atomic_is = is_atomic;
    a.atomic_ret = returns_data;
    a.atomic_compare = is_compare;
    a.atomic_code = l.bind(prefix + ".atomic_code", own_code);
    a.atomic_base = container_base;
    a.atomic_total_mask = total_mask;
    legal = l.b.select(is_atomic, atomic_legal, ordinary_legal);
    admitted = l.b.select(is_atomic, l.both(atomic_legal, atomic_window_ok), ordinary_legal);
  }
  a.local_miss = a.missing = a.unmapped = l.bit(0);
  if (p.admitted_windows) {
    // Adjacent admitted windows are compared as one interval; a bound at the edge of the transport
    // address space needs no comparison.
    // Windows of one class mask merge among themselves and admit the burst only when its
    // captured AxID selects a class in that mask.
    std::map<std::uint64_t, std::vector<AddressWindow>> by_mask;
    for (std::size_t k = 0; k < p.admitted_windows->size(); ++k)
      by_mask[p.admitted_flows.empty() ? 0 : p.admitted_flows[k]].push_back(
          (*p.admitted_windows)[k]);
    std::vector<ValueId> maps;
    for (auto &[flow_mask, intervals] : by_mask) {
      std::ranges::sort(intervals, {}, &AddressWindow::base);
      std::vector<AddressWindow> merged;
      for (const auto &window : intervals)
        if (!merged.empty() && merged.back().base + merged.back().size == window.base)
          merged.back().size += window.size;
        else
          merged.push_back(window);
      std::vector<ValueId> held;
      std::ranges::transform(merged, std::back_inserter(held), [&](const AddressWindow &window) {
        return l.within(d.addr, window.base, window.base + window.size);
      });
      if (p.admitted_flows.empty()) {
        maps = std::move(held);
        break;
      }
      maps.push_back(l.both(l.any(held), flow_in(l, p.flows, d.id, flow_mask)));
    }
    const auto phys_mapped = l.any(maps);
    const auto mapped =
        l.bind(prefix + ".route_mapped", p.translation_always || p.translation_by_valid
                                             ? l.either(untranslated_request(l, p, d), phys_mapped)
                                             : phys_mapped);
    if (p.miss_window) {
      const auto miss_ordinary = d.atop ? l.both(l.inv(a.atomic_is), ordinary_legal) : admitted;
      a.missing = l.bind(prefix + ".missing", l.both(miss_ordinary, l.inv(mapped)));
      a.unmapped = d.atop ? l.both(l.inv(a.atomic_is), l.inv(mapped)) : l.inv(mapped);
    }
    if (p.axi3 && !p.slverr_only) {
      // Locked requests never enter the network, even when ordinary misses use a default target.
      // Decode their original start address before choosing the local error response.
      auto lock_mapped = mapped;
      if (!p.axi3_decode_windows.empty()) {
        std::vector<ValueId> hits;
        for (const auto &[window, flow_mask] : p.axi3_decode_windows) {
          auto hit = l.within(d.addr, window.base, window.base + window.size);
          if (flow_mask)
            hit = l.both(hit, flow_in(l, p.flows, d.id, flow_mask));
          hits.push_back(hit);
        }
        lock_mapped = l.any(hits);
      }
      const auto locked = l.both(d.axi3_lock_high, l.inv(d.lock));
      auto miss = l.both(l.both(locked, shape_ok), l.inv(lock_mapped));
      if (p.local_decode_miss)
        miss = l.either(miss, l.both(legal, l.inv(mapped)));
      a.local_miss = l.bind(prefix + ".local_miss", miss);
    } else if (p.local_decode_miss)
      a.local_miss = l.bind(prefix + ".local_miss", l.both(legal, l.inv(mapped)));
    else if (d.atop)
      a.local_miss =
          l.bind(prefix + ".local_miss", l.both(a.atomic_is, l.both(legal, l.inv(mapped))));
    admitted = l.both(admitted, mapped);
  }
  if (w_route && w_route->local_ok) {
    a.local_ok = l.bind(prefix + ".local_ok", l.both(admitted, *w_route->local_ok));
    admitted = l.both(admitted, l.inv(*a.local_ok));
  }
  if (w_route && w_route->local_unsup) {
    a.local_unsupported = l.bind(prefix + ".local_unsup", l.both(admitted, *w_route->local_unsup));
    admitted = l.both(admitted, l.inv(*a.local_unsupported));
  }
  a.admitted = l.bind(prefix + ".admitted", admitted);
  if (w_route && w_route->expand_zero)
    a.expand_zero = l.bind(prefix + ".expand_zero", l.both(a.admitted, *w_route->expand_zero));
  auto sent_val = p.miss_window
                      ? (d.atop ? l.b.select(a.atomic_is, a.admitted, ordinary_legal) : legal)
                      : a.admitted;
  if (a.local_ok)
    sent_val = l.both(sent_val, l.inv(*a.local_ok));
  if (a.local_unsupported)
    sent_val = l.both(sent_val, l.inv(*a.local_unsupported));
  a.sent = sent_val;
  return a;
}

// Internal result {0 success, 1 network_miss, 2 target_error, 4 translation_fault, 5 prefetched,
// 6 okaydirty/defer, 7 unsupported} plus the transport error fold mapped to the AXI response
// encoding. A success with exclusive_okay (when carried) is EXOKAY.
ValueId map_result(logic::Logic &l, ValueId result, ValueId error_fold, bool slverr_only,
                   std::optional<ValueId> exclusive_okay = std::nullopt, unsigned resp_bits = 2,
                   bool write = false, bool transfault = false, bool allow_prefetch = false,
                   bool allow_okaydirty = false, bool allow_defer = false,
                   bool extended_read_ok = false) {
  const auto okay = exclusive_okay ? l.b.select(*exclusive_okay, l.b.constant(resp_bits, 1),
                                                l.b.constant(resp_bits, 0))
                                   : l.b.constant(resp_bits, 0);
  const auto slverr = l.b.constant(resp_bits, 2);
  if (!extended_read_ok && !allow_defer) {
    if (slverr_only)
      return l.b.select(l.either(error_fold, l.inv(l.eq(result, 0))), slverr, okay);
    const auto decerr = l.b.constant(resp_bits, 3);
    auto bad = l.either(error_fold, l.inv(l.eq(result, 0)));
    if (resp_bits == 3 && l.width(result) == 3 && transfault) {
      const auto tf = l.both(l.inv(error_fold), l.eq(result, result_translation_fault));
      return l.b.select(l.eq(result, 1), decerr,
                        l.b.select(tf, l.b.constant(resp_bits, 5), l.b.select(bad, slverr, okay)));
    }
    return l.b.select(l.eq(result, 1), decerr, l.b.select(bad, slverr, okay));
  }
  const auto ok_base = l.eq(result, result_ok);
  const auto decerr = slverr_only ? slverr : l.b.constant(resp_bits, 3);
  if (write) {
    auto out =
        l.b.select(l.eq(result, result_network_miss), decerr, l.b.select(ok_base, okay, slverr));
    if (resp_bits == 3 && l.width(result) == 3 && transfault && !slverr_only)
      out = l.b.select(l.eq(result, result_translation_fault), l.b.constant(3, 5), out);
    if (allow_defer && resp_bits == 3 && l.width(result) == 3) {
      out = l.b.select(l.eq(result, result_defer), l.b.constant(3, 4), out);
      out = l.b.select(l.eq(result, result_unsupported), l.b.constant(3, 7), out);
    }
    return l.b.select(error_fold, slverr, out);
  }
  auto out =
      l.b.select(l.eq(result, result_network_miss), decerr, l.b.select(ok_base, okay, slverr));
  if (l.width(result) == 3) {
    out = l.b.select(l.eq(result, result_prefetched),
                     allow_prefetch && resp_bits == 3 ? l.b.constant(3, 4) : okay, out);
    out = l.b.select(l.eq(result, result_okaydirty),
                     allow_okaydirty && resp_bits == 3 ? l.b.constant(3, 6) : okay, out);
    if (resp_bits == 3 && transfault && !slverr_only)
      out = l.b.select(l.eq(result, result_translation_fault), l.b.constant(3, 5), out);
  }
  return l.b.select(error_fold, slverr, out);
}

// Several bursts in flight on one direction (max_outstanding > 1). The slot table holds one slot
// per burst accepted at the AXI face and not yet answered; the slot number is the burst's Weft tag.
// The ID table holds, per active AXI ID, its destination and the count of its bursts issued and not
// yet answered: every burst of one ID in flight goes to one destination.
struct Tracker {
  unsigned slots = 0, tag_bits = 0;
  bool slot_direct = false;
  bool single_dest = false;
  std::vector<ValueId> valid;
  std::vector<std::map<std::string, ValueId>> fields;
  std::vector<ValueId> count, ids, dests;
  std::vector<ValueId> slot_ids, slot_dests;
  ValueId room, alloc;
  ValueId alloc_hi{}, two_free{};
};
Tracker open_tracker(logic::Logic &l, const std::string &prefix, unsigned slots, unsigned entries,
                     unsigned id_bits, unsigned dest_bits,
                     const std::vector<std::pair<std::string, unsigned>> &fields,
                     bool dual_alloc = false, bool slot_direct = false, bool single_dest = false,
                     unsigned net_dest_bits = 0, const std::vector<ValueId> &kept = {}) {
  Tracker t;
  t.slots = slots;
  t.tag_bits = static_cast<unsigned>(std::bit_width(slots - 1));
  t.slot_direct = slot_direct;
  t.single_dest = single_dest;
  std::vector<ValueId> vacant;
  for (unsigned k = 0; k < slots; ++k) {
    const auto at = prefix + ".s" + std::to_string(k) + ".";
    t.valid.push_back(l.state(at + "valid", 1));
    std::map<std::string, ValueId> slot;
    for (const auto &[name, width] : fields)
      slot[name] = l.state(at + name, width);
    t.fields.push_back(std::move(slot));
    if (slot_direct) {
      if (id_bits)
        t.slot_ids.push_back(l.state(at + "id", id_bits));
      if (!single_dest)
        t.slot_dests.push_back(l.state(at + "dest", net_dest_bits));
    }
    // A kept slot is free but not yet open to a new burst.
    vacant.push_back(k < kept.size() ? l.both(l.inv(t.valid.back()), l.inv(kept[k]))
                                     : l.inv(t.valid.back()));
  }
  const unsigned count_bits = static_cast<unsigned>(std::bit_width(slots));
  if (!slot_direct) {
    for (unsigned j = 0; j < entries; ++j) {
      const auto at = prefix + ".i" + std::to_string(j) + ".";
      t.count.push_back(l.state(at + "count", count_bits));
      if (id_bits)
        t.ids.push_back(l.state(at + "id", id_bits));
      t.dests.push_back(l.state(at + "dest", dest_bits));
    }
  }
  // The lowest free slot takes the next captured burst.
  auto room = l.bit(0);
  auto alloc = l.b.constant(t.tag_bits, 0);
  for (unsigned k = slots; k-- > 0;) {
    room = l.either(room, vacant[k]);
    alloc = l.b.select(vacant[k], l.b.constant(t.tag_bits, k), alloc);
  }
  t.room = l.bind(prefix + ".room", room);
  t.alloc = l.bind(prefix + ".alloc", alloc);
  if (dual_alloc) {
    // The highest free slot pairs with an atomic write without contending with the lowest slot.
    auto alloc_hi = l.b.constant(t.tag_bits, 0);
    for (unsigned k = 0; k < slots; ++k)
      alloc_hi = l.b.select(vacant[k], l.b.constant(t.tag_bits, k), alloc_hi);
    t.alloc_hi = l.bind(prefix + ".alloc_hi", alloc_hi);
    t.two_free = l.bind(prefix + ".two_free", l.both(t.room, l.inv(l.same(t.alloc, t.alloc_hi))));
  }
  return t;
}
// A slot field selected by tag; an empty name selects the slot's taken flag.
ValueId slot_field(logic::Logic &l, const Tracker &t, const std::string &name, ValueId tag) {
  auto at = [&](unsigned k) { return name.empty() ? t.valid[k] : t.fields[k].at(name); };
  auto value = at(0);
  for (unsigned k = 1; k < t.slots; ++k)
    value = l.b.select(l.eq(tag, k), at(k), value);
  return value;
}
// The ID table entries that hold id: at most one, or without AXI IDs the single one, every burst's.
std::vector<ValueId> id_matches(logic::Logic &l, const Tracker &t, ValueId id) {
  std::vector<ValueId> out;
  for (std::size_t j = 0; j < t.count.size(); ++j) {
    auto match = l.inv(l.eq(t.count[j], 0));
    if (!t.ids.empty())
      match = l.both(match, l.b.binary(Op::Equal, t.ids[j], id));
    out.push_back(match);
  }
  return out;
}
// The issue rule: a burst leaves the issue stage when its ID is bound to the burst's own
// destination, or is idle while the ID table has a free entry. In slot-direct mode (when every
// slot can hold a distinct ID and no burst crosses destinations), every issued slot belongs to a
// network burst (local completions hold the issue stage until freed), so slot k is issued iff
// valid[k] && (idle || k != cap_tag), excluding paired read responses.
ValueId tracker_admits(logic::Logic &l, const Tracker &t, const std::string &prefix, ValueId id,
                       ValueId dest, ValueId idle, ValueId cap_tag) {
  if (t.slot_direct) {
    const unsigned dest_w = l.width(dest);
    auto hit = l.bit(0), conflict = l.bit(0);
    for (unsigned k = 0; k < t.slots; ++k) {
      auto issued = l.both(t.valid[k], l.either(idle, l.inv(l.eq(cap_tag, k))));
      // A write's paired R slot does not bind an AR ID to a destination.
      if (const auto pair = t.fields[k].find("is_atomic"); pair != t.fields[k].end())
        issued = l.both(issued, l.inv(pair->second));
      const auto id_eq =
          t.slot_ids.empty() ? issued : l.both(issued, l.b.binary(Op::Equal, t.slot_ids[k], id));
      hit = l.either(hit, id_eq);
      if (t.single_dest) {
        conflict = l.either(conflict, l.both(id_eq, l.inv(l.eq(dest, 0))));
      } else {
        const auto sdest = l.fit(t.slot_dests[k], dest_w);
        conflict = l.either(conflict, l.both(id_eq, l.inv(l.b.binary(Op::Equal, sdest, dest))));
      }
    }
    hit = l.bind(prefix + ".id_hit", hit);
    const auto same = l.bind(prefix + ".id_same", l.both(hit, l.inv(conflict)));
    const auto vacant = l.bind(prefix + ".id_vacant", l.either(t.room, l.inv(idle)));
    return l.either(same, l.both(l.inv(hit), vacant));
  }
  const auto match = id_matches(l, t, id);
  auto hit = l.bit(0), same = l.bit(0), vacant = l.bit(0);
  for (std::size_t j = 0; j < match.size(); ++j) {
    hit = l.either(hit, match[j]);
    same = l.either(same, l.both(match[j], l.b.binary(Op::Equal, t.dests[j], dest)));
    vacant = l.either(vacant, l.eq(t.count[j], 0));
  }
  hit = l.bind(prefix + ".id_hit", hit);
  same = l.bind(prefix + ".id_same", same);
  vacant = l.bind(prefix + ".id_vacant", vacant);
  return l.either(same, l.both(l.inv(hit), vacant));
}
// capture: an address handshake takes slot alloc (its tag) and writes the captured fields. issue:
// the burst of slot issue_tag leaves the issue stage, counted under its ID, binding a new ID to
// dest (with rebind, every ID it issues under), and writes the issued fields. frees: (fire, tag)
// ID triples, each a burst whose answer entered the engine (its last response packet, or a local
// completion taking the face or the staging), released with its slot from its ID's count; two fire
// together only for different IDs. A burst's response beat staged for the AXI face keeps its own
// ID, so a slot lives only as long as the network holds its burst.
struct ExtraSlotFill {
  ValueId fire;
  ValueId tag;
  std::map<std::string, ValueId> values;
};
void close_tracker(logic::Logic &l, const Tracker &t, ValueId capture,
                   const std::map<std::string, ValueId> &captured, ValueId issue, ValueId issue_tag,
                   const std::map<std::string, ValueId> &issued, ValueId id, ValueId dest,
                   bool rebind, const std::vector<std::tuple<ValueId, ValueId, ValueId>> &frees,
                   const std::optional<ExtraSlotFill> &extra_fill = std::nullopt,
                   const std::vector<ValueId> *id_free_enable = nullptr) {
  for (unsigned k = 0; k < t.slots; ++k) {
    const auto fill = l.both(capture, l.eq(t.alloc, k));
    const auto efill = extra_fill ? l.both(extra_fill->fire, l.eq(extra_fill->tag, k)) : ValueId{};
    const auto any_fill = extra_fill ? l.either(fill, efill) : fill;
    const auto mark = l.both(issue, l.eq(issue_tag, k));
    auto release = l.bit(0);
    for (const auto &[fire, tag, freed_id] : frees)
      release = l.either(release, l.both(fire, l.eq(tag, k)));
    l.b.update(t.valid[k],
               l.b.select(any_fill, l.bit(1), l.b.select(release, l.bit(0), t.valid[k])));
    for (const auto &[name, reg] : t.fields[k]) {
      auto next = reg;
      if (const auto it = captured.find(name); it != captured.end())
        next = l.b.select(fill, it->second, next);
      if (extra_fill)
        if (const auto it = extra_fill->values.find(name); it != extra_fill->values.end())
          next = l.b.select(efill, it->second, next);
      if (const auto it = issued.find(name); it != issued.end())
        next = l.b.select(mark, it->second, next);
      l.b.update(reg, next);
    }
    if (t.slot_direct) {
      if (!t.slot_ids.empty())
        l.b.update(t.slot_ids[k], l.b.select(mark, id, t.slot_ids[k]));
      if (!t.slot_dests.empty())
        l.b.update(t.slot_dests[k],
                   l.b.select(mark, l.fit(dest, l.width(t.slot_dests[k])), t.slot_dests[k]));
    }
  }
  if (t.slot_direct)
    return;
  const auto match = id_matches(l, t, id);
  std::vector<std::vector<ValueId>> finished;
  for (const auto &[fire, tag, freed_id] : frees)
    finished.push_back(id_matches(l, t, t.ids.empty() ? id : freed_id));
  const auto hit = std::accumulate(match.begin(), match.end(), l.bit(0),
                                   [&](ValueId any, ValueId m) { return l.either(any, m); });
  // A new ID takes the lowest free entry.
  auto earlier = l.bit(0);
  for (std::size_t j = 0; j < t.count.size(); ++j) {
    const auto vacant = l.eq(t.count[j], 0);
    const auto take = l.both(l.inv(hit), l.both(vacant, l.inv(earlier)));
    earlier = l.either(earlier, vacant);
    const auto up = l.both(issue, l.either(match[j], take));
    auto down = l.bit(0);
    for (std::size_t f = 0; f < frees.size(); ++f) {
      auto fire = std::get<0>(frees[f]);
      if (id_free_enable && f < id_free_enable->size())
        fire = l.both(fire, (*id_free_enable)[f]);
      down = l.either(down, l.both(fire, finished[f][j]));
    }
    l.b.update(t.count[j],
               l.b.select(l.both(up, l.inv(down)), l.inc(t.count[j]),
                          l.b.select(l.both(down, l.inv(up)), l.dec(t.count[j]), t.count[j])));
    const auto bind = l.both(issue, rebind ? l.either(match[j], take) : take);
    if (!t.ids.empty())
      l.b.update(t.ids[j], l.b.select(bind, id, t.ids[j]));
    l.b.update(t.dests[j], l.b.select(bind, dest, t.dests[j]));
  }
}
// Destination of a captured burst: the target whose routing window holds the start address, the
// network's miss target when no window holds it, and the local completion (index
// destinations.size()) for an admission failure. The same windows and miss rule drive the network's
// request routing. With admission windows an admitted address lies in one of them, so only the
// windows inside them are compared, and the last one needs no comparison unless an admitted page
// is shared (crossing), where last is the destination of the burst's last beat.
std::pair<ValueId, ValueId> destination(logic::Logic &l, const Axi4InitiatorProfile &p,
                                        const Descriptor &d, const Admission &a,
                                        unsigned transport_address_bits,
                                        const std::string &prefix) {
  const auto targets = p.destination_count();
  const unsigned width = std::max(1U, static_cast<unsigned>(std::bit_width(targets)));
  std::vector<unsigned> compared;
  for (unsigned k = 0; k < p.destinations.size(); ++k)
    if (const auto &w = p.destinations[k];
        std::ranges::find(p.hidden_destinations, k) == p.hidden_destinations.end() &&
        (!p.admitted_windows || std::ranges::any_of(*p.admitted_windows, [&](const auto &x) {
          return w.base >= x.base && w.base + w.size <= x.base + x.size;
        })))
      compared.push_back(k);
  unsigned fallback = p.miss_destination ? *p.miss_destination : targets;
  if (p.admitted_windows && !compared.empty() && !p.crossing && p.stripe_destinations.empty() &&
      (p.destination_flows.empty() || p.destination_flows[compared.back()] == 0)) {
    fallback = compared.back();
    compared.pop_back();
  }
  const unsigned w = transport_address_bits + 1;
  auto decode = [&](ValueId address) {
    const auto wide = l.zext(address, w);
    std::vector<ValueId> hits, values;
    for (auto k : compared) {
      const auto &x = p.destinations[k];
      auto hit =
          l.both(l.inv(l.below(wide, l.num(w, x.base))), l.below(wide, l.num(w, x.base + x.size)));
      if (k < p.destination_flows.size() && p.destination_flows[k] != 0)
        hit = l.both(hit, flow_in(l, p.flows, d.id, p.destination_flows[k]));
      hits.push_back(hit);
      values.push_back(l.b.constant(width, k));
    }
    auto out = l.first_hit(hits, values, l.b.constant(width, fallback));
    for (const auto &sd : p.stripe_destinations) {
      if (sd.hidden)
        continue;
      std::vector<unsigned> table(sd.members);
      std::iota(table.begin(), table.end(), sd.base_dest);
      const auto dest = mapping_decode::member_table(l.b, address, sd.stripe_bits, table, width);
      if (sd.window.size == (std::uint64_t{1} << transport_address_bits) && !sd.flows) {
        out = dest;
      } else {
        auto hit = sd.window.size == (std::uint64_t{1} << transport_address_bits)
                       ? l.bit(1)
                       : mapping_decode::stripe_hit(l.b, address, transport_address_bits, sd.window,
                                                    sd.stripe_bits, sd.members);
        if (sd.flows)
          hit = l.both(hit, flow_in(l, p.flows, d.id, sd.flows));
        out = l.b.select(hit, dest, out);
      }
    }
    return out;
  };
  // A miss sent as an error request goes to the miss window's target.
  auto other = l.b.constant(width, targets);
  if (p.miss_window)
    other = l.b.select(a.missing, l.b.constant(width, *p.miss_destination), other);
  const auto with_translation = [&](ValueId phys) {
    if (!(p.translation_always || p.translation_by_valid) || !p.translation_destination)
      return phys;
    return l.b.select(l.both(a.admitted, untranslated_request(l, p, d)),
                      l.b.constant(width, *p.translation_destination), phys);
  };
  const auto first =
      l.bind(prefix + ".dest", with_translation(l.b.select(a.admitted, decode(d.addr), other)));
  auto last_dest = first;
  if (p.crossing) {
    // The last beat: FIXED at the start, INCR span bytes past the aligned start, WRAP that within
    // its container (span plus one beat).
    const auto start = l.zext(d.addr, w), span = l.zext(a.span, w), bytes = l.pow2(d.size, w, 7);
    const auto mask = l.pick(l.eq(d.burst, 2), l.either(span, l.minus(bytes, l.num(w, 1))),
                             l.num(w, (std::uint64_t{1} << w) - 1));
    const auto ahead = l.both(l.plus(l.floor(start, bytes), span), mask);
    const auto last = l.pick(l.eq(d.burst, 0), start,
                             l.either(l.both(start, l.b.unary(Op::BitNot, mask, w)), ahead));
    last_dest = l.bind(prefix + ".last_dest",
                       with_translation(l.pick(
                           a.admitted, decode(l.b.slice(last, 0, transport_address_bits)), other)));
    if (d.atop)
      last_dest = l.pick(a.atomic_is, first, last_dest);
  }
  return {first, last_dest};
}

// The destination an ID binds to in the engine. With a late binding only a local completion differs
// from the network: the merger keeps the order between network destinations.
std::pair<ValueId, ValueId> bound_destination(logic::Logic &l, const Axi4InitiatorProfile &p,
                                              const std::pair<ValueId, ValueId> &dest) {
  if (!p.late_id_binding)
    return dest;
  const auto targets = p.destination_count();
  const auto local = l.eq(dest.first, targets);
  const auto width = l.width(dest.first);
  const auto kind = l.b.select(local, l.b.constant(width, targets), l.b.constant(width, 0));
  return {kind, kind};
}

// One direction's captured descriptor: each field in a "<dir>.desc.<f>" register loaded by the
// address handshake (or the start of a held burst) and viewed as the face value while `pass` holds
// — an idle or fresh engine passes a handshake straight through: the request reads the face in the
// handshake cycle (it depends on the source side only, never on a ready), and a request not taken
// waits in the descriptor registers loaded by that handshake. The tracked burst's slot tag gets
// the same treatment ("<dir>.tag").
struct CapturedDescriptor {
  Descriptor d{};
  // The AxID register of the burst in service (the face value while `pass` holds is in d.id).
  ValueId id_reg{};
  ValueId addr32{}, tag{}, addr_reg{}, burst_reg{}, echo_reg{}, tag_op_reg{}, persist_reg{};
};
CapturedDescriptor capture_descriptor(logic::Logic &l, const Axi4InitiatorProfile &p,
                                      const Tracker &track, const std::string &dir, ValueId fire,
                                      std::optional<ValueId> pass, bool multi,
                                      const AddressFace &face, bool lean_held = false) {
  CapturedDescriptor cap;
  if (multi) {
    cap.tag = l.state(dir + ".tag", track.tag_bits);
    l.b.update(cap.tag, l.b.select(fire, track.alloc, cap.tag));
  }
  const unsigned transport_address_bits =
      p.transport_address_bits ? p.transport_address_bits : std::max(32U, p.address_bits);
  cap.addr32 = p.address_bits < transport_address_bits
                   ? l.b.unary(Op::ZeroExtend, face.addr, transport_address_bits)
                   : face.addr;
  // An AXI4-Lite access always uses the full bus width (AMBA AXI IHI0022H
  // B1.1): the address bits below the bus width are cleared before any
  // admission, window or 4 KiB check and before the start address is carried,
  // so an unaligned AxADDR addresses its containing word. WSTRB alone selects
  // the written bytes (A3.4) and is not checked against the cleared bits; a
  // read returns the whole word.
  if (p.lite)
    cap.addr32 = l.b.binary(
        Op::BitAnd, cap.addr32,
        l.b.constant(transport_address_bits, (std::uint64_t{1} << transport_address_bits) -
                                                 (p.apb ? p.apb_data_bits / 8 : p.data_bits / 8)));
  // An APB manager holds its transfer on the face until PREADY (AMBA APB IHI0024 3.1), and the
  // engine answers it only after the burst has left: the face is the descriptor.
  // With port pipes and multiple bursts (without mode windows or AXI5 stateful descriptors),
  // AW/AR stay held in the port pipe while issuing, so only local-completion fields need
  // engine registers.
  auto capture = [&](const std::string &field, unsigned width, ValueId value) {
    if (p.apb && !multi)
      return value;
    if (lean_held && field != "id" && field != "echo" && !(dir == "rr" && field == "len")) {
      if (field == "addr" || field == "burst" || field == "len" || field == "lock" ||
          field == "size" || field == "coherent" || field == "user")
        return l.bind(dir + ".desc." + field, value);
      return value;
    }
    const auto reg = l.state(dir + ".desc." + field, width);
    if (field == "id")
      cap.id_reg = reg;
    if (field == "addr")
      cap.addr_reg = reg;
    if (field == "burst")
      cap.burst_reg = reg;
    if (field == "echo")
      cap.echo_reg = reg;
    if (field == "tag_op")
      cap.tag_op_reg = reg;
    if (field == "persist")
      cap.persist_reg = reg;
    l.b.update(reg, l.b.select(fire, value, reg));
    return pass ? l.b.select(*pass, value, reg) : value;
  };
  cap.d.addr = capture("addr", transport_address_bits, cap.addr32);
  cap.d.len = capture("len", p.axi_len_bits, face.len);
  cap.d.size = capture("size", 3, face.size);
  cap.d.burst = capture("burst", 2, face.burst);
  const auto lock = capture("lock", p.axi3 ? 2 : 1, face.lock);
  cap.d.lock = p.axi3 ? l.b.slice(lock, 0, 1) : lock;
  if (p.axi3)
    cap.d.axi3_lock_high = l.b.slice(lock, 1, 1);
  cap.d.cache = capture("cache", 4, face.cache);
  cap.d.prot = capture("prot", 3, face.prot);
  cap.d.id = p.id_bits ? capture("id", p.id_bits, face.id) : face.id;
  if (!p.id_bits)
    cap.id_reg = face.id;

  if (p.user_bits)
    cap.d.user = capture("user", p.user_bits, face.user);
  if (p.audit_bits)
    cap.d.audit = capture("audit", p.audit_bits, face.audit);
  if (p.level_bits)
    cap.d.level = p.axqos_map.empty() ? face.level : capture("level", p.level_bits, face.level);
  if (face.coherent)
    cap.d.coherent = capture("coherent", 1, *face.coherent);
  if (p.mte != Axi5Tagging::None)
    cap.d.tag_op = capture("tag_op", 2, face.tag_op);
  if (const auto bits = p.echo.bits(dir == "wr"))
    cap.d.echo = capture("echo", bits, face.echo);
  if (face.atop)
    cap.d.atop = capture("atop", atomic_code_bits, *face.atop);
  if (dir == "wr" && p.axi5_ports.has_dataless_write())
    cap.d.dataless = capture("dataless", 1, face.dataless);
  if (dir == "wr" && p.axi5_ports.write_cmo && p.axi5_ports.persist_cmo)
    cap.d.persist = capture("persist", 1, face.persist);
  return cap;
}

// A decode miss sent as an error request: its address moved into the miss window, keeping the
// offset in a 4 KiB page when the window holds whole pages.
ValueId missed(logic::Logic &l, const Axi4InitiatorProfile &p, ValueId missing, ValueId address,
               ValueId value) {
  if (!p.miss_window)
    return value;
  if (p.miss_kept) {
    const auto width = l.width(address);
    const auto low =
        l.num(width, p.miss_kept->bits &
                         (width >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << width) - 1));
    return l.pick(
        missing,
        l.either(l.num(width, p.miss_kept->base & ~p.miss_kept->bits), l.both(address, low)),
        value);
  }
  return l.pick(missing, l.moved_to_miss(*p.miss_window, address), value);
}

// A request's record field (Axi4InitiatorProfile::record_bits). A FIXED burst counts whole words.
ValueId record_field(logic::Logic &l, const Axi4InitiatorProfile &p, const Descriptor &d,
                     const Admission &a) {
  const auto width = p.record_bits - 1;
  const auto word_size = l.num(3, static_cast<unsigned>(std::countr_zero(p.data_bits / 8)));
  const auto fixed = l.eq(d.burst, 0);
  const auto size = l.pick(fixed, word_size, d.size);
  auto wide = l.fit(d.len, width), low = l.num(width, 0);
  for (unsigned n = 1; n < 8; ++n) {
    const auto shifted = n < width
                             ? l.b.concat(l.b.slice(l.fit(d.len, width), 0, width - n), l.num(n, 0))
                             : l.num(width, 0);
    wide = l.pick(l.eq(size, n), shifted, wide);
    low = l.pick(l.eq(size, n), l.num(width, (std::uint64_t{1} << std::min(n, width)) - 1), low);
  }
  const auto offset = l.pick(fixed, l.num(width, 0), l.both(l.fit(d.addr, width), low));
  return l.b.concat(l.both(a.unmapped, d.lock), l.minus(l.either(wide, low), offset));
}

// The request fields carrying the captured descriptor, in contract order (message.hpp). The tag
// is the burst's slot, zero-extended to the Weft field; zero with one burst per direction.
void request_descriptor_fields(logic::Logic &l, const Axi4InitiatorProfile &p,
                               std::map<std::string, ValueId> &rq, const Descriptor &d,
                               const Admission &a, ValueId write, ValueId length,
                               std::optional<ValueId> tag_slot,
                               std::optional<ValueId> atomic_field = std::nullopt,
                               std::optional<ValueId> pair_tag = std::nullopt) {
  rq["write"] = write;
  rq["protection"] = d.prot;
  rq["length"] = l.fit(length, p.packet_bits());
  rq["size"] = d.size;
  rq["burst"] = d.burst;
  rq["cache"] = d.cache;
  if (p.exclusive)
    rq["lock"] = a.locked;
  if (p.atomic)
    rq["atomic"] = atomic_field ? *atomic_field : l.b.constant(atomic_code_bits, 0);
  if (p.user_bits)
    rq["user"] = d.user;
  if (p.record_bits)
    rq["record"] = record_field(l, p, d, a);
  if (p.audit_bits)
    rq["audit"] = d.audit;
  if (p.start_address)
    rq["start_address"] = missed(l, p, a.unmapped, d.addr, d.addr);
  if (p.tag_bits)
    rq["tag"] = tag_slot ? (p.tag_bits > l.b.ir.values.at(tag_slot->index).width
                                ? l.b.unary(Op::ZeroExtend, *tag_slot, p.tag_bits)
                                : *tag_slot)
                         : l.b.constant(p.tag_bits, 0);
  if (p.pair_tag_bits)
    rq["pair_tag"] =
        pair_tag ? l.fit(*pair_tag, p.pair_tag_bits) : l.b.constant(p.pair_tag_bits, 0);
  if (p.id_bits)
    rq["id"] = d.id;
  if (p.source_bits)
    rq["source"] = l.b.constant(p.source_bits, 0);
  if (p.level_bits)
    rq["level"] = d.level;
  rq["count"] = select_size(l, d.size, size_steps(p.data_bits), burst_count_bits(p.data_bits));
  rq["ends"] = beat_ends(l, rq.at("address"), d.size, p.data_bits / 8); // message.hpp point 4
  rq["wrap_end"] = l.b.constant(1, 0); // a write beat's is set beside its address
  rq["error"] = a.unmapped;
}

void initiator_width_errors(const Axi4InitiatorProfile &profile, std::vector<Diagnostic> &errors) {
  if (!valid_name(profile.name))
    errors.push_back(initiator_error("NCL_AXI4_INITIATOR_NAME", "name",
                                     "The module name suffix must be a valid identifier"));
  if ((profile.data_bits != 32 && profile.data_bits != 64 && profile.data_bits != 128 &&
       profile.data_bits != 256 && profile.data_bits != 512 && profile.data_bits != 1024) ||
      (profile.lite && profile.data_bits > 64))
    errors.push_back(initiator_error(
        "NCL_AXI4_INITIATOR_DATA_WIDTH", "data_bits",
        "AXI4 ingress supports 32/64/128/256/512/1024 data bits; Lite remains 32/64"));
  const unsigned address_minimum = profile.apb ? 1U : profile.lite ? 2U : 1U;
  if (profile.address_bits < address_minimum || profile.address_bits > 48)
    errors.push_back(
        initiator_error("NCL_AXI4_INITIATOR_ADDRESS_WIDTH", "address_bits",
                        "Ingress addresses support 1..48 bits; AXI4-Lite requires at least 2"));
  if (profile.transport_address_bits &&
      (profile.address_bits < (profile.apb                          ? 1U
                               : (profile.lite || profile.tilelink) ? 2U
                                                                    : 12U) ||
       profile.transport_address_bits < std::max(32U, profile.address_bits) ||
       profile.transport_address_bits > 48))
    errors.push_back(initiator_error(
        "NCL_AXI4_INITIATOR_ADDRESS_WIDTH", "transport_address_bits",
        "Explicit transport requires the protocol source minimum (APB 1, Lite 2, AXI4 12) "
        "and a containing 32..48-bit path"));
  if (profile.id_bits > 16)
    errors.push_back(initiator_error("NCL_AXI4_INITIATOR_ID_WIDTH", "id_bits",
                                     "The full AXI4 ingress profile supports 0..16 ID bits"));
  if (profile.axi_len_bits < 4 || profile.axi_len_bits > 8)
    errors.push_back(initiator_error("NCL_AXI4_INITIATOR_LEN_WIDTH", "axi_len_bits",
                                     "The AxLEN field width must be 4 to 8"));
  if (profile.packet_bits() < profile.axi_len_bits || profile.packet_bits() > 10)
    errors.push_back(initiator_error("NCL_AXI4_INITIATOR_LEN_WIDTH", "packet_len_bits",
                                     "Packet length requires AxLEN width through 10 bits"));
  if (profile.result_bits != 2 && profile.result_bits != 3)
    errors.push_back(initiator_error("NCL_AXI4_INITIATOR_RESULT_WIDTH", "result_bits",
                                     "Internal response result width must be 2 or 3"));
}

void initiator_ahb5_errors(const Axi4InitiatorProfile &profile, std::vector<Diagnostic> &errors) {
  if ((profile.ahb5 && (!profile.ahb || profile.ahb5_metadata_bits < 8 + profile.hmaster_bits)) ||
      profile.hmaster_bits > 32 || (profile.hprot_bits != 4 && profile.hprot_bits != 7) ||
      (!profile.ahb5 && (profile.hprot_bits != 4 || profile.hnonsec)) ||
      (profile.ahb5_pair && profile.ahb5_metadata_bits < 8) ||
      profile.user_bits < profile.ahb5_user_bits())
    errors.push_back(
        initiator_error("NCL_AXI4_INITIATOR_AHB", "ahb5",
                        "AHB5 needs an AHB face and request metadata for HPROT and HMASTER"));
  // HWUSER and HRUSER carry one group per data byte; only AHB5 and APB5 faces have them.
  const unsigned face_bytes = profile.apb ? profile.apb_data_bits / 8 : profile.data_bits / 8;
  if (profile.hexcl && !profile.ahb5)
    errors.push_back(
        initiator_error("NCL_AXI4_INITIATOR_AHB", "hexcl", "HEXCL needs an AHB5 face"));
  if (profile.data_user_port_bits &&
      ((!profile.ahb5 && profile.apb != Protocol::Apb5) ||
       profile.data_user_port_bits != face_bytes * profile.byte_groups.user))
    errors.push_back(
        initiator_error("NCL_AXI4_INITIATOR_AHB", "data_user_port_bits",
                        "A data user port needs an AHB5 or APB5 face and one group per face byte"));
}
void initiator_axi5_errors(const Axi4InitiatorProfile &profile, std::vector<Diagnostic> &errors) {
  const auto &ports = profile.axi5_ports;
  const bool face = profile.lite || profile.apb || profile.ahb || profile.tilelink;
  const auto &a = profile.axi5_attributes;
  // A TL-UH face sends atomic transactions and has no other AXI5 request port.
  auto face_ports = ports;
  face_ports.atomic = ports.atomic && !profile.tilelink_uh;
  if ((face && face_ports != Axi5RequestPorts{}) ||
      (ports.prot && (ports.priv_inst || ports.pas)) ||
      (ports.mpam != 0 && ports.mpam != 11 && ports.mpam != 14) || ports.subsystem_id > 8 ||
      profile.user_bits < profile.ahb5_user_bits() + a.bits() ||
      (a.mpam != 0 && a.mpam != 11 && a.mpam != 14) || (a.mpam && a.mpam < ports.mpam) ||
      (a.nsaid != 0 && a.nsaid != 4) || (a.pbha != 0 && a.pbha != 4) ||
      (a.subsystem_id && a.subsystem_id < ports.subsystem_id) ||
      (a.subsystem_id && !ports.subsystem_id &&
       a.subsystem_id < static_cast<unsigned>(std::bit_width(ports.subsystem_value))) ||
      (a.domain != 0 && a.domain != 2) || a.snoop > 5 ||
      (a.snoop == 1 && !a.domain && !ports.any_extended_write_op()) ||
      (a.cmo != 0 && (a.cmo < 2 || a.cmo > 4)) || (a.cmo_type != 0 && a.cmo_type != 2) ||
      (a.stash_nid != 0 && a.stash_nid != 12) || (a.stash_lpid != 0 && a.stash_lpid != 6) ||
      (ports.read_cmo && (!ports.read_snoop || !a.cmo)) || ports.mmu_sid > 32 ||
      ports.mmu_ssid > 20 || (ports.mmu_atst && ports.mmu_flow) ||
      ((ports.mmu_valid || ports.mmu_sid || ports.mmu_ssid || ports.mmu_atst || ports.mmu_flow ||
        ports.mmu_always_valid) &&
       !ports.mmu_secsid) ||
      (ports.mmu_valid && ports.mmu_always_valid) || a.mmu_valid > 1 || a.mmu_secsid > 1 ||
      a.mmu_sid > 32 || a.mmu_ssid == 1 || a.mmu_ssid > 21 ||
      (a.mmu_flow != 0 && a.mmu_flow != 2) || (a.mmu_sid && a.mmu_sid < ports.mmu_sid) ||
      (a.mmu_ssid && ports.mmu_ssid && a.mmu_ssid < 1U + ports.mmu_ssid) ||
      (profile.translation_always && profile.translation_by_valid) ||
      (profile.translation_by_valid && !a.mmu_valid) ||
      (profile.translation_destination &&
       *profile.translation_destination >= profile.destinations.size()) ||
      (profile.bresp_bits != 2 && profile.bresp_bits != 3) || (profile.bresp_bits == 3 && face) ||
      (profile.rresp_bits != 2 && profile.rresp_bits != 3) || (profile.rresp_bits == 3 && face) ||
      (ports.atomic && (!profile.read || !profile.write)))
    errors.push_back(initiator_error(
        "NCL_AXI4_INITIATOR_AXI5", "axi5_ports",
        "AXI5 request ports need a full AXI face and request attributes that hold them"));
}
void initiator_capacity_errors(const Axi4InitiatorProfile &profile,
                               std::vector<Diagnostic> &errors) {
  if (!profile.read)
    errors.push_back(initiator_error("NCL_AXI4_INITIATOR_DIRECTION", "read",
                                     "Write-only initiators are unsupported; only read-write "
                                     "and read-only sockets are provided"));
  const auto total_dests = profile.destination_count();
  const unsigned ab = profile.transport_address_bits ? profile.transport_address_bits
                                                     : std::max(32U, profile.address_bits);
  const bool bad_stripe_dest =
      std::ranges::any_of(profile.stripe_destinations, [&](const StripeDestination &sd) {
        if (sd.members < 2 || sd.members > max_destinations || !std::has_single_bit(sd.members) ||
            sd.base_dest > total_dests || sd.members > total_dests - sd.base_dest)
          return true;
        const unsigned shift = sd.stripe_bits + static_cast<unsigned>(std::countr_zero(sd.members));
        if (shift > ab)
          return true;
        const auto stride = std::uint64_t{1} << shift;
        const auto limit = std::uint64_t{1} << ab;
        return !sd.window.size || sd.window.base >= limit ||
               sd.window.size > limit - sd.window.base || sd.window.base % stride ||
               sd.window.size % stride;
      });
  if (profile.max_outstanding == 0 || profile.max_outstanding > 64)
    errors.push_back(initiator_error("NCL_AXI4_INITIATOR_CAPACITY", "max_outstanding",
                                     "The outstanding capacity must be 1 to 64"));
  else if ((profile.miss_window && !profile.admitted_windows) || bad_stripe_dest ||
           (profile.max_outstanding > 1 &&
            (total_dests == 0 || total_dests > max_destinations ||
             profile.miss_destination.has_value() !=
                 (!profile.admitted_windows || profile.miss_window) ||
             (profile.miss_destination && *profile.miss_destination >= total_dests))))
    errors.push_back(initiator_error(
        "NCL_AXI4_INITIATOR_CAPACITY", "max_outstanding",
        "A miss window needs admission windows; multiple outstanding bursts need 1..256 "
        "destination windows and a miss destination exactly when misses go to the network"));
  if (profile.tag_bits > 6 ||
      (profile.max_outstanding > 1 && profile.max_outstanding <= 64 && profile.tag_bits &&
       profile.tag_bits < static_cast<unsigned>(std::bit_width(profile.max_outstanding - 1))))
    errors.push_back(initiator_error(
        "NCL_AXI4_INITIATOR_CAPACITY", "tag_bits",
        "The Weft tag field must number every burst in flight and is at most 6 bits"));
  if (profile.pair_tag_bits > 6 || (profile.pair_tag_bits && !profile.atomic) ||
      (profile.atomic && profile.max_outstanding > 1 && profile.max_outstanding <= 64 &&
       profile.pair_tag_bits &&
       profile.pair_tag_bits < static_cast<unsigned>(std::bit_width(profile.max_outstanding - 1))))
    errors.push_back(initiator_error(
        "NCL_AXI4_INITIATOR_CAPACITY", "pair_tag_bits",
        "The Weft pair tag field requires atomic transport and must number every burst in flight"));
  if (profile.apb &&
      (!profile.lite || !profile.read || !profile.write || profile.data_bits != 32 ||
       profile.max_outstanding != 1 || profile.address_bits > 32 ||
       (profile.apb_data_bits != 8 && profile.apb_data_bits != 16 && profile.apb_data_bits != 32) ||
       (*profile.apb != Protocol::Apb5 && *profile.apb != Protocol::Apb4 &&
        *profile.apb != Protocol::Apb3)))
    errors.push_back(initiator_error(
        "NCL_AXI4_INITIATOR_APB", "apb",
        "An APB face needs a read-write 32-bit Lite engine with at most 32 address bits and "
        "APB5, APB4 or APB3"));
  if (profile.ahb && (profile.lite || profile.apb || !profile.read || !profile.write ||
                      profile.max_outstanding != 1 || profile.address_bits < 12))
    errors.push_back(initiator_error(
        "NCL_AXI4_INITIATOR_AHB", "ahb",
        "An AHB face needs a read-write full AXI4 engine with one burst per direction and at "
        "least 12 address bits"));
  initiator_ahb5_errors(profile, errors);
  initiator_axi5_errors(profile, errors);
  if (profile.axi3 && (profile.lite || profile.apb || profile.ahb))
    errors.push_back(initiator_error("NCL_AXI4_INITIATOR_AXI3", "axi3",
                                     "AXI3 ports need a full AXI4 engine without another face"));
}

void initiator_window_errors(const Axi4InitiatorProfile &profile, std::vector<Diagnostic> &errors) {
  const unsigned transport_address_bits = profile.transport_address_bits
                                              ? profile.transport_address_bits
                                              : std::max(32U, profile.address_bits);
  if (profile.admitted_windows) {
    const auto limit = std::uint64_t{1} << transport_address_bits;
    const auto alignment =
        profile.lite ? (profile.apb ? profile.apb_data_bits : profile.data_bits) / 8 : 4096U;
    if (std::ranges::any_of(*profile.admitted_windows, [&](const auto &w) {
          return !w.size || w.base >= limit || w.size > limit - w.base || w.base % alignment ||
                 w.size % alignment;
        }))
      errors.push_back(
          initiator_error("NCL_AXI4_INITIATOR_ROUTE_WINDOW", "admitted_windows",
                          "Admission windows must fit the transport address range and align to "
                          "source words for APB/AXI4-Lite or 4 KiB blocks for full AXI4"));
  }
}

// One initiator lowering: the builder, the resolved profile and the shared derived constants,
// plus the APB face values the face capture hands to the tail.
struct InitiatorLowering {
  InitiatorLowering(logic::Logic &logic, const Axi4InitiatorProfile &profile)
      : l(logic), p(profile),
        transport_address_bits(p.transport_address_bits ? p.transport_address_bits
                                                        : std::max(32U, p.address_bits)),
        largest_size(p.data_bits == 1024  ? 7
                     : p.data_bits == 512 ? 6
                     : p.data_bits == 256 ? 5
                     : p.data_bits == 128 ? 4
                                          : 3),
        be_bits(p.data_bits / 8), face_bytes(p.apb ? p.apb_data_bits / 8 : be_bits),
        lite_size(p.apb ? std::countr_zero(face_bytes) : (p.data_bits == 64 ? 3U : 2U)),
        one(l.bit(1)), zero(l.bit(0)),
        burst{p.id_bits, p.packet_bits(), p.start_address, transport_address_bits},
        multi(p.max_outstanding > 1), held(!p.lite && !p.apb && !p.ahb && p.port_pipes),
        dest_bits(std::max(1U, static_cast<unsigned>(std::bit_width(p.destination_count())))),
        // An AXI4-Lite face carries no AXI ID: all its transactions share one ordering key per
        // direction. A full face binds every ID it can have in flight.
        id_entries(p.bound_ids
                       ? p.bound_ids
                       : std::min(p.max_outstanding, p.lite ? 1U : 1U << std::min(p.id_bits, 6U))) {
    burst.exclusive = p.exclusive;
    burst.tag_bits = p.tag_bits;
    burst.user_bits = p.user_bits;
    burst.record_bits = p.record_bits;
    burst.audit_bits = p.audit_bits;
    burst.response_user_bits = p.response_user_bits;
    burst.data_user_bits_per_byte = p.data_user_bits_per_byte;
    burst.level_bits = p.level_bits;
    burst.result_bits = p.result_bits;
    burst.memory_tags = p.memory_tags;
    burst.tag_match = p.tag_match;
    burst.atomic = p.atomic;
    burst.pair_tag_bits = p.pair_tag_bits;
    // Bound constants double as designated fault-injection anchors.
    l.bind("c.zero", zero);
    l.bind("c.one", one);
  }

  logic::Logic &l;
  const Axi4InitiatorProfile &p;
  const unsigned transport_address_bits, largest_size;
  const unsigned be_bits, face_bytes, lite_size;
  const ValueId one, zero;
  BurstProfile burst;
  // Multiple outstanding bursts: a slot table and an ID table per direction.
  const bool multi;
  // A full AXI4 or AXI3 port engine leaves AW and AR in the port pipe until the burst leaves the
  // issue stage: AR as its request goes, AW with its last W beat. The engine starts the burst
  // from the face (start; with several bursts it takes its slot then), and with one burst per
  // direction starts the next one in the cycle the previous burst's B or last R beat leaves.
  const bool held;
  const unsigned dest_bits, id_entries;
  // The engine's AXI inputs and outputs behind an APB or AHB face.
  std::map<std::string, ValueId> face_in, face_out;
  // The face's data user bits (PWUSER or HWUSER in, PRUSER or HRUSER staged), one group of
  // ByteGroups::user bits per byte.
  ValueId apb_access{}, apb_read_address{}, face_wuser{}, face_ruser{};
  // The AXI5 W data side ports and the staged R beat's byte groups (Axi4InitiatorProfile::
  // carry_groups), plus MTE WTAG/WTAGUPDATE and staged R granules.
  std::optional<ValueId> w_wuser, w_wpoison, w_wtrace, r_rsp_groups;
  std::optional<ValueId> w_wtag, w_wtagupdate, w_b_tagmatch, w_b_persist, r_rsp_granules;
  void data_side_inputs() {
    if (p.data_ports.user)
      w_wuser = axi_input("wuser", p.data_ports.user);
    if (p.data_ports.poison)
      w_wpoison = axi_input("wpoison", (be_bits + 7) / 8);
    if (p.data_ports.trace)
      w_wtrace = axi_input("wtrace", 1);
    if (p.mte != Axi5Tagging::None) {
      w_wtag = axi_input("wtag", tag_granules_width(be_bits, true));
      w_wtagupdate = axi_input("wtagupdate", tag_granule_count(be_bits));
    }
  }
  ValueId write_granules() {
    const unsigned gcount = tag_granule_count(be_bits);
    std::optional<ValueId> out;
    for (unsigned g = 0; g < gcount; ++g) {
      const auto grp = l.b.concat(l.b.slice(*w_wtagupdate, g, 1), l.b.slice(*w_wtag, g * 4, 4));
      out = out ? l.b.concat(grp, *out) : grp;
    }
    return *out;
  }
  // A W beat's byte groups from its data side ports: zero for an unstrobed byte, and for a part
  // the network does not carry or the face does not have.
  ValueId write_groups() {
    const auto &g = p.byte_groups;
    return groups::compose(l, g, be_bits, g.user ? w_wuser : std::nullopt,
                           g.poison ? w_wpoison : std::nullopt, g.trace ? w_wtrace : std::nullopt,
                           w_wstrb);
  }
  // RUSER (the response user field low, the data user bits of the beat's groups above), RPOISON,
  // RTRACE and RTAG of the R face. A failed or local beat (rresp[1]) returns zero groups and RTAG.
  void read_group_outputs(ValueId local, ValueId rresp, ValueId request = {}) {
    const auto rresp_fail = [&] {
      return p.rresp_bits == 2
                 ? l.b.slice(rresp, 1, 1)
                 : (p.extended_read_ok ? l.pick(l.b.slice(rresp, 2, 1), l.b.slice(rresp, 0, 1),
                                                l.b.slice(rresp, 1, 1))
                                       : l.either(l.b.slice(rresp, 1, 1), l.b.slice(rresp, 2, 1)));
    };
    if (!p.data_ports.any()) {
      user_output("ruser", r_rsp_user, local);
      if (p.mte != Axi5Tagging::None) {
        const auto fail = l.either(local, rresp_fail());
        axi_output("rtag",
                   r_rsp_granules
                       ? l.pick(fail, l.num(tag_granules_width(be_bits, true), 0), *r_rsp_granules)
                       : l.num(tag_granules_width(be_bits, true), 0));
      }
      return;
    }
    const auto &g = p.byte_groups;
    const auto fail = l.either(local, rresp_fail());
    const auto staged =
        r_rsp_groups ? l.pick(fail, l.num(be_bits * g.bits(), 0), *r_rsp_groups) : ValueId{};
    if (p.data_ports.user || p.response_user_port_bits) {
      std::optional<ValueId> ruser;
      if (p.response_user_port_bits)
        ruser = l.b.select(local, l.b.constant(p.response_user_port_bits, 0),
                           r_rsp_user ? l.fit(*r_rsp_user, p.response_user_port_bits)
                                      : l.b.constant(p.response_user_port_bits, 0));
      if (p.data_ports.user) {
        const auto data = r_rsp_groups && g.user
                              ? groups::part(l, staged, be_bits, g.bits(), 0, g.user)
                              : l.num(p.data_ports.user, 0);
        ruser = ruser ? l.b.concat(data, *ruser) : data;
      }
      axi_output("ruser", *ruser);
    }
    if (p.data_ports.poison)
      axi_output("rpoison", r_rsp_groups && g.poison
                                ? groups::granules(l, staged, be_bits, g.bits(), g.poison_bit())
                                : l.num((be_bits + 7) / 8, 0));
    // RTRACE is the request's ARTRACE OR the trace bits of the transfer's bytes.
    if (p.data_ports.trace)
      axi_output("rtrace",
                 l.either(r_rsp_groups && g.trace
                              ? groups::any_bit(l, staged, be_bits, g.bits(), g.trace_bit())
                              : zero,
                          p.echo.trace ? request : zero));
    if (p.mte != Axi5Tagging::None)
      axi_output("rtag", r_rsp_granules ? l.pick(fail, l.num(tag_granules_width(be_bits, true), 0),
                                                 *r_rsp_granules)
                                        : l.num(tag_granules_width(be_bits, true), 0));
  }
  void apb_data_user_face(ValueId address, ValueId strobes);
  void apb_data_user_tail(ValueId answer, ValueId read_valid);
  // The k-bit groups of user whose byte strobe is set, zero elsewhere.
  ValueId strobed_groups(ValueId user, ValueId strobes, unsigned bytes) {
    const auto k = p.byte_groups.user;
    ValueId out{};
    for (unsigned byte = 0; byte < bytes; ++byte) {
      const auto group =
          l.pick(l.b.slice(strobes, byte, 1), l.b.slice(user, k * byte, k), l.num(k, 0));
      out = byte ? l.b.concat(group, out) : group;
    }
    return out;
  }
  // AHB face values handed from ahb_face to ahb_tail.
  struct AhbFace {
    ValueId hsel{}, htrans{}, hready{}, phase{}, write{}, sent{}, done{}, err{}, end{}, left{};
    ValueId flight{}, open_write{}, bad{}, serve{}, posted{}, len{}, beat_last{}, awvalid{};
    ValueId arvalid{}, wvalid{}, rready{}, lanes{};
  } ahb{};

  // Network return storage can wait until the cycle after a pop before accepting a response.
  bool refill_return_on_pop = true;
  ValueId w_b_full{}, w_b_id{}, w_bvalid{};
  // The staged B and R beat's echoes (Axi4InitiatorProfile::echo).
  ValueId w_b_echo{}, r_rsp_echo{};
  // The staged B's trace bit from its byte groups (BTRACE of the target, or of any packet).
  std::optional<ValueId> w_b_trace;
  ValueId response_trace() {
    const auto &g = p.byte_groups;
    return groups::any_bit(l, w_wrsp_in.at("data_user"), be_bits, g.bits(), g.trace_bit());
  }
  // AxTRACE of a request from its echo value, zero without trace.
  ValueId request_trace(ValueId echo, bool write) {
    return p.echo.trace ? l.b.slice(echo, p.echo.bits(write) - 1, 1) : zero;
  }
  // BIDUNQ and BLOOP, or RIDUNQ and RLOOP, of a response from its echo value.
  void echo_outputs(const std::string &ch, ValueId echo) {
    const bool write = ch == "b";
    if (!p.echo.bits(write))
      return;
    unsigned at = 0;
    if (p.echo.unique)
      axi_output(ch + "idunq", l.b.slice(echo, at++, 1));
    if (const auto loop = p.echo.loop(write))
      axi_output(ch + "loop", l.b.slice(echo, at, loop));
    // BTRACE is the request's AxTRACE OR the trace bit the write response brings back.
    if (write && p.echo.trace)
      axi_output("btrace", w_b_trace ? l.either(request_trace(echo, true), *w_b_trace)
                                     : request_trace(echo, true));
  }
  ValueId r_rsp_id{}, r_beat{}, r_local_burst{}, r_offered{}, r_face_local{}, r_rvalid{};
  ValueId return_room(ValueId full, ValueId pop) {
    return refill_return_on_pop ? l.either(l.inv(full), pop) : l.inv(full);
  }
  void write_response_valid();
  void read_response_valid();
  void read_response_held(ValueId local_code);

  // Write-side handles handed from write_issue to write_complete.
  AddressFace w_aw{};
  ValueId w_wdata{}, w_wstrb{}, w_wlast{}, w_wid{}, w_wvalid{}, w_bready{}, w_wrq_ready{},
      w_wrsp_valid{};
  std::map<std::string, ValueId> w_wrsp_in;
  ValueId w_wr_state{}, w_remaining{}, w_beat_addr{}, w_poisoned{};
  ValueId w_beat_full{}, w_beat_data{}, w_beat_be{}, w_bresp_reg{};
  ValueId w_idle{}, w_response_idle{}, w_beats{}, w_waiting{}, w_respond{};
  ValueId w_awready{}, w_aw_fire{}, w_straight{}, w_start{};
  Tracker w_track{};
  CapturedDescriptor w_cap{};
  Admission w_admission{};
  ValueId w_load_len{}, w_issue_tag{}, w_aligned_input{}, w_beat_cur{}, w_beat_address{},
      w_addr_next{};
  ValueId w_left{}, w_frag_last{}, w_frag_first{}, w_sent{}, w_carry{}, w_wrq_valid{}, w_transfer{};
  ValueId w_accept{}, w_wlast_mismatch{}, w_last_transfer{};
  ValueId w_absorbed{}, w_last_absorb{}, w_wready{};
  ValueId w_issuing_pre{}, w_admits{}, w_offered{};
  std::pair<ValueId, ValueId> w_dest{};
  // Effective write shape shared across atomic container reshape and WriteZero expansion.
  ValueId w_eff_burst{}, w_eff_start{}, w_eff_len{}, w_eff_size{}, w_ez_active{};
  // AXI5 atomic write-side handles (present when p.axi5_ports.atomic).
  ValueId w_exp_r_len{}, w_atomic_r_echo{};
  ValueId w_pair_held{}, w_pair_tag_reg{};
  // Per write slot: an atomic of that slot still waits for its R (a read slot of r_track holds
  // it). The slot takes no new burst until then, even after the atomic's B.
  std::vector<ValueId> w_pair_owed;
  ValueId w_wants_pair{}, w_atomic_pair_alloc{}, w_atomic_block_ar{};
  ValueId w_lr_active{}, w_lr_left{}, w_lr_id{}, w_lr_decerr{}, w_lr_echo{};
  ValueId w_lr_load{}, w_lr_miss_now{};

  // Read-side handles handed from read_issue to read_response.
  AddressFace r_ar{};
  ValueId r_rready{}, r_rrq_ready{}, r_rrsp_valid{};
  std::map<std::string, ValueId> r_rrsp_in;
  ValueId r_rr_state{}, r_remaining{};
  ValueId r_rsp_full{}, r_rsp_data{}, r_rsp_result{}, r_rsp_error{}, r_rsp_last{};
  // The staged beat's exclusive_okay (EXOKAY), when the profile carries it.
  std::optional<ValueId> r_rsp_exclusive;
  // The response user field of the staged R beat and of the B (with response_user_bits).
  std::optional<ValueId> r_rsp_user, w_buser_reg;
  // BUSER or RUSER: the low bits of the response user field, zero above and without it.
  void user_output(const std::string &signal, std::optional<ValueId> user, ValueId local) {
    if (p.response_user_port_bits)
      axi_output(signal, l.b.select(local, l.b.constant(p.response_user_port_bits, 0),
                                    user ? l.fit(*user, p.response_user_port_bits)
                                         : l.b.constant(p.response_user_port_bits, 0)));
  }
  ValueId r_idle{}, r_emitting{}, r_stream{}, r_errstream{};
  Tracker r_track{};
  ValueId r_arready{}, r_ar_fire{}, r_start{}, r_fresh{}, r_taken{};
  CapturedDescriptor r_cap{};
  ValueId r_issue_tag{}, r_sent{}, r_emit_fire{}, r_decode_miss{};
  std::pair<ValueId, ValueId> r_dest{};
  ValueId r_issuing{};
  // AXI5 atomic read-side handles (present when p.axi5_ports.atomic).
  ValueId r_offered_atomic{}, r_face_atomic{};
  ValueId r_atomic_active{}, r_atomic_id{}, r_atomic_echo{};
  // The request merger holds its grant for the read that waits here (hint read_chosen).
  std::optional<ValueId> r_chosen;
  // A local completion answers DECERR for a decode miss and SLVERR for any other failure.
  bool local_miss_decerr() const {
    return (p.local_decode_miss || (p.axi3 && p.admitted_windows.has_value())) && !p.slverr_only &&
           !p.apb && !p.ahb && !p.tilelink;
  }
  bool write_local_miss_decerr() const {
    return (p.local_decode_miss ||
            ((p.axi3 || p.axi5_ports.atomic) && p.admitted_windows.has_value())) &&
           !p.slverr_only && !p.apb && !p.ahb && !p.tilelink;
  }
  bool sends_atomic() const { return p.axi5_ports.atomic && p.atomic; }
  // Translates an AW echo value into the R echo value returned for an atomic transaction.
  ValueId atomic_read_echo(ValueId w_echo) {
    if (!p.echo.bits(false))
      return zero;
    std::optional<ValueId> out;
    const auto add = [&](ValueId v) { out = out ? l.b.concat(v, *out) : v; };
    unsigned at = 0;
    if (p.echo.unique)
      add(l.b.slice(w_echo, at++, 1));
    if (p.echo.read_loop) {
      if (p.echo.write_loop)
        add(l.fit(l.b.slice(w_echo, at, p.echo.write_loop), p.echo.read_loop));
      else
        add(l.num(p.echo.read_loop, 0));
    }
    if (p.echo.trace)
      add(l.b.slice(w_echo, p.echo.bits(true) - 1, 1));
    return *out;
  }
  ValueId local_response(ValueId miss, unsigned bits) {
    return bits == 2 ? l.b.concat(one, miss) : l.b.concat(l.num(2, 1), miss);
  }
  // Issue L A13.6.4: TRANSFAULT applies to all or no transfers of a read burst.
  bool tf_rule() const {
    return p.transfault && p.rresp_bits == 3 && p.result_bits == 3 && !p.slverr_only;
  }
  std::vector<ValueId> r_tf;
  ValueId local_atomic_r_code() {
    return write_local_miss_decerr() ? local_response(w_lr_decerr, p.rresp_bits)
                                     : l.num(p.rresp_bits, 2);
  }
  bool reuse_read_count() const {
    return !multi && !p.lite && !p.apb && !p.ahb &&
           std::countr_zero(be_bits) <= int(p.axi_len_bits);
  }
  ValueId initial_read_count() {
    if (!reuse_read_count())
      return r_ar.len;
    // Local errors need their beat count. Network responses carry their own last marker.
    const auto prefix =
        l.pick(l.eq(r_ar.burst, 1), l.b.slice(r_ar.addr, 0, std::countr_zero(be_bits)),
               l.num(std::countr_zero(be_bits), 0));
    return l.pick(r_sent, l.fit(prefix, p.axi_len_bits), r_ar.len);
  }
  void update_read_count(ValueId step) {
    if (!p.apb) {
      auto next = l.pick(r_start, initial_read_count(),
                         l.pick(step, l.minus(r_remaining, l.num(p.axi_len_bits, 1)), r_remaining));
      if (sends_atomic() && !multi)
        next = l.pick(w_atomic_pair_alloc,
                      reuse_read_count() ? l.num(p.axi_len_bits, 0) : w_exp_r_len, next);
      l.b.update(r_remaining, next);
    }
  }

  // ~(2^size - 1) over `bits`: aligns down, and as a subtrahend adds 2^size.
  ValueId size_nmask(ValueId size, unsigned bits = 0) {
    const unsigned w = bits ? bits : transport_address_bits;
    auto masks = size_steps(p.data_bits);
    std::ranges::transform(masks, masks.begin(), [&](std::uint64_t step) {
      return ((std::uint64_t{1} << w) - step) & ((std::uint64_t{1} << w) - 1);
    });
    return select_size(l, size, masks, w);
  }
  ValueId next_write_address(ValueId address, ValueId size, unsigned bits = 0) {
    const unsigned w = bits ? bits : transport_address_bits;
    const auto last = static_cast<unsigned>(std::countr_zero(std::max(8U, p.data_bits / 8)));
    std::vector<ValueId> selected(last + 1);
    for (unsigned step = 0; step <= last; ++step)
      selected[step] = step == last ? l.inv(l.below(size, l.num(3, step))) : l.eq(size, step);
    ValueId next{};
    // Adding a single power of two flips a bit exactly when every bit between
    // the selected step and that bit is set. Keep the carry terms parallel.
    for (unsigned index = 0; index < w; ++index) {
      std::vector<ValueId> toggles;
      for (unsigned step = 0; step <= std::min(index, last); ++step)
        toggles.push_back(step == index
                              ? selected[step]
                              : l.both(selected[step], l.eq(l.b.slice(address, step, index - step),
                                                            (1ULL << (index - step)) - 1)));
      const auto bit = l.inv(l.same(l.b.slice(address, index, 1), l.any(toggles)));
      next = index == 0 ? bit : l.b.concat(bit, next);
    }
    return next;
  }
  // The response's exclusive_okay, when the profile carries it.
  std::optional<ValueId> exclusive_okay(const std::map<std::string, ValueId> &f) {
    return p.exclusive ? std::optional{f.at("exclusive_okay")} : std::nullopt;
  }
  // The own slot bits of a response's tag, and whether that slot is taken.
  ValueId slot_of(const std::map<std::string, ValueId> &in, const Tracker &t) {
    return p.tag_bits > t.tag_bits ? l.b.slice(in.at("tag"), 0, t.tag_bits) : in.at("tag");
  }
  // The AXI ID a response packet carries back.
  ValueId response_id(const std::map<std::string, ValueId> &in) {
    return l.width(in.at("id")) > p.id_bits ? l.b.slice(in.at("id"), 0, p.id_bits) : in.at("id");
  }
  ValueId owns(const std::map<std::string, ValueId> &in, const Tracker &t) {
    return slot_field(l, t, "", slot_of(in, t));
  }
  ValueId axi_input(const std::string &signal, unsigned width) {
    return p.apb || p.ahb || p.tilelink ? face_in.at(signal)
                                        : l.b.input("nl_axi_" + signal, width, "axi", signal);
  }
  void axi_output(const std::string &signal, ValueId value) {
    if (p.apb || p.ahb || p.tilelink)
      face_out[signal] = value;
    else
      l.b.output("nl_axi_" + signal, value, "axi", signal);
  }
  enum WriteTagMask : unsigned { Transfer = 1U << 1, Update = 1U << 2 };
  struct WriteTagRule {
    ValueId opcode;
    unsigned allowed = 0;
  };
  // One address channel's face inputs ("aw" or "ar"), in port order; Lite ties the rest constant.
  AddressFace address_face(const std::string &ch) {
    AddressFace f{};
    f.id =
        p.id_bits ? (p.lite ? l.b.constant(p.id_bits, 0) : axi_input(ch + "id", p.id_bits)) : one;
    f.addr = axi_input(ch + "addr", p.address_bits);
    f.len = p.lite ? l.b.constant(p.axi_len_bits, 0) : axi_input(ch + "len", p.axi_len_bits);
    f.size = p.lite ? l.b.constant(3, lite_size) : axi_input(ch + "size", 3);
    f.burst = p.lite ? l.b.constant(2, 1) : axi_input(ch + "burst", 2);
    // Keep both AXI3 lock bits and the original burst shape through capture.
    f.lock = p.lite ? l.b.constant(1, 0) : axi_input(ch + "lock", p.axi3 ? 2 : 1);
    // An exclusive WRAP goes out as INCR from its start address (a legal one starts at its
    // container base), whatever the target.
    if (!p.lite) {
      const auto exclusive = p.axi3 ? l.eq(f.lock, 1) : f.lock;
      f.burst = l.b.select(l.both(exclusive, l.eq(f.burst, 2)), l.b.constant(2, 1), f.burst);
    }
    // AXI5 ports may omit AxCACHE (zero) or replace AxPROT by AxPRIV, AxINST and AxPAS (IHI 0022
    // Issue L, A4.5.1): AxPRIV is protection bit 0, AxPAS[0] bit 1 and AxINST bit 2.
    const auto &ports = p.axi5_ports;
    f.cache = p.lite || !ports.cache ? l.b.constant(4, 0) : axi_input(ch + "cache", 4);
    if (ports.prot)
      f.prot = axi_input(ch + "prot", 3);
    else {
      const auto bit = [&](bool present, const char *signal) {
        return present ? axi_input(ch + signal, 1) : l.bit(0);
      };
      const auto priv = bit(ports.priv_inst, "priv"), inst = bit(ports.priv_inst, "inst");
      f.prot = l.b.concat(inst, l.b.concat(bit(ports.pas, "pas"), priv));
    }
    // The AxQOS map's level of the burst (AXI4 A8.1 AxQOS, after AxPROT in port order).
    if (p.level_bits) {
      f.level = l.b.constant(p.level_bits, 0);
      if (!p.axqos_map.empty()) {
        const auto qos = axi_input(ch + "qos", std::countr_zero(p.axqos_map.size()));
        std::vector<ValueId> arms(p.axqos_map.size());
        std::ranges::transform(p.axqos_map, arms.begin(),
                               [&](unsigned v) { return l.b.constant(p.level_bits, v); });
        f.level = l.by_index(qos, arms);
      }
    }
    // Each network user flag from its driver: an AxUSER bit, an AxCACHE or AxPROT flag, a constant.
    const auto write_channel = l.b.constant(1, ch == "aw" ? 1 : 0);
    const auto user_port = (p.user_bits || p.audit_bits) && p.user_port_bits
                               ? std::optional{axi_input(ch + "user", p.user_port_bits)}
                               : std::nullopt;
    if (p.user_bits) {
      if (!p.user_flags.empty())
        f.user = map_attributes(l, p.user_flags, f.cache, f.prot, write_channel, user_port);
      if (p.ahb5_metadata_bits) {
        const auto meta = p.ahb ? face_in.at("ahb_metadata") : l.num(p.ahb5_user_bits(), 0);
        f.user = p.user_flags.empty() ? meta : l.b.concat(meta, f.user);
      }
    }
    // The AXI5 request ports, and their attributes above the other user bits. AxTRACE is also
    // stored with the request.
    std::optional<ValueId> trace_port, mmu_valid_port;
    auto block = axi5::source_attributes(l, p.axi5_attributes, p.axi5_ports, f.prot,
                                         [&](const std::string &signal, unsigned bits) {
                                           const auto port = axi_input(ch + signal, bits);
                                           if (signal == "trace")
                                             trace_port = port;
                                           if (signal == "mmuvalid")
                                             mmu_valid_port = port;
                                           return port;
                                         });
    std::optional<ValueId> is_cmo, is_shared, no_match, tagged_prefetch;
    std::vector<WriteTagRule> tag_rules;
    shareable_face(ch, f, block, is_cmo, is_shared, no_match, tagged_prefetch, tag_rules,
                   mmu_valid_port);
    if (p.mte != Axi5Tagging::None) {
      const bool write = ch == "aw";
      const auto raw = axi_input(ch + "tagop", 2);
      if (tagged_prefetch && p.mte == Axi5Tagging::Simplified) {
        // The transport swaps the two write tag bits. Keep the admitted Transfer on the
        // dataless request with the same descriptor encoding as on a data write.
        static_assert(tag_op_none == 0 && tag_op_transfer == 2 && tag_op_update == 1 &&
                      tag_op_match == 3);
        f.tag_op = l.b.concat(l.b.slice(raw, 0, 1), l.b.slice(raw, 1, 1));
      } else {
        f.tag_op =
            write ? l.pick(
                        l.eq(raw, 1), l.num(2, tag_op_transfer),
                        l.pick(l.eq(raw, 2), l.num(2, tag_op_update),
                               l.pick(l.eq(raw, 3), l.num(2, tag_op_match), l.num(2, tag_op_none))))
                  : l.pick(l.eq(raw, 1), l.num(2, tag_op_transfer),
                           l.pick(l.eq(raw, 3), l.num(2, tag_op_fetch), l.num(2, tag_op_none)));
      }
      const auto tagged = l.inv(l.eq(raw, 0));
      const auto mmu_high = p.axi5_ports.mmu_always_valid ? one
                            : mmu_valid_port              ? *mmu_valid_port
                                                          : zero;
      // IHI 0022 Issue L A12.2.4: Normal Write-Back requires AxCACHE[3:2] != 0b00 and
      // AxCACHE[1:0] == 0b11.
      const auto wb_cache =
          l.both(l.inv(l.eq(l.b.slice(f.cache, 2, 2), 0)), l.eq(l.b.slice(f.cache, 0, 2), 3));
      const auto data_bad = l.any(std::array{mmu_high, l.eq(f.burst, 0), l.inv(wb_cache)});
      const auto transport_bad = l.both(tagged, data_bad);
      auto tag_bad = transport_bad;
      if (write) {
        // IHI 0022 Issue L Table A12.13: WriteUnique* forbids Transfer and Match. Match is
        // forbidden on exclusive writes (note 2) and Write*CMO.
        if (p.mte != Axi5Tagging::Standard)
          tag_bad = l.either(tag_bad, l.either(l.eq(raw, 1), l.eq(raw, 3)));
        if (is_shared)
          tag_bad = l.either(tag_bad, l.both(*is_shared, l.either(l.eq(raw, 1), l.eq(raw, 3))));
        tag_bad = l.either(tag_bad, l.both(l.eq(raw, 3), f.lock));
        if (is_cmo)
          tag_bad = l.either(tag_bad, l.both(tagged, *is_cmo));
        if (no_match)
          tag_bad = l.either(tag_bad, l.both(l.eq(raw, 3), *no_match));
        if (tagged_prefetch && p.mte == Axi5Tagging::Simplified) {
          // With Simplified, the low bit is only legal on Prefetch Transfer. The high bit
          // requires a data write that can carry Update. Prefetch is included in is_cmo.
          const auto low_bad = l.both(l.b.slice(raw, 0, 1), l.inv(*tagged_prefetch));
          const auto high_bad = l.both(l.b.slice(raw, 1, 1), l.either(*is_cmo, data_bad));
          tag_bad = l.either(low_bad, high_bad);
        }
        for (const auto &[opcode, allowed] : tag_rules) {
          auto forbidden = l.eq(raw, 3);
          for (unsigned op : {1U, 2U})
            if ((allowed & (1U << op)) == 0)
              forbidden = l.either(forbidden, l.eq(raw, op));
          tag_bad = l.pick(opcode, l.either(transport_bad, forbidden), tag_bad);
        }
        // A12.2.9: Prefetch Transfer requests tags in the prefetched line but transports no tag
        // data on W. The address channel checks the shape and attributes as for any Prefetch.
        if (tagged_prefetch && p.mte == Axi5Tagging::Standard)
          tag_bad = l.both(tag_bad, l.inv(l.both(*tagged_prefetch, l.eq(raw, 1))));
      } else {
        // IHI 0022 Issue L Table A12.10: ARTAGOP 0b10 is reserved, and Fetch must be cache line
        // sized and Regular. Table A12.11: basic forbids Fetch, shareable ReadOnce forbids Fetch
        // at every level, and read CMOs forbid tagged operations.
        tag_bad = l.either(tag_bad, l.eq(raw, 2));
        if (p.mte == Axi5Tagging::Basic)
          tag_bad = l.either(tag_bad, l.eq(raw, 3));
        if (is_shared)
          tag_bad = l.either(tag_bad, l.both(*is_shared, l.eq(raw, 3)));
        tag_bad = l.either(
            tag_bad, l.both(l.eq(raw, 3), l.inv(shareable::cmo_line(l, f.addr, f.len, f.size,
                                                                    f.burst, p.data_bits / 8))));
        if (is_cmo)
          tag_bad = l.either(tag_bad, l.both(tagged, *is_cmo));
      }
      const auto tag_ok = l.inv(tag_bad);
      f.coherent = f.coherent ? l.both(*f.coherent, tag_ok) : tag_ok;
    }
    if (block)
      f.user = p.user_bits == p.axi5_attributes.bits() ? *block : l.b.concat(*block, f.user);
    if (p.audit_bits)
      f.audit = map_attributes(l, p.audit_flags, f.cache, f.prot, write_channel, user_port);
    // The response echoes of the request, AxIDUNQ lowest.
    if (p.echo.bits(ch == "aw")) {
      std::optional<ValueId> echo;
      const auto add = [&](ValueId v) { echo = echo ? l.b.concat(v, *echo) : v; };
      if (p.echo.unique)
        add(axi_input(ch + "idunq", 1));
      if (const auto loop = p.echo.loop(ch == "aw"))
        add(axi_input(ch + "loop", loop));
      if (p.echo.trace)
        add(trace_port ? *trace_port : axi_input(ch + "trace", 1));
      f.echo = *echo;
    }
    if (ch == "aw" && p.axi5_ports.atomic) {
      f.atop = axi_input("awatop", atomic_code_bits);
      if (f.coherent && f.snoop_nonzero)
        f.coherent = l.both(*f.coherent, l.inv(l.both(l.inv(l.eq(*f.atop, 0)), *f.snoop_nonzero)));
    }
    if (ch == "aw" && p.axi5_ports.has_dataless_write()) {
      if (f.atop)
        f.dataless = l.both(f.dataless, l.eq(*f.atop, 0));
      f.len = l.pick(f.dataless, l.num(l.width(f.len), 0), f.len);
      f.size = l.pick(f.dataless, l.num(3, 0), f.size);
      f.burst = l.pick(f.dataless, l.num(2, 1), f.burst);
    }
    f.valid = axi_input(ch + "valid", 1);
    return f;
  }

  // AxDOMAIN and AxSNOOP of one address channel (docs/ace5-lite.md): the admission check of the
  // pair, and the domain and snoop fields on top of the attribute block. Without AxDOMAIN ports a
  // request takes the domain of its AxCACHE. A WriteUniqueFull keeps its snoop bit only as one
  // Regular cache line of this face; otherwise it travels as a WriteUniquePtl.
  void shareable_face(const std::string &ch, AddressFace &f, std::optional<ValueId> &block,
                      std::optional<ValueId> &is_cmo, std::optional<ValueId> &is_shared,
                      std::optional<ValueId> &no_match, std::optional<ValueId> &tagged_prefetch,
                      std::vector<WriteTagRule> &tag_rules, std::optional<ValueId> mmu_valid_port) {
    const auto &ports = p.axi5_ports;
    const auto &a = p.axi5_attributes;
    const bool write = ch == "aw";
    const bool snoop_port = write ? ports.write_snoop : ports.read_snoop;
    if (!coherence_checked(ports) && !a.domain && !a.cmo && !a.snoop && !a.cmo_type &&
        !a.stash_nid && !a.stash_lpid)
      return;
    auto domain =
        ports.domain ? axi_input(ch + "domain", 2) : shareable::default_domain(l, f.cache);
    const auto shared = shareable::shareable(l, domain);
    if (ports.domain)
      is_shared = shared;
    const unsigned snoop_bits = write ? (ports.write_snoop ? ports.write_snoop_bits() : 4U) : 4U;
    const auto opcode = snoop_port ? axi_input(ch + "snoop", snoop_bits) : l.num(snoop_bits, 0);
    if (write && snoop_port && ports.atomic)
      f.snoop_nonzero = l.inv(l.eq(opcode, 0));
    const auto unique_full = write ? l.both(l.eq(opcode, 1), shared) : zero;
    if (coherence_checked(ports)) {
      // IHI 0022 Issue L tables A7.3 and A7.4: opcode zero in every domain, WriteUniqueFull in the
      // Shareable domain. A Shareable request is neither exclusive (A7.3) nor FIXED (A8.3.3).
      const auto pair = l.either(l.eq(opcode, 0), unique_full);
      f.coherent = l.both(pair, l.inv(l.both(shared, l.either(f.lock, l.eq(f.burst, 0)))));
    }
    ValueId write_snoop_op{}, cmo_type_val{}, stash_nid_val{}, stash_lpid_val{};
    if (write && ports.any_extended_write_op()) {
      if (ports.has_dataless_write())
        f.dataless = zero;
      write_snoop_op = l.fit(
          l.both(unique_full, shareable::source_line(l, f.addr, f.len, f.size, p.data_bits / 8)),
          a.snoop ? a.snoop : 1U);
      const auto normal = l.b.slice(f.cache, 1, 1);
      const auto reg_line = shareable::cmo_line(l, f.addr, f.len, f.size, f.burst, p.data_bits / 8);
      std::optional<ValueId> awcmo_nz, any_stash, translation_hint;
      if (ports.write_cmo) {
        const auto awcmo = axi_input("awcmo", 2);
        const auto awcmo_ok = ports.persist_cmo ? one : l.eq(l.b.slice(awcmo, 1, 1), 0);
        const auto cmo = l.eq(opcode, write_op_to_awsnoop(write_op_cmo));
        const auto wpcmo =
            ports.write_plus_cmo ? l.eq(opcode, write_op_to_awsnoop(write_op_write_ptl_cmo)) : zero;
        const auto wfcmo = ports.write_plus_cmo
                               ? l.eq(opcode, write_op_to_awsnoop(write_op_write_full_cmo))
                               : zero;
        const auto any_cmo = ports.write_plus_cmo ? l.either(cmo, l.either(wpcmo, wfcmo)) : cmo;
        awcmo_nz = l.both(l.inv(any_cmo), l.inv(l.eq(awcmo, 0)));
        f.dataless = l.either(f.dataless, cmo);
        is_cmo = cmo;
        if (ports.write_plus_cmo)
          no_match = l.either(wpcmo, wfcmo);
        if (!ports.domain)
          domain = l.pick(any_cmo, l.num(2, 0), domain);
        if (ports.write_plus_cmo && p.mte != Axi5Tagging::None) {
          // Table A12.13: Basic has no tag operation on Write*CMO. Transfer is NSH only.
          if (p.mte == Axi5Tagging::Basic)
            tag_rules.push_back({*no_match, 0});
          else
            tag_rules.push_back({l.both(*no_match, l.eq(domain, 0)), Transfer | Update});
        }
        const auto not_sys = l.inv(l.eq(domain, 3));
        const auto cmo_legal =
            l.every(std::array{not_sys, l.inv(f.lock), normal, reg_line, awcmo_ok});
        f.coherent = l.pick(cmo, cmo_legal, *f.coherent);
        if (ports.write_plus_cmo) {
          const auto in_line =
              shareable::inside_one_line(l, f.addr, f.len, f.size, f.burst, p.data_bits / 8);
          const auto wpcmo_legal = l.every(std::array{
              not_sys, l.inv(f.lock), l.inv(l.eq(f.burst, 0)), normal, in_line, awcmo_ok});
          const auto wfcmo_legal =
              l.every(std::array{not_sys, l.inv(f.lock), normal, reg_line, awcmo_ok});
          f.coherent = l.pick(wpcmo, wpcmo_legal, *f.coherent);
          f.coherent = l.pick(wfcmo, wfcmo_legal, *f.coherent);
        }
        cmo_type_val = l.pick(any_cmo, awcmo, l.num(2, 0));
        if (ports.persist_cmo)
          f.persist = l.both(any_cmo, l.b.slice(awcmo, 1, 1));
        if (a.snoop > 1) {
          write_snoop_op = l.pick(cmo, l.num(a.snoop, write_op_cmo), write_snoop_op);
          if (ports.write_plus_cmo) {
            write_snoop_op = l.pick(wpcmo, l.num(a.snoop, write_op_write_ptl_cmo), write_snoop_op);
            write_snoop_op = l.pick(wfcmo, l.num(a.snoop, write_op_write_full_cmo), write_snoop_op);
          }
        }
      }
      if (ports.stash_basic || ports.stash_full) {
        const auto wups = l.eq(opcode, write_op_to_awsnoop(write_op_unique_ptl_stash));
        const auto wufs = l.eq(opcode, write_op_to_awsnoop(write_op_unique_full_stash));
        const auto sos = l.eq(opcode, write_op_to_awsnoop(write_op_stash_once_shared));
        const auto sou = l.eq(opcode, write_op_to_awsnoop(write_op_stash_once_unique));
        const auto stash_once = l.either(sos, sou);
        any_stash = l.any(std::array{wups, wufs, sos, sou});
        f.dataless = l.either(f.dataless, stash_once);
        const auto untagged = p.mte == Axi5Tagging::None ? stash_once : *any_stash;
        is_cmo = is_cmo ? l.either(*is_cmo, untagged) : untagged;
        const auto not_sys = l.inv(l.eq(domain, 3));
        const auto in_line =
            shareable::inside_one_line(l, f.addr, f.len, f.size, f.burst, p.data_bits / 8);
        const auto wups_legal =
            l.every(std::array{shared, l.inv(f.lock), l.inv(l.eq(f.burst, 0)), normal, in_line});
        const auto wufs_legal = l.every(std::array{shared, l.inv(f.lock), normal, reg_line});
        const auto once_legal = l.every(std::array{not_sys, l.inv(f.lock), normal, reg_line});
        f.coherent = l.pick(wups, wups_legal, *f.coherent);
        f.coherent = l.pick(wufs, wufs_legal, *f.coherent);
        f.coherent = l.pick(stash_once, once_legal, *f.coherent);
        if (a.snoop > 1) {
          write_snoop_op = l.pick(wups, l.num(a.snoop, write_op_unique_ptl_stash), write_snoop_op);
          write_snoop_op = l.pick(wufs, l.num(a.snoop, write_op_unique_full_stash), write_snoop_op);
          write_snoop_op = l.pick(sos, l.num(a.snoop, write_op_stash_once_shared), write_snoop_op);
          write_snoop_op = l.pick(sou, l.num(a.snoop, write_op_stash_once_unique), write_snoop_op);
        }
      }
      if (ports.prefetch) {
        const auto pf = l.eq(opcode, write_op_to_awsnoop(write_op_prefetch));
        f.dataless = l.either(f.dataless, pf);
        is_cmo = is_cmo ? l.either(*is_cmo, pf) : pf;
        if (p.mte == Axi5Tagging::Simplified || p.mte == Axi5Tagging::Standard)
          tagged_prefetch = pf;
        if (!ports.domain)
          domain = l.pick(pf, l.num(2, 0), domain);
        const auto pf_legal =
            l.every(std::array{l.inv(l.eq(domain, 3)), l.inv(f.lock), normal, reg_line});
        f.coherent = l.pick(pf, pf_legal, *f.coherent);
        if (a.snoop > 1)
          write_snoop_op = l.pick(pf, l.num(a.snoop, write_op_prefetch), write_snoop_op);
      }
      if (ports.write_zero) {
        // IHI 0022 Issue L A11.1 places no AWCACHE restriction on WriteZero (Device or Normal in
        // NSH, SH or SYS).
        const auto wz = l.eq(opcode, write_op_to_awsnoop(write_op_write_zero));
        f.dataless = l.either(f.dataless, wz);
        is_cmo = is_cmo ? l.either(*is_cmo, wz) : wz;
        const auto wz_legal = l.both(l.inv(f.lock), reg_line);
        f.coherent = l.pick(wz, wz_legal, *f.coherent);
        if (a.snoop > 1)
          write_snoop_op = l.pick(wz, l.num(a.snoop, write_op_write_zero), write_snoop_op);
      }
      if (ports.invalidate_hint) {
        const auto ih = l.eq(opcode, write_op_to_awsnoop(write_op_invalidate_hint));
        f.dataless = l.either(f.dataless, ih);
        is_cmo = is_cmo ? l.either(*is_cmo, ih) : ih;
        if (!ports.domain)
          domain = l.pick(ih, l.num(2, 0), domain);
        const auto cacheable = l.both(normal, l.inv(l.eq(l.b.slice(f.cache, 2, 2), 0)));
        const auto incr_line = l.both(
            l.eq(f.burst, 1), shareable::source_line(l, f.addr, f.len, f.size, p.data_bits / 8));
        const auto ih_legal =
            l.every(std::array{l.inv(l.eq(domain, 3)), l.inv(f.lock), cacheable, incr_line});
        f.coherent = l.pick(ih, ih_legal, *f.coherent);
        if (a.snoop > 1)
          write_snoop_op = l.pick(ih, l.num(a.snoop, write_op_invalidate_hint), write_snoop_op);
      }
      if (ports.write_no_snoop_full || ports.shareable_cache) {
        const auto wnsf =
            l.both(l.eq(opcode, write_op_to_awsnoop(write_op_no_snoop_full)), l.inv(shared));
        if (p.mte == Axi5Tagging::Simplified)
          tag_rules.push_back({wnsf, Transfer | Update});
        const auto wnsf_legal = l.every(std::array{l.inv(f.lock), normal, reg_line});
        f.coherent = l.pick(wnsf, wnsf_legal, *f.coherent);
        if (a.snoop > 1)
          write_snoop_op = l.pick(wnsf, l.num(a.snoop, write_op_no_snoop_full), write_snoop_op);
      }
      if (ports.write_deferrable) {
        const auto wdef = l.eq(opcode, write_op_to_awsnoop(write_op_deferrable));
        is_cmo = is_cmo ? l.either(*is_cmo, wdef) : wdef;
        ValueId defer_shape = zero;
        const unsigned max_sz =
            std::min(6U, static_cast<unsigned>(std::countr_zero(p.data_bits / 8)));
        for (unsigned s = 2; s <= max_sz; ++s) {
          const unsigned beats = shareable::line_bytes >> s;
          if (static_cast<unsigned>(std::bit_width(beats - 1)) <= l.width(f.len))
            defer_shape = l.either(defer_shape, l.both(l.eq(f.size, s), l.eq(f.len, beats - 1)));
        }
        const unsigned low = std::min(l.width(f.addr), 6U);
        const auto aligned64 = l.eq(l.b.slice(f.addr, 0, low), 0);
        const auto defer_legal =
            l.every(std::array{l.eq(domain, 3), l.inv(f.lock), l.eq(f.burst, 1),
                               l.eq(l.b.slice(f.cache, 2, 2), 0), aligned64, defer_shape});
        f.coherent = l.pick(wdef, defer_legal, *f.coherent);
        if (a.snoop > 1)
          write_snoop_op = l.pick(wdef, l.num(a.snoop, write_op_deferrable), write_snoop_op);
      }
      if (ports.has_stash_translation() || ports.unstash_translation) {
        const auto mmu_ok = mmu_valid_port ? *mmu_valid_port : one;
        const auto tr_legal = l.every(std::array{l.inv(f.lock), l.inv(l.eq(f.burst, 0)), mmu_ok});
        if (ports.has_stash_translation()) {
          const auto st = l.eq(opcode, write_op_to_awsnoop(write_op_stash_translation));
          if (ports.stash_nid || ports.stash_lpid)
            translation_hint = st;
          f.dataless = l.either(f.dataless, st);
          is_cmo = is_cmo ? l.either(*is_cmo, st) : st;
          f.coherent = l.pick(st, tr_legal, *f.coherent);
          if (a.snoop > 1)
            write_snoop_op = l.pick(st, l.num(a.snoop, write_op_stash_translation), write_snoop_op);
        }
        if (ports.unstash_translation) {
          const auto ust = l.eq(opcode, write_op_to_awsnoop(write_op_unstash_translation));
          if (ports.stash_nid || ports.stash_lpid)
            translation_hint = translation_hint ? l.either(*translation_hint, ust) : ust;
          f.dataless = l.either(f.dataless, ust);
          is_cmo = is_cmo ? l.either(*is_cmo, ust) : ust;
          f.coherent = l.pick(ust, tr_legal, *f.coherent);
          if (a.snoop > 1)
            write_snoop_op =
                l.pick(ust, l.num(a.snoop, write_op_unstash_translation), write_snoop_op);
        }
      }
      if (ports.shareable_cache) {
        const auto wbf = l.eq(opcode, write_op_to_awsnoop(write_op_write_back_full));
        const auto wef = l.eq(opcode, write_op_to_awsnoop(write_op_write_evict_full));
        if (p.mte != Axi5Tagging::None) {
          if (p.mte != Axi5Tagging::Basic)
            tag_rules.push_back({wbf, Transfer | Update});
          tag_rules.push_back({wef, Transfer});
        }
        const auto sc_w = l.either(wbf, wef);
        const auto sc_w_legal = l.every(std::array{shared, l.inv(f.lock), normal, reg_line});
        f.coherent = l.pick(sc_w, sc_w_legal, *f.coherent);
        if (a.snoop >= 5) {
          write_snoop_op = l.pick(wbf, l.num(a.snoop, write_op_write_back_full), write_snoop_op);
          write_snoop_op = l.pick(wef, l.num(a.snoop, write_op_write_evict_full), write_snoop_op);
        }
      }
      if (awcmo_nz)
        f.coherent = l.both(*f.coherent, l.inv(*awcmo_nz));
      // IHI 0022 Issue L A8.7.4: stash target enable signals stay low on every non-stash opcode;
      // on stash opcodes all four (AWSTASHNIDEN, AWSTASHLPIDEN) combinations are valid.
      if (ports.stash_nid || ports.stash_lpid) {
        const auto stash_ok = any_stash.value_or(zero);
        if (ports.stash_nid) {
          const auto nid = axi_input("awstashnid", 11);
          const auto niden = axi_input("awstashniden", 1);
          f.coherent = l.both(*f.coherent, l.either(stash_ok, l.inv(niden)));
          if (translation_hint)
            f.coherent = l.both(*f.coherent, l.either(l.inv(*translation_hint), l.eq(nid, 0)));
          stash_nid_val = l.pick(l.both(stash_ok, niden), l.b.concat(one, nid), l.num(12, 0));
        }
        if (ports.stash_lpid) {
          const auto lpid = axi_input("awstashlpid", 5);
          const auto lpiden = axi_input("awstashlpiden", 1);
          f.coherent = l.both(*f.coherent, l.either(stash_ok, l.inv(lpiden)));
          if (translation_hint)
            f.coherent = l.both(*f.coherent, l.either(l.inv(*translation_hint), l.eq(lpid, 0)));
          stash_lpid_val = l.pick(l.both(stash_ok, lpiden), l.b.concat(one, lpid), l.num(6, 0));
        }
      }
    }
    const auto put = [&](ValueId field) { block = block ? l.b.concat(field, *block) : field; };
    if (a.cmo_type)
      put(write && ports.write_cmo ? cmo_type_val : l.num(a.cmo_type, 0));
    if (a.stash_nid)
      put(write && ports.stash_nid ? stash_nid_val : l.num(a.stash_nid, 0));
    if (a.stash_lpid)
      put(write && ports.stash_lpid ? stash_lpid_val : l.num(a.stash_lpid, 0));
    if (a.cmo) {
      auto cmo_val =
          !write && ports.read_cmo ? read_cmo(f, opcode, domain, is_cmo) : l.num(a.cmo, 0);
      if (l.width(cmo_val) != a.cmo)
        cmo_val = l.fit(cmo_val, a.cmo);
      if (!write && ports.deallocation) {
        const auto roci = l.eq(opcode, read_op_to_arsnoop(read_op_once_clean_invalid));
        const auto romi = l.eq(opcode, read_op_to_arsnoop(read_op_once_make_invalid));
        const auto dealloc = l.either(roci, romi);
        if (p.mte != Axi5Tagging::None)
          is_cmo = is_cmo ? l.either(*is_cmo, dealloc) : dealloc;
        const auto in_line =
            shareable::inside_one_line(l, f.addr, f.len, f.size, f.burst, p.data_bits / 8);
        const auto dealloc_legal = l.every(std::array{
            shared, l.inv(f.lock), l.inv(l.eq(f.burst, 0)), l.b.slice(f.cache, 1, 1), in_line});
        f.coherent = l.pick(dealloc, dealloc_legal, *f.coherent);
        if (a.cmo >= 3) {
          cmo_val = l.pick(roci, l.num(a.cmo, read_op_once_clean_invalid), cmo_val);
          cmo_val = l.pick(romi, l.num(a.cmo, read_op_once_make_invalid), cmo_val);
        }
      }
      if (!write && ports.shareable_cache) {
        const auto rs = l.eq(opcode, read_op_to_arsnoop(read_op_read_shared));
        const auto rc = l.eq(opcode, read_op_to_arsnoop(read_op_read_clean));
        const auto sc_r = l.either(rs, rc);
        const auto reg_line =
            shareable::cmo_line(l, f.addr, f.len, f.size, f.burst, p.data_bits / 8);
        const auto sc_r_legal =
            l.every(std::array{shared, l.inv(f.lock), l.b.slice(f.cache, 1, 1), reg_line});
        f.coherent = l.pick(sc_r, sc_r_legal, *f.coherent);
        if (a.cmo >= 4) {
          cmo_val = l.pick(rs, l.num(a.cmo, read_op_read_shared), cmo_val);
          cmo_val = l.pick(rc, l.num(a.cmo, read_op_read_clean), cmo_val);
        }
      }
      put(cmo_val);
    }
    if (a.domain)
      put(domain);
    if (a.snoop) {
      if (write && ports.any_extended_write_op()) {
        put(write_snoop_op);
      } else {
        auto snoop_val =
            l.both(unique_full, shareable::source_line(l, f.addr, f.len, f.size, p.data_bits / 8));
        if (a.snoop > 1)
          snoop_val = l.fit(snoop_val, a.snoop);
        put(snoop_val);
      }
    }
  }

  // A line has one R completion (A9.7). Validate the original envelope, then
  // count one transfer at the face and throughout the read path. The outlet
  // expands the AR envelope using its own data width.
  ValueId read_cmo(AddressFace &f, ValueId opcode, ValueId &domain,
                   std::optional<ValueId> &is_cmo) {
    const auto code = shareable::cmo_code(l, opcode, p.axi5_ports.persist_cmo);
    const auto supported = l.inv(l.eq(code, 0));
    const auto maintenance =
        p.axi5_ports.persist_cmo ? supported : l.either(supported, l.eq(opcode, 10));
    is_cmo = maintenance;
    if (!p.axi5_ports.domain)
      domain = l.pick(maintenance, l.num(2, 0), domain);
    const auto line = shareable::cmo_line(l, f.addr, f.len, f.size, f.burst, p.data_bits / 8);
    const auto legal = l.every(std::array{supported, l.inv(l.eq(domain, 3)), l.inv(f.lock),
                                          l.b.slice(f.cache, 1, 1), line});
    f.coherent = l.pick(maintenance, legal, *f.coherent);
    f.len = l.pick(maintenance, l.num(l.width(f.len), 0), f.len);
    f.size = l.pick(maintenance, l.num(3, 0), f.size);
    f.burst = l.pick(maintenance, l.num(2, 1), f.burst);
    return code;
  }

  // The mode plane of a direction's burst in service (Axi4InitiatorProfile::mode_windows): the
  // live decode of its global start address, or with hold the plane stored once the burst
  // commits.
  struct Plane {
    bool on = false, hold = false;
    ValueId held{}, stored{}, value{};
  };
  Plane open_plane(const std::string &dir, ValueId address, bool hold) {
    if (p.mode_windows.empty())
      return {};
    if (!address_selectors)
      address_selectors = l.b.input("nl_hint_address_selectors", p.address_selector_bits, "hint",
                                    "address_selectors");
    std::vector<ValueId> hits, planes;
    for (const auto &m : p.mode_windows) {
      const auto read =
          l.b.binary(Op::BitAnd, *address_selectors, l.num(p.address_selector_bits, m.care));
      hits.push_back(l.both(l.within(address, m.window.base, m.window.base + m.window.size),
                            l.b.binary(Op::Equal, read, l.num(p.address_selector_bits, m.value))));
      planes.push_back(l.num(p.plane_bits, m.plane));
    }
    const auto live = l.first_hit(hits, planes, l.num(p.plane_bits, 0));
    if (!hold)
      return {true, false, {}, {}, l.bind(dir + ".plane_now", live)};
    Plane out{
        true, true, l.state(dir + ".plane_held", 1), l.state(dir + ".plane", p.plane_bits), {}};
    out.value = l.bind(dir + ".plane_now", l.b.select(out.held, out.stored, live));
    return out;
  }
  // A global address of the burst in its plane. Untranslated requests stay in their own space.
  ValueId planed(const Plane &plane, ValueId address, const Descriptor &d) {
    if (!plane.on || p.translation_always)
      return address;
    const auto high = l.b.concat(plane.value, l.num(p.plane_shift, 0));
    const auto mapped = l.b.binary(Op::BitOr, address, l.fit(high, transport_address_bits));
    return p.translation_by_valid ? l.pick(untranslated_request(l, p, d), address, mapped) : mapped;
  }
  // The plane holds from the commit cycle until the burst leaves the issue stage.
  void hold_plane(const Plane &plane, ValueId commit, ValueId release) {
    if (!plane.hold)
      return;
    l.b.update(plane.held, l.both(l.inv(release), l.either(plane.held, commit)));
    l.b.update(plane.stored, plane.value);
  }
  std::optional<ValueId> address_selectors;
  Plane w_plane{}, r_plane{};

  void apb_face();
  void ahb_face();
  void write_issue_setup();
  void write_issue_finish();
  void write_issue() {
    write_issue_setup();
    write_issue_finish();
  }
  void write_waiting(ValueId issuing, ValueId admits, ValueId fresh, ValueId wvalid);
  ValueId may_wait(ValueId slot_wait);
  void update_write_issue(ValueId wrsp_fire, ValueId local_fill);
  void write_complete();
  void read_issue_setup();
  void read_issue_finish();
  void read_issue() {
    read_issue_setup();
    read_issue_finish();
  }
  void stage_beat(ValueId load, std::optional<ValueId> data_load = std::nullopt);
  void update_local_atomic_r(ValueId raccept);
  void read_response();
  void apb_tail();
  void ahb_tail();
};
void InitiatorLowering::apb_data_user_face(ValueId address, ValueId strobes) {
  if (!p.data_user_port_bits)
    return;
  const auto k = p.byte_groups.user;
  const auto input = l.b.input("nl_apb_pwuser", p.data_user_port_bits, "apb", "pwuser");
  const auto masked = strobed_groups(input, strobes, face_bytes);
  face_wuser = masked;
  if (face_bytes < 4) {
    face_wuser = l.num(4 * k, 0);
    const auto lane = l.both(l.fit(address, 2), l.num(2, 4 - face_bytes));
    for (unsigned offset = 0; offset < 4; offset += face_bytes) {
      auto placed = masked;
      if (offset + face_bytes < 4)
        placed = l.b.concat(l.num((4 - offset - face_bytes) * k, 0), placed);
      if (offset)
        placed = l.b.concat(placed, l.num(offset * k, 0));
      face_wuser = l.pick(l.eq(lane, offset), placed, face_wuser);
    }
  }
}
void InitiatorLowering::apb_data_user_tail(ValueId answer, ValueId read_valid) {
  if (!p.data_user_port_bits)
    return;
  const auto k = p.byte_groups.user;
  auto user = face_ruser;
  if (face_bytes < 4) {
    const auto kept = l.state("rr.pruser_lane", 2);
    const auto lane = l.pick(answer, l.b.slice(apb_read_address, 0, 2), kept);
    l.b.update(kept, lane);
    user = l.num(p.data_user_port_bits, 0);
    for (unsigned offset = 0; offset < 4; offset += face_bytes)
      user = l.pick(l.eq(lane, offset), l.b.slice(face_ruser, offset * k, p.data_user_port_bits),
                    user);
  }
  l.b.output("nl_apb_pruser", l.pick(read_valid, user, l.num(p.data_user_port_bits, 0)), "apb",
             "pruser");
}
void InitiatorLowering::apb_face() {
  // The APB face drives the Lite engine's AXI inputs and takes its outputs. A transfer offers AW
  // and W (or AR) while PSEL is high. The idle engine takes them in SETUP and stays busy until the
  // B or R that completes the transfer, so each is taken once.
  if (p.apb) {
    auto apb_input = [&](const std::string &signal, unsigned width) {
      return l.b.input("nl_apb_" + signal, width, "apb", signal);
    };
    const bool apb4 = *p.apb != Protocol::Apb3;
    const auto psel = apb_input("psel", 1);
    const auto penable = apb_input("penable", 1);
    const auto pwrite = apb_input("pwrite", 1);
    const auto paddr = apb_input("paddr", p.address_bits);
    auto pwdata = apb_input("pwdata", p.apb_data_bits);
    auto pstrb =
        apb4 ? apb_input("pstrb", face_bytes) : l.b.constant(face_bytes, (1U << face_bytes) - 1);
    apb_data_user_face(paddr, pstrb);
    if (p.apb_data_bits < 32) {
      const auto lane_address = p.address_bits < 2 ? l.b.unary(Op::ZeroExtend, paddr, 2) : paddr;
      const auto offset = l.b.slice(lane_address, 0, 2);
      auto data = l.b.constant(32, 0), strobes = l.b.constant(4, 0);
      for (unsigned lane = 0; lane < 4; lane += face_bytes) {
        const auto word_lane = l.b.binary(Op::BitAnd, offset, l.b.constant(2, 4 - face_bytes));
        auto place = [&](ValueId value, unsigned unit) {
          if (lane + face_bytes < 4)
            value = l.b.concat(l.b.constant((4 - lane - face_bytes) * unit, 0), value);
          if (lane)
            value = l.b.concat(value, l.b.constant(lane * unit, 0));
          return value;
        };
        const auto chosen = l.eq(word_lane, lane);
        data = l.b.select(chosen, place(pwdata, 8), data);
        strobes = l.b.select(chosen, place(pstrb, 1), strobes);
      }
      pwdata = data;
      pstrb = strobes;
    }
    // An APB3 manager states no protection: its transfers are unprivileged, Non-secure data
    // accesses, the least privileged attributes.
    const auto pprot = apb4 ? apb_input("pprot", 3) : l.b.constant(3, 2);
    apb_access = l.both(psel, penable);
    const auto write = l.both(psel, pwrite), read = l.both(psel, l.inv(pwrite));
    face_in = {{"awaddr", paddr}, {"awprot", pprot}, {"awvalid", write},     {"wdata", pwdata},
               {"wstrb", pstrb},  {"wvalid", write}, {"bready", apb_access}, {"araddr", paddr},
               {"arprot", pprot}, {"arvalid", read}, {"rready", apb_access}};
    if (*p.apb == Protocol::Apb5 && p.user_port_bits) {
      const auto user = apb_input("pauser", p.user_port_bits);
      face_in["awuser"] = user;
      face_in["aruser"] = user;
    }
  }
}

void InitiatorLowering::ahb_face() {
  // The AHB face drives a full AXI4 engine of its width. A data phase opens when HREADY samples
  // NONSEQ or SEQ with HSEL; its beat issues the AW or AR of a new piece (a NONSEQ, or a SEQ
  // behind a finished piece) and then moves one W or R beat.
  if (!p.ahb)
    return;
  auto &a = ahb;
  const auto input = [&](const std::string &signal, unsigned width) {
    return l.b.input("nl_ahb_" + signal, width, "ahb", signal);
  };
  const auto word = static_cast<unsigned>(std::countr_zero(be_bits));
  a.hsel = input("hsel", 1);
  const auto haddr = input("haddr", p.address_bits);
  a.htrans = input("htrans", 2);
  const auto hwrite = input("hwrite", 1);
  const auto hsize = input("hsize", 3);
  const auto hburst = input("hburst", 3);
  const auto hprot = input("hprot", p.hprot_bits);
  const auto hmastlock = input("hmastlock", 1);
  const auto hwdata = input("hwdata", p.data_bits);
  a.hready = input("hready", 1);
  const auto take = l.both(a.hsel, l.b.slice(a.htrans, 1, 1));
  const auto sample = l.both(a.hready, take);
  a.phase = l.state("ahb.phase", 1);
  l.b.update(a.phase, l.b.select(a.hready, take, a.phase));
  const auto latch = [&](const std::string &name, ValueId face) {
    const auto q = l.state("ahb." + name, l.width(face));
    l.b.update(q, l.b.select(sample, face, q));
    return q;
  };
  const auto addr = latch("addr", haddr);
  a.write = latch("write", hwrite);
  const auto size = latch("size", hsize);
  const auto kind = latch("burst", hburst);
  const auto prot = latch("prot", hprot);
  const auto lock = latch("lock", hmastlock);
  const auto nonsecure = p.ahb5 && p.hnonsec ? latch("nonsecure", input("hnonsec", 1)) : one;
  if (p.ahb5_metadata_bits) {
    auto raw =
        p.hprot_bits == 7 ? prot : l.b.concat(l.num(2, 0), l.b.concat(l.b.slice(prot, 3, 1), prot));
    auto meta = l.b.concat(raw, one);
    if (p.ahb5_metadata_bits > 8) {
      const auto master = p.hmaster_bits ? latch("master", input("hmaster", p.hmaster_bits)) : zero;
      meta = l.b.concat(l.fit(master, p.ahb5_metadata_bits - 8), meta);
    }
    // SINGLE and INCR both become one INCR beat. Preserve their distinction
    // and the original size and security before packet conversion.
    if (p.ahb5_pair)
      meta = l.b.concat(meta, l.b.concat(size, l.b.concat(nonsecure, l.b.slice(kind, 0, 1))));
    face_in["ahb_metadata"] = meta;
  }
  // HEXCL and HAUSER belong to the address phase (IHI0033C 10.3, 11.2).
  const auto exclusive = p.hexcl ? latch("exclusive", input("hexcl", 1)) : zero;
  if (p.ahb5 && p.user_port_bits) {
    const auto user = latch("user", input("hauser", p.user_port_bits));
    face_in["awuser"] = user;
    face_in["aruser"] = user;
  }
  const auto hwuser =
      p.data_user_port_bits ? std::optional{input("hwuser", p.data_user_port_bits)} : std::nullopt;
  const auto first = latch("first", l.eq(a.htrans, 2));
  a.sent = l.state("ahb.sent", 1);
  a.done = l.state("ahb.done", 1);
  a.err = l.state("ahb.err", 1);
  a.end = l.state("ahb.end", 1);
  a.left = l.state("ahb.left", 5);
  a.flight = l.state("ahb.flight", 1);
  a.open_write = l.state("ahb.open_write", 1);

  // A locked transfer, a beat wider than the bus and a narrow beat of a burst have no AXI form.
  auto legal = l.both(l.inv(lock), l.both(l.inv(l.below(l.num(3, word), size)),
                                          l.either(l.eq(size, word), l.eq(kind, 0))));
  // An exclusive transfer is one NONSEQ beat of HBURST SINGLE or INCR (IHI0033C 10.4).
  if (p.hexcl)
    legal = l.both(
        legal,
        l.inv(l.both(exclusive, l.either(l.inv(first), l.inv(l.eq(l.b.slice(kind, 1, 2), 0))))));
  legal = l.bind("ahb.legal", legal);
  a.bad = l.both(a.phase, l.inv(legal));
  a.serve = l.both(l.both(a.phase, legal), l.inv(l.either(a.end, a.err)));
  const auto fresh =
      l.bind("ahb.fresh", l.both(l.both(a.serve, l.inv(a.sent)), l.either(first, l.eq(a.left, 0))));
  const auto bufferable = p.hprot_bits == 7
                              ? l.both(l.b.slice(prot, 2, 1), l.inv(l.b.slice(prot, 6, 1)))
                              : l.b.slice(prot, 2, 1);
  // An exclusive write waits for its response, which carries HEXOKAY.
  a.posted = l.both(a.write, p.hexcl ? l.both(bufferable, l.inv(exclusive)) : bufferable);
  if (p.ahb5 && p.response_user_port_bits && p.response_user_bits)
    a.posted = zero;
  // Undefined INCR admits only the transfer already in its data phase. This avoids
  // speculative target reads when the manager ends the burst. Fixed lengths retain their size.
  const auto undefined = l.num(4, 0);
  const auto beats = l.b.slice(kind, 1, 2);
  a.len = l.b.select(l.eq(kind, 0), l.num(4, 0),
                     l.b.select(l.eq(kind, 1), undefined,
                                l.b.select(l.eq(beats, 1), l.num(4, 3),
                                           l.b.select(l.eq(beats, 2), l.num(4, 7), l.num(4, 15)))));
  const auto wrap = l.both(l.inv(l.b.slice(kind, 0, 1)), l.inv(l.eq(beats, 0)));
  a.beat_last = l.b.select(fresh, l.eq(a.len, 0), l.eq(a.left, 1));
  a.awvalid = l.both(fresh, a.write);
  a.arvalid = l.both(fresh, l.both(l.inv(a.write), l.inv(a.flight)));
  const auto pad = l.both(a.end, l.both(a.open_write, l.inv(l.eq(a.left, 0))));
  a.wvalid = l.either(l.both(a.serve, l.both(a.write, l.inv(a.done))), pad);
  a.rready = l.either(l.both(a.serve, l.inv(a.write)), l.both(a.end, l.inv(a.open_write)));
  // Byte lanes of the beat: its 2^HSIZE bytes at the address, aligned to HSIZE.
  auto lanes = l.per_size(size, word, [&](unsigned n) {
    const auto ones =
        l.b.unary(Op::BitNot, l.num(1U << std::min(n, word), 0), 1U << std::min(n, word));
    return n >= word ? ones : l.b.concat(l.num(be_bits - (1U << n), 0), ones);
  });
  const auto aligned =
      l.b.binary(Op::BitAnd, l.b.slice(addr, 0, word), l.per_size(size, word, [&](unsigned n) {
        return l.num(word, ((1U << word) - 1) & ~((1U << n) - 1));
      }));
  for (unsigned k = 0; k < word; ++k)
    lanes =
        l.b.select(l.b.slice(aligned, k, 1),
                   l.b.concat(l.b.slice(lanes, 0, be_bits - (1U << k)), l.num(1U << k, 0)), lanes);
  a.lanes = lanes;
  const auto axprot =
      l.b.concat(l.b.concat(l.inv(l.b.slice(prot, 0, 1)), nonsecure), l.b.slice(prot, 1, 1));
  for (const auto *ch : {"aw", "ar"}) {
    const std::string c = ch;
    if (p.id_bits)
      face_in[c + "id"] = l.num(p.id_bits, 0);
    face_in[c + "addr"] = addr;
    face_in[c + "len"] = l.fit(a.len, p.axi_len_bits);
    face_in[c + "size"] = size;
    face_in[c + "burst"] = l.b.select(wrap, l.num(2, 2), l.num(2, 1));
    face_in[c + "lock"] = exclusive;
    face_in[c + "cache"] = l.b.concat(
        ch == std::string("aw") ? l.b.concat(p.hprot_bits == 7 ? l.b.slice(prot, 5, 1) : zero,
                                             l.b.slice(prot, p.hprot_bits == 7 ? 4 : 3, 1))
                                : l.b.concat(l.b.slice(prot, p.hprot_bits == 7 ? 4 : 3, 1),
                                             p.hprot_bits == 7 ? l.b.slice(prot, 5, 1) : zero),
        l.b.slice(prot, 2, 2));
    face_in[c + "prot"] = axprot;
  }
  face_in["awvalid"] = a.awvalid;
  face_in["arvalid"] = a.arvalid;
  face_in["wdata"] = l.b.select(a.end, l.num(p.data_bits, 0), hwdata);
  face_in["wstrb"] = l.b.select(a.end, l.num(be_bits, 0), lanes);
  // HWUSER travels with HWDATA: the groups of the beat's lanes, zero elsewhere.
  if (hwuser)
    face_wuser = strobed_groups(*hwuser, face_in.at("wstrb"), be_bits);
  face_in["wlast"] = l.b.select(a.end, l.eq(a.left, 1), a.beat_last);
  face_in["wvalid"] = a.wvalid;
  face_in["bready"] = one;
  face_in["rready"] = a.rready;
}

// What a write shows the request merger while its engine cannot issue it (hint write_waiting).
void InitiatorLowering::write_waiting(ValueId issuing, ValueId admits, ValueId fresh,
                                      ValueId wvalid) {
  // A request at the port keeps the source's zones open while it competes: the plain valid, off the
  // decode the waiting hint reads.
  l.b.output("nl_hint_write_port", w_aw.valid, "hint", "write_port");
  if (multi) {
    // A burst bound for the network that waits for its ID shows as waiting to the request merger
    // (its W beat at hand), which then holds the other direction behind it.
    l.b.output(
        "nl_hint_write_waiting",
        l.both(l.reset, l.either(l.both(l.both(issuing, l.inv(admits)),
                                        l.both(l.either(w_admission.admitted, w_admission.missing),
                                               p.lite ? l.either(w_beat_full, wvalid) : wvalid)),
                                 l.both(l.both(fresh, l.both(w_aw.valid, l.inv(w_track.room))),
                                        l.both(l.either(w_admission.admitted, w_admission.missing),
                                               p.lite ? l.either(w_beat_full, wvalid) : wvalid)))),
        "hint", "write_waiting");
    return;
  }
  // Only a burst bound for the network: a local answer would leave the merger waiting for it.
  l.b.output("nl_hint_write_waiting",
             p.mode_windows.empty() && !p.axi5_ports.atomic
                 ? l.both(l.both(l.reset, l.inv(fresh)),
                          l.both(l.both(w_aw.valid, wvalid),
                                 l.either(w_admission.admitted, w_admission.missing)))
                 : zero,
             "hint", "write_waiting");
}
void InitiatorLowering::write_issue_setup() {
  w_aw = address_face("aw");
  w_wdata = axi_input("wdata", p.data_bits);
  w_wstrb = axi_input("wstrb", be_bits);
  w_wlast = p.lite ? one : axi_input("wlast", 1);
  if (p.axi3 && p.id_bits)
    w_wid = axi_input("wid", p.id_bits);
  data_side_inputs();
  w_wvalid = axi_input("wvalid", 1);
  if (!p.tilelink || p.tilelink_uh)
    w_bready = axi_input("bready", 1);
  w_wrq_ready = l.b.input("nl_wreq_ready", 1, "wreq", "ready");
  w_wrsp_valid = l.b.input("nl_wrsp_valid", 1, "wrsp", "valid");
  for (const auto &[field, width] : burst_response_fields(p.data_bits, burst, p.source_bits))
    w_wrsp_in[field] = l.b.input("nl_wrsp_" + field, width, "wrsp", field);

  w_wr_state = l.state("wr.state", 2);
  // A Lite (or APB) burst has one beat: its count left is 0 or, past that beat, all ones.
  // An APB burst counts nothing: it leaves whole, its beat stays on the face and carries no WLAST.
  w_remaining = p.apb    ? l.b.constant(p.axi_len_bits, 0)
                : p.lite ? l.b.replicated(l.state("wr.remaining", 1), p.axi_len_bits)
                         : l.state("wr.remaining", p.axi_len_bits);
  // Beat containers are aligned to the size: a Lite (or APB) face of one size keeps the bits below
  // it zero, and a full AXI4/AXI3 legal burst stays inside one 4 KiB page so only its 12-bit page
  // offset advances (plan_obligations.cpp counts the same).
  const bool page_beat = !p.lite && !p.ahb && !p.apb.has_value() && !p.axi5_ports.atomic &&
                         transport_address_bits > 12;
  if (!p.apb)
    w_beat_addr =
        page_beat ? l.state("wr.beat_addr", 12)
        : p.lite && lite_size
            ? l.b.zero_low(l.state("wr.beat_addr", transport_address_bits - lite_size), lite_size)
            : l.state("wr.beat_addr", transport_address_bits);
  w_poisoned = p.apb ? zero : l.state("wr.poisoned", 1);
  // A full AXI4 engine passes W beats through; a Lite engine holds one beat until its AW.
  if (p.lite) {
    w_beat_full = l.state("wr.beat_full", 1);
    if (!p.apb) {
      w_beat_data = l.state("wr.beat_data", p.data_bits);
      w_beat_be = l.state("wr.beat_be", be_bits);
    }
  } else
    w_beat_full = zero;
  w_bresp_reg = l.state("wr.bresp", p.bresp_bits);
  if (p.response_user_bits)
    w_buser_reg = l.state("wr.b_user", p.response_user_bits);
  if (p.echo.trace && p.carry_groups && p.byte_groups.trace)
    w_b_trace = l.state("wr.b_trace", 1);
  if (p.mte == Axi5Tagging::Standard)
    w_b_tagmatch = l.state("wr.b_tagmatch", 2);
  if (p.axi5_ports.write_cmo && p.axi5_ports.persist_cmo)
    w_b_persist = l.state("wr.b_persist", 1);

  w_response_idle = l.eq(w_wr_state, 0);
  w_idle = w_response_idle;
  if (sends_atomic() && !multi) {
    // A single write slot uses the read channel's existing ownership bit.
    r_atomic_active = l.state("rr.atomic_active", 1);
    w_idle = l.both(w_idle, l.inv(r_atomic_active));
  }
  w_beats = l.eq(w_wr_state, 1);
  w_waiting = l.eq(w_wr_state, 2);
  w_respond = l.eq(w_wr_state, 3);

  // With several bursts in flight the request engine issues (states 0 and 1) and holds a local
  // completion until the B staging takes it (state 2). Slot: ID and the WLAST mismatch poison.
  std::vector<std::pair<std::string, unsigned>> slot_fields{{"poison", 1}};
  if (const auto bits = p.echo.bits(true))
    slot_fields.emplace_back("echo", bits);
  if (p.mte == Axi5Tagging::Standard)
    slot_fields.emplace_back("match", 1);
  if (p.axi5_ports.write_cmo && p.axi5_ports.persist_cmo)
    slot_fields.emplace_back("persist", 1);
  const bool slot_direct =
      !p.crossing && !p.lite && p.id_bits > 0 && id_entries >= p.max_outstanding;
  const auto total_dests = p.destination_count();
  const bool single_dest = (total_dests == 1 && p.hidden_destinations.empty()) || p.late_id_binding;
  const unsigned net_dest_bits =
      single_dest
          ? 0U
          : std::max(1U, static_cast<unsigned>(std::bit_width(total_dests ? total_dests - 1 : 0U)));
  // Set as the atomic of a slot takes its read slot, cleared as that read slot frees
  // (read_response).
  if (sends_atomic() && multi)
    for (unsigned k = 0; k < p.max_outstanding; ++k)
      w_pair_owed.push_back(l.state("wr.s" + std::to_string(k) + ".pair_owed", 1));
  w_track =
      multi ? open_tracker(l, "wr", p.max_outstanding, id_entries, p.id_bits, dest_bits,
                           slot_fields, false, slot_direct, single_dest, net_dest_bits, w_pair_owed)
            : Tracker{};
  // Full bursts capture AW before W; Lite uses the existing beat slot independently.
  w_awready = held    ? ValueId{}
              : multi ? l.both(l.reset, l.both(w_idle, w_track.room))
                      : l.both(l.reset, w_idle);
  if (!held)
    w_aw_fire = l.bind("wr.aw_fire", l.both(w_aw.valid, w_awready));
  // An engine with nothing in service (fresh) passes a write straight through: the
  // AW of its handshake cycle enters service at once and the request reads the AW and W faces in
  // that cycle (it depends on the source side only, never on a ready); a beat not taken waits on
  // the W face (a Lite engine's in its beat buffer) and the descriptor in its registers.
  // A held engine with one burst is fresh also in the cycle its B leaves; with several a burst
  // starts only while a slot is free.
  const auto fresh = w_idle;
  w_start =
      held ? l.bind("wr.start",
                    l.both(l.reset, l.both(l.both(fresh, w_aw.valid), multi ? w_track.room : one)))
           : w_aw_fire;
  // An atomic transaction captures its AW descriptor before decoding or issuing so legality checks
  // stay on registered descriptor outputs and never sit on AWVALID to AWREADY.
  const auto straight_base = l.both(fresh, w_start);
  w_straight =
      l.bind("wr.straight", w_aw.atop ? l.both(straight_base, l.eq(*w_aw.atop, 0)) : straight_base);
  // A held engine with one burst reads its descriptor from the face alone: the AW stays there until
  // the burst leaves the issue stage, and nothing issues after that until the next AW is wanted. A
  // stored mode plane samples the address every cycle, so with mode windows the descriptor follows
  // the engine going idle. With several bursts the face holds the burst in issue only while the
  // engine is fresh.
  const bool lean_held = held && multi && p.mode_windows.empty() && p.mte == Axi5Tagging::None &&
                         !(p.axi5_ports.write_cmo && p.axi5_ports.persist_cmo) &&
                         !p.axi5_ports.has_dataless_write() && !p.axi5_ports.mmu_valid;
  const auto w_pass = held && !multi && p.mode_windows.empty() && !p.axi5_ports.atomic
                          ? std::optional<ValueId>{}
                          : std::optional<ValueId>{fresh};
  w_cap = capture_descriptor(l, p, w_track, "wr", w_start, w_pass, multi, w_aw, lean_held);
  const auto raw_w_addr = w_cap.d.addr;
  w_plane = open_plane("wr", w_cap.d.addr, true);
  w_cap.d.addr = planed(w_plane, w_cap.d.addr, w_cap.d);
  const auto &d = w_cap.d;
  w_admission = check_admission(l, p, d, "wr");
  // Resolve effective burst shape once: atomic container reshape takes priority, then WriteZero
  // expansion to a 64-byte aligned zero write, otherwise the original descriptor fields.
  auto load_addr = w_cap.addr32;
  auto load_size = w_aw.size;
  w_load_len = w_aw.len;
  w_eff_len = d.len;
  w_eff_size = d.size;
  auto eff_wrap_addr = d.addr;
  if (w_admission.expand_zero) {
    w_ez_active = p.axi5_ports.atomic
                      ? l.both(l.inv(w_admission.atomic_is), *w_admission.expand_zero)
                      : *w_admission.expand_zero;
    const auto line_len = l.num(p.axi_len_bits, shareable::line_length(be_bits));
    const auto line_sz = l.num(3, shareable::line_size(be_bits));
    load_addr = l.pick(w_ez_active, shareable::line_base(l, load_addr), load_addr);
    load_size = l.pick(w_ez_active, line_sz, load_size);
    w_load_len = l.pick(w_ez_active, line_len, w_load_len);
    eff_wrap_addr = l.pick(w_ez_active, shareable::line_base(l, d.addr), d.addr);
    w_eff_len = l.pick(w_ez_active, line_len, d.len);
    w_eff_size = l.pick(w_ez_active, line_sz, d.size);
    const auto ez_burst = l.pick(w_ez_active, l.num(2, 1), d.burst);
    w_eff_burst = p.axi5_ports.atomic
                      ? l.b.select(w_admission.atomic_is, l.b.constant(2, 1), ez_burst)
                      : ez_burst;
    w_eff_start = p.axi5_ports.atomic
                      ? l.b.select(w_admission.atomic_is, w_admission.atomic_base, eff_wrap_addr)
                      : eff_wrap_addr;
  } else {
    w_eff_burst = p.axi5_ports.atomic
                      ? l.b.select(w_admission.atomic_is, l.b.constant(2, 1), d.burst)
                      : d.burst;
    w_eff_start = p.axi5_ports.atomic
                      ? l.b.select(w_admission.atomic_is, w_admission.atomic_base, d.addr)
                      : d.addr;
  }
  if (p.axi5_ports.atomic) {
    // Expected R transfer count minus 1 (IHI 0022 Issue L, A6.4.7).
    const auto cmp_len =
        l.b.select(l.eq(d.len, 0), l.num(p.axi_len_bits, 0),
                   l.b.concat(zero, l.b.slice(l.minus(d.len, l.num(p.axi_len_bits, 1)), 1,
                                              p.axi_len_bits - 1)));
    w_exp_r_len = l.b.select(w_admission.atomic_compare, cmp_len, d.len);
    w_atomic_r_echo = p.echo.bits(false) ? atomic_read_echo(w_cap.echo_reg) : zero;
    w_lr_active = l.state("wr.local_r_active", 1);
    w_lr_left = l.state("wr.local_r_left", p.axi_len_bits);
    if (p.id_bits)
      w_lr_id = l.state("wr.local_r_id", p.id_bits);
    if (write_local_miss_decerr())
      w_lr_decerr = l.state("wr.local_r_decerr", 1);
    if (p.echo.bits(false))
      w_lr_echo = l.state("wr.local_r_echo", p.echo.bits(false));
    if (sends_atomic()) {
      w_pair_held = l.state("wr.pair_held", 1);
      if (multi)
        w_pair_tag_reg = l.state("wr.pair_tag", w_track.tag_bits);
    }
  }
  // The slot of the burst in issue: one taken by an AW passing straight through, else its own.
  w_issue_tag = multi ? l.b.select(fresh, w_track.alloc, w_cap.tag) : w_cap.tag;

  // Beat container bases: aligned start, then +2^size per beat. WRAP folds the advance
  // back to the region base when the next address would leave the region.
  const unsigned step_bits = page_beat ? 12U : transport_address_bits;
  auto align_nmask = size_nmask(load_size, step_bits);
  const auto load_step_addr = page_beat ? l.b.slice(load_addr, 0, 12) : load_addr;
  w_aligned_input = l.b.binary(Op::BitAnd, load_step_addr, align_nmask);
  w_beat_cur = p.apb ? w_aligned_input : l.b.select(fresh, w_aligned_input, w_beat_addr);
  w_beat_address =
      page_beat ? l.b.concat(l.b.slice(raw_w_addr, 12, transport_address_bits - 12), w_beat_cur)
                : w_beat_cur;
  if (p.axi5_ports.atomic) {
    // An atomic container image always starts at the container base and advances as aligned INCR.
    const auto atomic_first = l.both(w_admission.atomic_is, l.same(w_remaining, w_eff_len));
    const auto atomic_base_unplaned =
        l.both(lean_held ? raw_w_addr : w_cap.addr_reg,
               l.b.unary(Op::BitNot, w_admission.atomic_total_mask, transport_address_bits));
    w_beat_cur = l.b.select(atomic_first, atomic_base_unplaned, w_beat_cur);
    w_beat_address = w_beat_cur;
  }
  auto incr_next = l.bind("wr.addr_incr", next_write_address(w_beat_cur, w_eff_size, step_bits));
  // WRAP region = (len+1) * 2^size for len in {1,3,7,15}: 16 constants by length class and size.
  std::array<ValueId, 4> region_masks;
  for (unsigned cls = 0; cls < 4; ++cls) {
    const unsigned log2_beats = cls + 1;
    std::array<std::uint64_t, 8> masks{};
    for (unsigned s = 0; s < 8; ++s)
      masks[s] = ((std::uint64_t{1} << (log2_beats + std::min(s, largest_size))) - 1) &
                 ((std::uint64_t{1} << step_bits) - 1);
    region_masks[cls] = select_size(l, w_eff_size, masks, step_bits);
  }
  auto wrap_mask = region_masks[3];
  const std::array<std::uint64_t, 4> wrap_lens{1, 3, 7, 15};
  for (unsigned cls = 3; cls-- > 0;)
    wrap_mask = l.b.select(l.eq(w_eff_len, wrap_lens[cls]), region_masks[cls], wrap_mask);
  wrap_mask = l.bind("wr.wrap_mask", wrap_mask);
  auto wrap_nmask = l.b.unary(Op::BitNot, wrap_mask, step_bits);
  const auto wrap_src_addr = page_beat ? l.b.slice(eff_wrap_addr, 0, 12) : eff_wrap_addr;
  auto wrap_base = l.bind("wr.wrap_base", l.b.binary(Op::BitAnd, wrap_src_addr, wrap_nmask));
  auto wrap_turn = l.bind("wr.wrap_turn", l.eq(l.b.binary(Op::BitAnd, incr_next, wrap_mask), 0));
  auto wrap_next = l.b.select(wrap_turn, wrap_base, incr_next);
  auto addr_next_mode =
      l.bind("wr.addr_next_mode", l.b.select(l.eq(w_eff_burst, 2), wrap_next, incr_next));
  w_addr_next =
      l.bind("wr.addr_next", l.b.select(l.eq(w_eff_burst, 0), w_beat_cur, addr_next_mode));

  // The packet fields derive from the descriptor counters, never WLAST; fresh means first beat.
  w_left = l.bind("wr.left", l.b.select(fresh, w_load_len, w_remaining));
  w_frag_last = l.bind("wr.frag_last", l.eq(w_left, 0));
  w_frag_first = l.bind("wr.frag_first", l.either(fresh, l.same(w_remaining, w_eff_len)));
  // A tracked burst issues only when its ID is idle or bound to its own destination; until then
  // neither W nor the request packet moves.
  const bool has_dataless = p.axi5_ports.has_dataless_write();
  w_offered = has_dataless ? l.either(d.dataless, w_wvalid) : w_wvalid;
  w_issuing_pre = l.either(w_beats, w_straight);
  w_admits = one;
  if (multi) {
    w_dest = destination(l, p, d, w_admission, transport_address_bits, "wr");
    w_dest = bound_destination(l, p, w_dest);
    w_admits = tracker_admits(l, w_track, "wr", d.id, w_dest.first, w_idle, w_cap.tag);
    write_waiting(w_issuing_pre, w_admits, fresh, w_offered);
    w_issuing_pre = l.bind("wr.issue", l.both(w_issuing_pre, w_admits));
  } else if (held) {
    // A burst at the port while the one in service is not done competes for the request merger.
    write_waiting(w_issuing_pre, one, fresh, w_offered);
  }
  w_sent = w_admission.sent;
}
void InitiatorLowering::write_issue_finish() {
  const auto &d = w_cap.d;
  const auto wvalid = w_wvalid;
  const auto wrq_ready = w_wrq_ready;
  auto issuing = w_issuing_pre;
  if (p.axi5_ports.atomic) {
    ValueId pair_wait = zero;
    if (sends_atomic()) {
      w_wants_pair = l.every(std::array{l.reset, w_beats, multi ? w_admits : one, w_sent,
                                        w_admission.atomic_ret, l.inv(w_pair_held)});
      // The free slot goes to the atomic, except once the merger waits for the read: the atomic
      // could not pass the merger, so the read would wait for a slot that never frees.
      const auto yields = r_chosen ? l.both(*r_chosen, r_idle) : zero;
      if (multi) {
        const auto last_free = l.both(r_track.room, l.inv(r_track.two_free));
        const auto takes =
            r_chosen ? l.both(w_wants_pair, l.inv(l.both(yields, last_free))) : w_wants_pair;
        w_atomic_pair_alloc = l.bind("wr.pair_alloc", l.both(takes, r_track.room));
        w_atomic_block_ar = l.both(takes, last_free);
      } else {
        // A read waits too while the staged last beat keeps the atomic from the idle slot, or reads
        // in a row would keep it out for good.
        const auto takes = r_chosen ? l.both(r_idle, l.inv(yields)) : r_idle;
        w_atomic_block_ar = l.both(w_wants_pair, takes);
        w_atomic_pair_alloc = l.bind("wr.pair_alloc", l.both(w_atomic_block_ar, l.inv(r_rsp_full)));
      }
      pair_wait = l.both(l.both(w_sent, w_admission.atomic_ret), l.inv(w_pair_held));
    } else {
      w_wants_pair = zero;
      w_atomic_pair_alloc = zero;
      w_atomic_block_ar = zero;
    }
    const auto lr_wait =
        l.both(l.both(l.inv(w_sent), w_admission.atomic_ret), l.both(w_frag_last, w_lr_active));
    issuing = l.both(issuing, l.inv(l.either(pair_wait, lr_wait)));
  }
  // A W beat leaves in the cycle it is taken (a Lite engine's from its beat buffer). A burst sent
  // to the network (sent) carries all its beats, or, as a decode miss, only its last one as an
  // error request; with address hints the packet splitter behind cuts a missed burst, so it
  // carries all its beats too.
  const bool has_dataless = p.axi5_ports.has_dataless_write();
  const auto offered = p.lite ? l.bind("wr.offered", l.either(w_beat_full, wvalid)) : w_offered;
  w_carry = p.address_hints
                ? w_sent
                : l.either(w_admission.admitted, l.both(w_admission.missing, w_frag_last));
  w_wrq_valid = l.both(l.reset, l.both(issuing, l.both(w_carry, offered)));
  w_transfer = l.bind("wr.transfer", l.both(w_wrq_valid, wrq_ready));
  // A beat is taken only while its burst issues (a tracked burst while it may, issuing is beats
  // without tracking): as it leaves to the network, or at once when the burst completes locally.
  // The next burst's first W beat waits until its AW is in service. A dataless write never takes
  // a W beat.
  w_wready =
      has_dataless
          ? l.both(l.reset, l.both(l.inv(d.dataless),
                                   l.bind("wr.refill",
                                          l.both(l.b.select(w_carry, wrq_ready, one), issuing))))
          : l.both(l.reset,
                   l.bind("wr.refill", l.both(l.b.select(w_carry, wrq_ready, one), issuing)));
  if (p.lite)
    w_wready = l.both(l.reset, l.both(l.either(w_idle, w_beats), l.inv(w_beat_full)));
  w_accept = l.bind("wr.accept", l.both(wvalid, w_wready));
  // The accepted beat's WLAST must mark the final beat of the burst (a Lite beat taken while its
  // buffered predecessor drains sits one position ahead).
  auto wlast_expected =
      l.bind("wr.wlast_expected", l.b.select(w_beat_full, l.eq(w_left, 1), l.eq(w_left, 0)));
  auto mismatch =
      l.either(l.both(w_wlast, l.inv(wlast_expected)), l.both(l.inv(w_wlast), wlast_expected));
  // An AXI3 beat must carry its burst's AWID: without write interleaving the beat belongs to the
  // burst in service.
  if (p.axi3 && p.id_bits)
    mismatch = l.either(mismatch, l.inv(l.b.binary(Op::Equal, w_wid, d.id)));
  // IHI 0022 Issue L A11.3: every active byte lane of a WriteDeferrable transfer must assert
  // WSTRB; partial strobes poison the burst so BRESP returns SLVERR locally.
  if (p.axi5_ports.write_deferrable && p.axi5_attributes.snoop > 1) {
    const auto snoop_at = p.user_bits - p.axi5_attributes.snoop;
    const auto is_wdef = shareable::eq_op(l, l.b.slice(d.user, snoop_at, p.axi5_attributes.snoop),
                                          write_op_deferrable);
    const auto beat_idx = l.b.binary(Op::Subtract, d.len, w_left);
    const unsigned max_sz = std::min(6U, static_cast<unsigned>(std::countr_zero(be_bits)));
    ValueId defer_strb_ok = one;
    for (unsigned s = 2; s <= max_sz; ++s) {
      const unsigned width_bytes = 1U << s;
      const unsigned chunks = be_bits / width_bytes;
      const auto all_ones = l.b.unary(Op::BitNot, l.num(width_bytes, 0), width_bytes);
      std::vector<ValueId> chunk_ok;
      chunk_ok.reserve(chunks);
      for (unsigned c = 0; c < chunks; ++c)
        chunk_ok.push_back(l.same(l.b.slice(w_wstrb, c * width_bytes, width_bytes), all_ones));
      ValueId size_ok = chunk_ok[0];
      if (chunks > 1) {
        const unsigned c_bits = static_cast<unsigned>(std::countr_zero(chunks));
        const auto addr_chunk = s + c_bits <= l.width(d.addr)
                                    ? l.b.slice(d.addr, s, c_bits)
                                    : l.fit(l.b.slice(d.addr, s, l.width(d.addr) - s), c_bits);
        const auto chunk_idx = l.plus(addr_chunk, l.fit(beat_idx, c_bits));
        size_ok = l.by_index(chunk_idx, chunk_ok);
      }
      defer_strb_ok = l.pick(l.eq(d.size, s), size_ok, defer_strb_ok);
    }
    mismatch = l.either(mismatch, l.both(is_wdef, l.inv(defer_strb_ok)));
  }
  w_wlast_mismatch = l.bind("wr.wlast_mismatch", mismatch);
  w_last_transfer = l.both(w_transfer, w_frag_last);
  if (sends_atomic()) {
    l.b.update(w_pair_held,
               l.b.select(w_last_transfer, zero, l.either(w_pair_held, w_atomic_pair_alloc)));
    if (multi)
      l.b.update(w_pair_tag_reg, l.b.select(w_atomic_pair_alloc, r_track.alloc_hi, w_pair_tag_reg));
  }
  // A local burst's beats: accepted from W, or immediate for a dataless write.
  w_absorbed = has_dataless ? l.either(w_accept, l.both(issuing, l.both(d.dataless, l.inv(w_sent))))
                            : w_accept;
  // A tracked Lite write completes locally only once its issue gate opens, after every earlier
  // write (issuing is beats without tracking).
  w_last_absorb = p.lite ? l.both(issuing, l.both(l.inv(w_sent), w_beat_full))
                         : l.both(l.inv(w_sent), l.both(w_absorbed, l.eq(w_left, 0)));
  if (p.address_hints) {
    l.b.output("nl_hint_write_start", w_eff_start, "hint", "write_start");
    l.b.output("nl_hint_write_address", planed(w_plane, w_beat_address, d), "hint",
               "write_address");
    l.b.output("nl_hint_write_length", l.fit(w_eff_len, p.packet_bits()), "hint", "write_length");
  }
  // A write commits its plane when the network takes its first fragment or, completing locally,
  // its first beat is taken (a Lite beat may wait in its buffer before its AW).
  hold_plane(w_plane,
             p.lite         ? w_transfer
             : has_dataless ? l.either(w_accept, l.either(w_transfer, w_absorbed))
                            : w_accept,
             l.either(w_last_transfer, w_last_absorb));
  if (held) {
    // The AW leaves the port pipe as the burst leaves the issue stage.
    w_awready = l.both(l.reset, l.either(w_last_transfer, w_last_absorb));
    w_aw_fire = l.bind("wr.aw_fire", l.both(w_aw.valid, w_awready));
  }
}

void InitiatorLowering::update_write_issue(ValueId wrsp_fire, ValueId local_fill) {
  const auto load = w_start;
  // A burst passing straight through may also end in its handshake cycle.
  const auto done_now = l.both(w_straight, l.either(w_last_transfer, w_last_absorb));
  if (multi)
    l.b.update(
        w_wr_state,
        l.b.select(l.both(load, l.inv(done_now)), l.b.constant(2, 1),
                   l.b.select(w_last_transfer, l.b.constant(2, 0),
                              l.b.select(w_last_absorb, l.b.constant(2, 2),
                                         l.b.select(local_fill, l.b.constant(2, 0), w_wr_state)))));
  else if (held)
    l.b.update(w_wr_state,
               l.b.select(l.both(w_start, l.inv(done_now)), l.b.constant(2, 1),
                          l.b.select(w_last_transfer, l.b.constant(2, 2),
                                     l.b.select(w_last_absorb, l.b.constant(2, 3),
                                                l.b.select(l.either(wrsp_fire, local_fill),
                                                           l.b.constant(2, 0), w_wr_state)))));
  else
    l.b.update(
        w_wr_state,
        l.b.select(l.both(w_start, l.inv(done_now)), l.b.constant(2, 1),
                   l.b.select(w_last_transfer, l.b.constant(2, 2),
                              l.b.select(w_last_absorb, l.b.constant(2, 3),
                                         l.b.select(wrsp_fire, l.b.constant(2, 3),
                                                    l.b.select(l.both(w_respond, w_bready),
                                                               l.b.constant(2, 0), w_wr_state))))));
  auto beat_step = l.bind("wr.beat_step", l.b.constant(p.axi_len_bits, 1));
  auto decrement = l.b.select(w_carry, w_transfer, w_absorbed);
  // A burst passing straight through counts its first beat from the AW face.
  const auto fresh_load = l.both(load, l.inv(w_straight));
  if (!p.apb) {
    l.b.update(
        w_remaining,
        l.b.select(fresh_load, w_load_len,
                   l.b.select(decrement, l.b.binary(Op::Subtract, w_left, beat_step), w_left)));
    l.b.update(w_beat_addr, l.b.select(fresh_load, w_aligned_input,
                                       l.b.select(w_transfer, w_addr_next, w_beat_cur)));
  }
  auto poison_gate =
      (p.local_decode_miss || (p.axi5_ports.atomic && p.admitted_windows.has_value()))
          ? l.either(w_carry, w_admission.local_miss)
          : w_carry;
  if (w_admission.local_ok)
    poison_gate = l.either(poison_gate, *w_admission.local_ok);
  if (w_admission.local_unsupported)
    poison_gate = l.either(poison_gate, *w_admission.local_unsupported);
  const auto taken = l.both(w_accept, poison_gate);
  if (!p.apb)
    l.b.update(
        w_poisoned,
        p.lite ? zero
               : l.b.select(w_start, l.both(taken, w_wlast_mismatch),
                            l.b.select(taken, l.either(w_poisoned, w_wlast_mismatch), w_poisoned)));
  if (p.lite) {
    // An unstrobed byte is captured as zero, so it reaches every target as zero.
    l.b.update(w_beat_full, l.b.select(l.either(w_last_transfer, w_last_absorb), zero,
                                       l.b.select(w_accept, one, w_beat_full)));
    if (!p.apb) {
      l.b.update(w_beat_data,
                 l.b.select(w_accept, strobed_data(l.b, w_wdata, w_wstrb, be_bits), w_beat_data));
      l.b.update(w_beat_be, l.b.select(w_accept, w_wstrb, w_beat_be));
    }
  }
}

void InitiatorLowering::write_complete() {
  const auto &d = w_cap.d;

  // Write response: one aggregated single-fragment packet after the last beat; a network-side
  // breach of that shape folds into SLVERR. A tracked engine stages B: a response packet whenever
  // the staging has room (with its burst's ID and poison), else the local completion held in the
  // issue stage. The staging never waits for anything but BREADY.
  // A held engine with one burst has its own B staging too: the burst is done once its answer is
  // staged, and the next burst issues while that B waits for BREADY.
  const bool staged = multi || held;
  // Local completions can replace a departing B. Network refill is configured separately
  // to keep readiness within this direction's lifecycle when the face shares its response bus.
  const auto b_room = staged ? l.either(l.inv(w_b_full), w_bready) : ValueId{};
  const auto wrsp_room = refill_return_on_pop ? b_room : (staged ? l.inv(w_b_full) : ValueId{});
  // A response of no burst in flight (an idle engine; a free slot) is taken and dropped.
  auto wrsp_ready = multi ? l.both(l.reset, wrsp_room)
                    : held
                        ? l.both(l.reset, l.either(w_response_idle, l.both(w_waiting, wrsp_room)))
                        : l.both(l.reset, l.either(w_waiting, w_response_idle));
  auto wrsp_fire = l.bind("wr.wrsp_fire", l.both(l.both(w_wrsp_valid, wrsp_ready),
                                                 multi ? owns(w_wrsp_in, w_track) : w_waiting));
  auto rsp_bad = l.inv(l.both(w_wrsp_in.at("first"), w_wrsp_in.at("last")));
  auto wrsp_mapped = map_result(l, w_wrsp_in.at("result"), l.either(w_wrsp_in.at("error"), rsp_bad),
                                p.slverr_only, exclusive_okay(w_wrsp_in), p.bresp_bits, true,
                                p.transfault, false, false, p.axi5_ports.write_deferrable, false);
  // The WLAST poison of a tracked burst folds into its staged response.
  if (multi)
    wrsp_mapped = l.b.select(slot_field(l, w_track, "poison", slot_of(w_wrsp_in, w_track)),
                             l.b.constant(p.bresp_bits, 2), wrsp_mapped);
  else if (held)
    wrsp_mapped = l.b.select(w_poisoned, l.b.constant(p.bresp_bits, 2), wrsp_mapped);

  // A local completion waits in state 2 until the staging has room and no response packet
  // competes; responses in flight are bounded by the slot table, and nothing else issues
  // meanwhile, so it is never starved.
  const auto local_fill =
      multi  ? l.bind("wr.local_fill",
                      l.both(l.reset, l.both(w_waiting, l.both(b_room, l.inv(w_wrsp_valid)))))
      : held ? l.bind("wr.local_fill", l.both(l.reset, l.both(w_respond, b_room)))
             : ValueId{};
  update_write_issue(wrsp_fire, local_fill);
  // The burst's WLAST poison when it leaves the issue stage, its last beat included when that
  // beat passes straight from the W face (zero for a local completion).
  const auto push_poison =
      l.both(w_sent, l.either(l.both(l.inv(w_straight), w_poisoned),
                              l.both(l.both(w_accept, w_carry), w_wlast_mismatch)));
  // A response packet takes the B staging with its mapped result and its burst's ID; the local
  // completion with its own code and ID. Either releases its slot and its ID count.
  const auto b_pop =
      staged ? l.bind("wr.pop", l.both(l.both(l.reset, w_b_full), w_bready)) : ValueId{};
  auto local_code = l.num(p.bresp_bits, 2);
  std::optional<ValueId> local_poison_val;
  const auto local_poison = [&] {
    if (!local_poison_val)
      local_poison_val =
          l.either(l.both(l.inv(w_straight), w_poisoned), l.both(w_accept, w_wlast_mismatch));
    return *local_poison_val;
  };
  if (write_local_miss_decerr()) {
    auto miss = w_admission.local_miss;
    if (staged || p.axi5_ports.atomic) {
      const auto poison = local_poison();
      if (p.axi5_ports.atomic)
        w_lr_miss_now = l.both(miss, l.inv(poison));
      if (staged)
        miss = l.latch("wr.miss_response", l.both(miss, l.inv(poison)), w_last_absorb);
    }
    local_code = local_response(miss, p.bresp_bits);
  }
  if (w_admission.local_ok) {
    auto ok = *w_admission.local_ok;
    if (staged)
      ok = l.latch("wr.local_ok_response", l.both(ok, l.inv(local_poison())), w_last_absorb);
    local_code = l.b.select(ok, l.num(p.bresp_bits, 0), local_code);
  }
  if (w_admission.local_unsupported) {
    auto unsup = *w_admission.local_unsupported;
    if (staged)
      unsup =
          l.latch("wr.local_unsup_response", l.both(unsup, l.inv(local_poison())), w_last_absorb);
    local_code = l.b.select(unsup, l.num(p.bresp_bits, 7), local_code);
  }
  std::optional<ValueId> wrsp_tm, local_tm;
  if (w_b_tagmatch) {
    const auto slot_match = multi ? slot_field(l, w_track, "match", slot_of(w_wrsp_in, w_track))
                                  : l.eq(w_cap.tag_op_reg, tag_op_match);
    const auto wrsp_poison = multi  ? slot_field(l, w_track, "poison", slot_of(w_wrsp_in, w_track))
                             : held ? w_poisoned
                                    : zero;
    const auto wrsp_pass =
        p.tag_match
            ? l.every(std::array{l.eq(w_wrsp_in.at("tag_match"), tag_match_pass),
                                 l.inv(w_wrsp_in.at("error")), l.inv(rsp_bad), l.inv(wrsp_poison)})
            : zero;
    wrsp_tm = l.pick(slot_match, l.pick(wrsp_pass, l.num(2, 3), l.num(2, 2)), l.num(2, 0));
    const auto local_match = l.eq(staged ? w_cap.tag_op_reg : d.tag_op, tag_op_match);
    local_tm = l.pick(local_match, l.num(2, 2), l.num(2, 0));
  }
  if (p.axi5_ports.atomic)
    w_lr_load = l.both(w_last_absorb, w_admission.atomic_ret);
  std::optional<ValueId> wrsp_persist, local_persist;
  if (w_b_persist) {
    wrsp_persist =
        multi ? slot_field(l, w_track, "persist", slot_of(w_wrsp_in, w_track)) : w_cap.persist_reg;
    local_persist = staged ? w_cap.persist_reg : d.persist;
  }
  if (staged) {
    l.b.update(w_bresp_reg,
               l.b.select(wrsp_fire, wrsp_mapped, l.b.select(local_fill, local_code, w_bresp_reg)));
    if (w_b_tagmatch)
      l.b.update(*w_b_tagmatch,
                 l.b.select(wrsp_fire, *wrsp_tm, l.b.select(local_fill, *local_tm, *w_b_tagmatch)));
    if (w_b_persist)
      l.b.update(*w_b_persist, l.b.select(wrsp_fire, *wrsp_persist,
                                          l.b.select(local_fill, *local_persist, *w_b_persist)));
    if (w_buser_reg)
      l.b.update(
          *w_buser_reg,
          l.b.select(wrsp_fire, w_wrsp_in.at("user"),
                     l.b.select(local_fill, l.b.constant(p.response_user_bits, 0), *w_buser_reg)));
    if (w_b_trace)
      l.b.update(*w_b_trace,
                 l.b.select(wrsp_fire, response_trace(), l.b.select(local_fill, zero, *w_b_trace)));
    if (p.id_bits)
      l.b.update(w_b_id, l.b.select(wrsp_fire, multi ? response_id(w_wrsp_in) : w_cap.id_reg,
                                    l.b.select(local_fill, w_cap.id_reg, w_b_id)));
    // The burst's echoes come from its slot, or from its descriptor while it is the only one.
    if (p.echo.bits(true))
      l.b.update(w_b_echo,
                 l.b.select(wrsp_fire,
                            multi ? slot_field(l, w_track, "echo", slot_of(w_wrsp_in, w_track))
                                  : w_cap.echo_reg,
                            l.b.select(local_fill, w_cap.echo_reg, w_b_echo)));
    l.b.update(w_b_full,
               l.b.select(l.either(wrsp_fire, local_fill), one, l.b.select(b_pop, zero, w_b_full)));
  } else {
    l.b.update(w_bresp_reg, l.b.select(wrsp_fire, wrsp_mapped,
                                       l.b.select(w_last_absorb, local_code, w_bresp_reg)));
    if (w_b_tagmatch)
      l.b.update(*w_b_tagmatch, l.b.select(wrsp_fire, *wrsp_tm,
                                           l.b.select(w_last_absorb, *local_tm, *w_b_tagmatch)));
    if (w_b_persist)
      l.b.update(*w_b_persist, l.b.select(wrsp_fire, *wrsp_persist,
                                          l.b.select(w_last_absorb, *local_persist, *w_b_persist)));
    if (w_buser_reg)
      l.b.update(*w_buser_reg,
                 l.b.select(wrsp_fire, w_wrsp_in.at("user"),
                            l.b.select(w_last_absorb, l.b.constant(p.response_user_bits, 0),
                                       *w_buser_reg)));
    if (w_b_trace)
      l.b.update(*w_b_trace, l.b.select(wrsp_fire, response_trace(),
                                        l.b.select(w_last_absorb, zero, *w_b_trace)));
  }
  if (multi) {
    // The poison is known when the burst leaves the issue stage
    // (zero for a local completion).
    std::map<std::string, ValueId> captured{{"poison", zero}};
    if (p.echo.bits(true))
      captured["echo"] = w_aw.echo;
    if (p.mte == Axi5Tagging::Standard)
      captured["match"] = l.eq(w_aw.tag_op, tag_op_match);
    if (w_b_persist)
      captured["persist"] = w_aw.persist;
    close_tracker(
        l, w_track, w_start, captured, l.bind("wr.push", l.either(w_last_transfer, w_last_absorb)),
        w_issue_tag, {{"poison", push_poison}}, d.id, w_dest.second, p.crossing,
        {{wrsp_fire, slot_of(w_wrsp_in, w_track), p.id_bits ? response_id(w_wrsp_in) : ValueId{}},
         {local_fill, w_cap.tag, p.id_bits ? w_cap.id_reg : ValueId{}}});
  }

  // Fragment fields in contract order (message.hpp): the descriptor is replicated on every
  // fragment; first/last derive from the beat position.
  std::map<std::string, ValueId> wrq;
  Descriptor d_out = d;
  if (w_admission.expand_zero) {
    d_out.addr = w_eff_start;
    d_out.len = w_eff_len;
    d_out.size = w_eff_size;
    d_out.burst = w_eff_burst;
    const auto &attr = p.axi5_attributes;
    if (attr.snoop) {
      const auto dom = attr.domain
                           ? l.b.slice(d.user, p.user_bits - attr.snoop - attr.domain, attr.domain)
                           : shareable::default_domain(l, d.cache);
      const auto sh = shareable::shareable(l, dom);
      const auto new_snoop =
          l.pick(sh, l.num(attr.snoop, write_op_unique_full), l.num(attr.snoop, write_op_plain));
      const auto ez_user =
          p.user_bits > attr.snoop
              ? l.b.concat(new_snoop, l.b.slice(d.user, 0, p.user_bits - attr.snoop))
              : new_snoop;
      d_out.user = l.pick(w_ez_active, ez_user, d.user);
    }
  }
  // A decode miss sends its last beat alone (with address hints every beat), no strobes, as error.
  const auto beat_address = planed(w_plane, w_beat_address, d);
  wrq["address"] = missed(l, p, w_admission.unmapped, beat_address, beat_address);
  request_descriptor_fields(
      l, p, wrq, d_out, w_admission, one,
      p.address_hints
          ? d_out.len
          : l.b.select(w_admission.unmapped, l.b.constant(p.axi_len_bits, 0), d_out.len),
      multi ? std::optional{w_issue_tag} : std::nullopt,
      p.axi5_ports.atomic ? std::optional{w_admission.atomic_code} : std::nullopt,
      sends_atomic() && multi ? std::optional{l.b.select(w_admission.atomic_ret, w_pair_tag_reg,
                                                         l.b.constant(r_track.tag_bits, 0))}
                              : std::nullopt);
  if (p.axi5_ports.atomic && !w_admission.expand_zero) {
    wrq["burst"] = w_eff_burst;
    if (p.start_address)
      wrq["start_address"] = missed(l, p, w_admission.unmapped, w_eff_start, w_eff_start);
  }
  wrq["wrap_end"] = wrap_end_of(l, wrq.at("write"), wrq.at("burst"), wrq.at("length"),
                                wrq.at("size"), wrq.at("address"));
  wrq["first"] = p.address_hints ? w_frag_first : l.either(w_frag_first, w_admission.unmapped);
  wrq["last"] = w_frag_last;
  const bool has_dataless = p.axi5_ports.has_dataless_write();
  // The W face's beat (unstrobed bytes zero), a Lite engine's from its buffer once it holds it.
  const auto face_data = strobed_data(l.b, w_wdata, w_wstrb, be_bits);
  const auto buffered = p.lite && !p.apb;
  wrq["data"] = buffered ? l.b.select(w_beat_full, w_beat_data, face_data) : face_data;
  if (has_dataless)
    wrq["data"] = l.b.select(d.dataless, l.num(p.data_bits, 0), wrq.at("data"));
  if (p.carry_groups) {
    wrq["data_user"] = write_groups();
    if (has_dataless)
      wrq["data_user"] = l.b.select(d.dataless, l.num(be_bits * p.data_user_bits_per_byte, 0),
                                    wrq.at("data_user"));
  } else if (p.data_user_bits_per_byte)
    wrq["data_user"] =
        p.data_user_port_bits
            ? groups::regroup(l, face_wuser, be_bits, p.byte_groups.user, p.data_user_bits_per_byte)
            : l.num(be_bits * p.data_user_bits_per_byte, 0);
  auto be_val = l.b.select(
      has_dataless ? l.either(w_admission.unmapped, d.dataless) : w_admission.unmapped,
      l.b.constant(be_bits, 0), buffered ? l.b.select(w_beat_full, w_beat_be, w_wstrb) : w_wstrb);
  if (w_admission.expand_zero) {
    ValueId ez_be{};
    if (be_bits <= 64) {
      ez_be = l.b.unary(Op::BitNot, l.num(be_bits, 0), be_bits);
    } else {
      const auto ones64 = l.b.unary(Op::BitNot, l.num(64, 0), 64);
      const auto zeros64 = l.num(64, 0);
      ez_be =
          l.pick(l.b.slice(d.addr, 6, 1), l.b.concat(ones64, zeros64), l.b.concat(zeros64, ones64));
    }
    be_val = l.pick(w_ez_active, ez_be, be_val);
  }
  wrq["be"] = be_val;
  if (p.memory_tags) {
    wrq["tag_op"] = p.mte != Axi5Tagging::None ? d.tag_op : l.num(2, tag_op_none);
    const auto no_tag_data = [&] {
      const auto masked =
          has_dataless ? l.either(w_admission.unmapped, d.dataless) : w_admission.unmapped;
      return w_admission.drop_clean_tags ? l.either(masked, *w_admission.drop_clean_tags) : masked;
    };
    // A12.2.6: these conversions can discard clean tags. Update retains dirty tags.
    if (w_admission.drop_clean_tags)
      wrq["tag_op"] = l.pick(*w_admission.drop_clean_tags, l.num(2, tag_op_none), d.tag_op);
    wrq["granules"] = p.mte != Axi5Tagging::None
                          ? l.b.select(no_tag_data(), l.num(tag_granules_width(be_bits, false), 0),
                                       write_granules())
                          : l.num(tag_granules_width(be_bits, false), 0);
  }
  l.b.output("nl_wreq_valid", w_wrq_valid, "wreq", "valid");
  for (const auto &[field, width] : burst_request_fields(p.data_bits, burst, p.source_bits))
    l.b.output("nl_wreq_" + field, wrq.at(field), "wreq", field);
  l.b.output("nl_wrsp_ready", wrsp_ready, "wrsp", "ready");

  if (p.source_lock)
    l.b.output("nl_hint_write_lock", d.lock, "hint", "write_lock");
  axi_output("awready", w_awready);
  axi_output("wready", w_wready);
  if (staged) {
    axi_output("bvalid", w_bvalid);
    axi_output("bresp", w_bresp_reg);
    if (w_b_tagmatch || w_b_persist)
      axi_output("bcomp", one);
    if (w_b_persist)
      axi_output("bpersist", *w_b_persist);
    if (w_b_tagmatch)
      axi_output("btagmatch", *w_b_tagmatch);
    if (p.id_bits && !p.lite)
      axi_output("bid", w_b_id);
    user_output("buser", w_buser_reg, zero);
    echo_outputs("b", w_b_echo);
  } else {
    axi_output("bvalid", w_bvalid);
    axi_output("bresp", l.b.select(w_poisoned, l.b.constant(p.bresp_bits, 2), w_bresp_reg));
    if (w_b_tagmatch || w_b_persist)
      axi_output("bcomp", one);
    if (w_b_persist)
      axi_output("bpersist", *w_b_persist);
    if (w_b_tagmatch)
      axi_output("btagmatch", l.b.select(l.both(w_poisoned, l.eq(w_cap.tag_op_reg, tag_op_match)),
                                         l.num(2, 2), *w_b_tagmatch));
    if (p.id_bits && !p.lite)
      axi_output("bid", d.id);
    user_output("buser", w_buser_reg, zero);
    echo_outputs("b", d.echo);
  }
}
void InitiatorLowering::read_issue_setup() {
  r_ar = address_face("ar");
  if (!p.tilelink || p.tilelink_uh)
    r_rready = axi_input("rready", 1);
  r_rrq_ready = l.b.input("nl_rreq_ready", 1, "rreq", "ready");
  r_rrsp_valid = l.b.input("nl_rrsp_valid", 1, "rrsp", "valid");
  for (const auto &[field, width] : burst_response_fields(p.data_bits, burst, p.source_bits))
    r_rrsp_in[field] = l.b.input("nl_rrsp_" + field, width, "rrsp", field);

  r_rr_state = l.state("rr.state", 2);
  // A held engine's request is taken when its final packet enters the network (the composition's
  // request merger takes it); only then does its AR leave the port pipe.
  if (held)
    r_taken = l.b.input("nl_hint_read_taken", 1, "hint", "read_taken");
  if (p.read_choice) {
    r_chosen = l.state("rr.chosen", 1);
    l.b.update(*r_chosen, l.b.input("nl_hint_read_chosen", 1, "hint", "read_chosen"));
  }
  // The tracked engine counts the face burst's delivered beats instead.
  r_remaining = multi || p.apb ? ValueId{} : l.state("rr.remaining", p.axi_len_bits);
  r_rsp_full = l.state("rr.rsp_full", 1);
  r_rsp_data = l.state("rr.rsp_data", p.data_bits);
  if (p.data_user_port_bits)
    face_ruser = l.state("rr.rsp_data_user", be_bits * p.byte_groups.user);
  if (p.carry_groups)
    r_rsp_groups = l.state("rr.rsp_data_user", be_bits * p.data_user_bits_per_byte);
  if (p.mte != Axi5Tagging::None && p.memory_tags)
    r_rsp_granules = l.state("rr.rsp_granules", tag_granules_width(be_bits, true));
  r_rsp_result = l.state("rr.rsp_result", p.result_bits);
  r_rsp_error = l.state("rr.rsp_error", 1);
  r_rsp_last = l.state("rr.rsp_last", 1);
  // The staged beat's exclusive_okay (EXOKAY), when the profile carries it.
  if (p.exclusive)
    r_rsp_exclusive = l.state("rr.rsp_exclusive_okay", 1);
  if (p.response_user_bits)
    r_rsp_user = l.state("rr.rsp_user", p.response_user_bits);
  if (tf_rule()) {
    if (multi)
      for (unsigned k = 0; k < p.max_outstanding; ++k)
        r_tf.push_back(l.state("rr.s" + std::to_string(k) + ".tf", 1));
    else
      r_tf.push_back(l.state("rr.tf_first", 1));
  }
  if (p.axi5_ports.atomic) {
    r_offered_atomic = l.state("rr.local_atomic", 1);
    if (sends_atomic() && !multi) {
      if (p.id_bits)
        r_atomic_id = l.state("rr.atomic_id", p.id_bits);
      if (p.echo.bits(false))
        r_atomic_echo = l.state("rr.atomic_echo", p.echo.bits(false));
    }
  }

  r_idle = l.eq(r_rr_state, 0);
  r_emitting = l.eq(r_rr_state, 1);
  r_stream = l.eq(r_rr_state, 2);
  r_errstream = l.eq(r_rr_state, 3);

  std::vector<std::pair<std::string, unsigned>> slot_fields;
  if (!p.lite && !p.apb && !p.ahb)
    slot_fields.emplace_back("prefix", std::countr_zero(be_bits));
  if (const auto bits = p.echo.bits(false))
    slot_fields.emplace_back("echo", bits);
  if (sends_atomic() && multi) {
    slot_fields.emplace_back("is_atomic", 1);
    slot_fields.emplace_back("pair_write", w_track.tag_bits);
  }
  const bool slot_direct =
      !p.crossing && !p.lite && p.id_bits > 0 && id_entries >= p.max_outstanding;
  const auto total_dests = p.destination_count();
  const bool single_dest = (total_dests == 1 && p.hidden_destinations.empty()) || p.late_id_binding;
  const unsigned net_dest_bits =
      single_dest
          ? 0U
          : std::max(1U, static_cast<unsigned>(std::bit_width(total_dests ? total_dests - 1 : 0U)));
  r_track = multi
                ? open_tracker(l, "rr", p.max_outstanding, id_entries, p.id_bits, dest_bits,
                               slot_fields, sends_atomic(), slot_direct, single_dest, net_dest_bits)
                : Tracker{};
}
void InitiatorLowering::read_issue_finish() {
  const auto rrq_ready = r_rrq_ready;
  r_arready = held    ? ValueId{}
              : multi ? l.both(l.reset, l.both(r_idle, r_track.room))
                      : l.both(l.reset, r_idle);
  if (!held && sends_atomic())
    r_arready = l.both(r_arready, l.inv(w_atomic_block_ar));
  if (!held)
    r_ar_fire = l.bind("rr.ar_fire", l.both(r_ar.valid, r_arready));
  // A held engine with one burst is done once its last R beat is staged.
  r_fresh = r_idle;
  r_start = held ? l.bind("rr.start",
                          l.both(l.reset, l.both(l.both(r_fresh, r_ar.valid),
                                                 sends_atomic() ? l.both(multi ? r_track.room : one,
                                                                         l.inv(w_atomic_block_ar))
                                                                : (multi ? r_track.room : one))))
                 : r_ar_fire;
  // A held engine with one burst reads its descriptor from the face alone: the AR stays there until
  // the network takes the request or the burst turns local, and nothing issues after that until
  // the next AR is wanted, so the descriptor never waits on the engine state or the beat count.
  const bool lean_held = held && multi && p.mode_windows.empty() && p.mte == Axi5Tagging::None &&
                         !(p.axi5_ports.write_cmo && p.axi5_ports.persist_cmo) &&
                         !p.axi5_ports.has_dataless_write() && !p.axi5_ports.mmu_valid;
  const auto r_pass = held && !multi ? std::optional<ValueId>{} : std::optional<ValueId>{r_fresh};
  r_cap = capture_descriptor(l, p, r_track, "rr", r_start, r_pass, multi, r_ar, lean_held);
  // A read request is one fragment: its plane follows the flags until the network takes it.
  r_plane = open_plane("rr", r_cap.d.addr, false);
  r_cap.d.addr = planed(r_plane, r_cap.d.addr, r_cap.d);
  const auto &d = r_cap.d;
  if (p.apb && p.apb_data_bits < 32)
    apb_read_address = d.addr;
  // The slot of the burst being issued: one taken by the handshake that passes straight
  // through, else the burst's own.
  r_issue_tag = multi ? l.b.select(r_idle, r_track.alloc, r_cap.tag) : r_cap.tag;
  auto admission = check_admission(l, p, d, "rr");
  r_decode_miss = admission.local_miss;

  auto align_nmask = size_nmask(d.size);
  auto aligned_base = l.b.binary(Op::BitAnd, d.addr, align_nmask);

  // Single-fragment read request carrying the descriptor.
  std::map<std::string, ValueId> rrq;
  // A decode miss leaves as an error request at the miss window.
  rrq["address"] = missed(l, p, admission.unmapped, aligned_base, aligned_base);
  request_descriptor_fields(l, p, rrq, d, admission, zero, d.len,
                            multi ? std::optional{r_issue_tag} : std::nullopt);
  rrq["first"] = one;
  rrq["last"] = one;
  rrq["data"] = l.b.constant(p.data_bits, 0);
  if (p.data_user_bits_per_byte)
    rrq["data_user"] = l.num(be_bits * p.data_user_bits_per_byte, 0);
  rrq["be"] = l.b.constant(be_bits, 0);
  if (p.memory_tags) {
    rrq["tag_op"] = p.mte != Axi5Tagging::None ? d.tag_op : l.num(2, tag_op_none);
    rrq["granules"] = l.num(tag_granules_width(be_bits, false), 0);
  }
  // The descriptor registers load on the same edge that leaves IDLE, so the admission decision is
  // taken in EMIT: a rejected burst moves to ERRSTREAM without ever asserting rrq_valid. A
  // tracked burst leaves EMIT only when its ID is idle or bound to its own destination.
  r_issuing = r_emitting;
  // An admitted AR handshake of an idle engine issues at once.
  auto straight = l.both(r_fresh, r_start);
  if (multi) {
    r_dest = destination(l, p, d, admission, transport_address_bits, "rr");
    r_dest = bound_destination(l, p, r_dest);
    const auto admits = tracker_admits(l, r_track, "rr", d.id, r_dest.first, r_idle, r_cap.tag);
    l.b.output(
        "nl_hint_read_waiting",
        l.both(l.reset,
               l.either(l.both(l.both(l.either(r_emitting, straight), l.inv(admits)),
                               l.either(admission.admitted, admission.missing)),
                        l.both(may_wait(l.both(r_fresh, l.both(r_ar.valid, l.inv(r_track.room)))),
                               l.either(admission.admitted, admission.missing)))),
        "hint", "read_waiting");
    l.b.output("nl_hint_read_port", r_ar.valid, "hint", "read_port");
    r_issuing = l.bind("rr.issue", l.both(r_emitting, admits));
    straight = l.both(straight, admits);
  } else if (held) {
    l.b.output("nl_hint_read_port", r_ar.valid, "hint", "read_port");
    l.b.output("nl_hint_read_waiting",
               l.both(may_wait(l.both(l.reset, l.inv(r_fresh))),
                      l.both(r_ar.valid, l.either(admission.admitted, admission.missing))),
               "hint", "read_waiting");
  }
  r_sent = admission.sent;
  straight = l.bind("rr.straight", l.both(straight, r_sent));
  auto rrq_valid = l.both(l.reset, l.either(straight, l.both(r_issuing, r_sent)));
  r_emit_fire = l.bind("rr.emit_fire", l.both(rrq_valid, rrq_ready));
  if (p.source_lock)
    l.b.output("nl_hint_read_lock", d.lock, "hint", "read_lock");
  if (p.address_hints)
    l.b.output("nl_hint_read_start", d.addr, "hint", "read_start");
  l.b.output("nl_rreq_valid", rrq_valid, "rreq", "valid");
  for (const auto &[field, width] : burst_request_fields(p.data_bits, burst, p.source_bits))
    l.b.output("nl_rreq_" + field, rrq.at(field), "rreq", field);
}

// Whether a read that waits for a slot may ask the merger to wait for it. An atomic holds its read
// slot before it passes the merger, so a read behind such slots alone would wait for an atomic that
// waits for the merger. An atomic still without its slot goes first, or reads could take every
// slot ahead of it. A read that the merger already waits for keeps asking and gets the next slot.
ValueId InitiatorLowering::may_wait(ValueId slot_wait) {
  if (!sends_atomic())
    return slot_wait;
  auto atomics = r_atomic_active;
  if (multi) {
    std::vector<ValueId> held_by_atomic;
    std::ranges::transform(r_track.fields, std::back_inserter(held_by_atomic),
                           [](const auto &slot) { return slot.at("is_atomic"); });
    atomics = l.every(held_by_atomic);
  }
  auto may = l.inv(l.either(w_wants_pair, atomics));
  if (r_chosen)
    may = l.either(*r_chosen, may);
  return l.both(slot_wait, l.bind("rr.may_wait", may));
}

// A taken response beat loads the staging.
void InitiatorLowering::stage_beat(ValueId load, std::optional<ValueId> data_load) {
  std::vector<std::pair<ValueId, std::string>> staged{
      {r_rsp_data, "data"}, {r_rsp_result, "result"}, {r_rsp_error, "error"}, {r_rsp_last, "last"}};
  if (p.data_user_port_bits)
    staged.emplace_back(face_ruser, "data_user");
  if (r_rsp_exclusive)
    staged.emplace_back(*r_rsp_exclusive, "exclusive_okay");
  if (r_rsp_user)
    staged.emplace_back(*r_rsp_user, "user");
  if (r_rsp_groups)
    staged.emplace_back(*r_rsp_groups, "data_user");
  if (r_rsp_granules)
    staged.emplace_back(*r_rsp_granules, "granules");
  // The first INCR beat has no requested bytes below the captured start. Later beats may replay
  // earlier bytes of a gathered word, so only the first one clears this prefix, in its data and
  // its byte groups.
  std::optional<std::pair<ValueId, ValueId>> prefix;
  if (!p.lite && !p.apb && !p.ahb) {
    auto offset = multi ? slot_field(l, r_track, "prefix", slot_of(r_rrsp_in, r_track))
                  : reuse_read_count()
                      ? l.b.slice(r_remaining, 0, std::countr_zero(be_bits))
                      : l.pick(l.eq(r_cap.burst_reg, 1),
                               l.b.slice(r_cap.addr_reg, 0, std::countr_zero(be_bits)),
                               l.num(std::countr_zero(be_bits), 0));
    if (sends_atomic() && !multi && !reuse_read_count())
      offset = l.b.select(r_atomic_active, l.num(std::countr_zero(be_bits), 0), offset);
    const auto lanes =
        l.shl(l.b.unary(Op::BitNot, l.num(be_bits, 0), be_bits), offset, be_bits - 1);
    const auto first =
        l.both(r_rrsp_in.at("first"),
               l.both(piece_count::read_result_ok(l, r_rrsp_in.at("result"), p.extended_read_ok),
                      l.inv(r_rrsp_in.at("error"))));
    prefix = {first, strobe_lanes(l.b, lanes, be_bits)};
  }
  // Issue L A13.6.4: TRANSFAULT applies to all or no transfers of a read burst. Capture whether
  // beat 0 was TRANSFAULT (1 flop per read slot); force later beats to TRANSFAULT with zero data
  // when beat 0 faulted, or downgrade a later TRANSFAULT beat to SLVERR when beat 0 did not.
  std::optional<ValueId> tf_force, tf_downgrade;
  if (tf_rule()) {
    const auto beat_is_tf = l.both(l.eq(r_rrsp_in.at("result"), result_translation_fault),
                                   l.inv(r_rrsp_in.at("error")));
    const auto is_first = r_rrsp_in.at("first");
    ValueId slot_tf = r_tf.front();
    if (multi) {
      const auto tag = slot_of(r_rrsp_in, r_track);
      for (unsigned k = 1; k < r_tf.size(); ++k)
        slot_tf = l.b.select(l.eq(tag, k), r_tf[k], slot_tf);
      for (unsigned k = 0; k < r_tf.size(); ++k)
        l.b.update(r_tf[k],
                   l.b.select(l.both(l.both(load, is_first), l.eq(tag, k)), beat_is_tf, r_tf[k]));
    } else {
      l.b.update(r_tf.front(), l.b.select(l.both(load, is_first), beat_is_tf, r_tf.front()));
    }
    tf_force = l.both(l.inv(is_first), slot_tf);
    tf_downgrade = l.both(l.inv(is_first), l.both(l.inv(slot_tf), beat_is_tf));
  }
  for (const auto &[reg, field] : staged) {
    auto value = r_rrsp_in.at(field);
    if (field == "data_user" && p.data_user_port_bits)
      value = groups::regroup(l, value, be_bits, p.data_user_bits_per_byte, p.byte_groups.user);
    if (field == "data" && prefix)
      value = l.pick(prefix->first, l.both(value, prefix->second), value);
    if (field == "data_user" && prefix && r_rsp_groups)
      value = l.pick(
          prefix->first,
          l.both(value, groups::gather(l, prefix->second, be_bits, p.data_user_bits_per_byte)),
          value);
    if (tf_force) {
      if (field == "result") {
        value = l.pick(*tf_downgrade, l.num(p.result_bits, result_target_error), value);
        value = l.pick(*tf_force, l.num(p.result_bits, result_translation_fault), value);
      } else if (field == "error" || field == "exclusive_okay") {
        value = l.pick(*tf_force, zero, value);
      } else if (field == "data") {
        value = l.pick(*tf_force, l.num(p.data_bits, 0), value);
      } else if (field == "data_user" || field == "granules") {
        value = l.pick(*tf_force, l.num(l.width(value), 0), value);
      }
    }
    l.b.update(reg, l.b.select(field == "data" && data_load ? *data_load : load, value, reg));
  }
}

void InitiatorLowering::update_local_atomic_r(ValueId raccept) {
  if (!p.axi5_ports.atomic)
    return;
  const auto step = l.both(raccept, r_face_atomic);
  const auto done = l.both(step, l.eq(w_lr_left, 0));
  l.b.update(w_lr_active, l.b.select(w_lr_load, one, l.b.select(done, zero, w_lr_active)));
  l.b.update(w_lr_left,
             l.b.select(w_lr_load, w_exp_r_len,
                        l.b.select(step, l.minus(w_lr_left, l.num(p.axi_len_bits, 1)), w_lr_left)));
  if (p.id_bits)
    l.b.update(w_lr_id, l.b.select(w_lr_load, w_cap.id_reg, w_lr_id));
  if (write_local_miss_decerr())
    l.b.update(w_lr_decerr, l.b.select(w_lr_load, w_lr_miss_now, w_lr_decerr));
  if (p.echo.bits(false))
    l.b.update(w_lr_echo, l.b.select(w_lr_load, w_atomic_r_echo, w_lr_echo));
  l.b.update(r_offered_atomic, l.both(l.both(l.reset, r_face_atomic), l.inv(done)));
}

// Build state-only valid cones before the shared face chooses either ready.
void InitiatorLowering::write_response_valid() {
  if (multi || held) {
    w_b_full = l.state("wr.b_full", 1);
    if (p.id_bits)
      w_b_id = l.state("wr.rsp_id", p.id_bits);
    if (const auto bits = p.echo.bits(true))
      w_b_echo = l.state("wr.rsp_echo", bits);
  }
  w_bvalid = l.both(l.reset, multi || held ? w_b_full : w_respond);
}
void InitiatorLowering::read_response_valid() {
  if ((multi || held) && p.echo.bits(false))
    r_rsp_echo = l.state("rr.rsp_echo", p.echo.bits(false));
  if (multi) {
    r_rsp_id = p.id_bits ? l.state("rr.rsp_id", p.id_bits) : ValueId{};
    r_beat = l.state("rr.beat", p.axi_len_bits);
    r_local_burst = l.state("rr.local_burst", 1);
    r_offered = l.state("rr.offered", 1);
    if (p.axi5_ports.atomic) {
      const auto pick_local = l.both(l.inv(r_rsp_full), r_errstream);
      const auto pick_atomic = l.both(l.inv(r_rsp_full), l.both(l.inv(r_errstream), w_lr_active));
      r_face_atomic =
          l.bind("rr.face_atomic",
                 l.b.select(r_offered_atomic, one, l.b.select(r_offered, zero, pick_atomic)));
      r_face_local =
          l.bind("rr.face_local", l.b.select(r_offered_atomic, zero,
                                             l.b.select(r_offered, r_local_burst, pick_local)));
      r_rvalid = l.both(l.reset, l.b.select(r_face_atomic, w_lr_active,
                                            l.b.select(r_face_local, r_errstream, r_rsp_full)));
    } else {
      r_face_local = l.bind("rr.face_local", l.b.select(r_offered, r_local_burst,
                                                        l.both(l.inv(r_rsp_full), r_errstream)));
      r_rvalid = l.both(l.reset, l.b.select(r_face_local, r_errstream, r_rsp_full));
    }
  } else if (held) {
    r_rsp_id = p.id_bits ? l.state("rr.rsp_id", p.id_bits) : ValueId{};
    if (p.axi5_ports.atomic) {
      const auto other_valid = l.either(r_rsp_full, r_errstream);
      r_face_atomic = l.bind("rr.face_atomic", l.b.select(r_offered_atomic, one,
                                                          l.both(l.inv(other_valid), w_lr_active)));
      r_face_local = l.both(l.both(r_errstream, l.inv(r_rsp_full)), l.inv(r_face_atomic));
      r_rvalid = l.both(l.reset, l.either(other_valid, w_lr_active));
    } else {
      r_face_local = l.both(r_errstream, l.inv(r_rsp_full));
      r_rvalid = l.both(l.reset, l.either(r_rsp_full, r_errstream));
    }
  } else {
    if (p.axi5_ports.atomic) {
      const auto other_valid = l.either(l.both(r_stream, r_rsp_full), r_errstream);
      r_face_atomic = l.bind("rr.face_atomic", l.b.select(r_offered_atomic, one,
                                                          l.both(l.inv(other_valid), w_lr_active)));
      r_rvalid = l.both(l.reset, l.either(other_valid, w_lr_active));
    } else {
      r_rvalid = l.both(l.reset, l.either(l.both(r_stream, r_rsp_full), r_errstream));
    }
  }
}

void InitiatorLowering::read_response_held(ValueId local_code) {
  // The R face passes staged beats and owns its ID: the burst's end at the staging lets the next
  // burst issue while its last beat waits for RREADY. A local answer takes the face once no
  // beat is staged.
  const auto raccept = l.bind("rr.accept", l.both(r_rvalid, r_rready));
  const auto rrsp_ready = l.both(
      l.reset,
      l.either(r_idle,
               l.both(r_stream,
                      return_room(r_rsp_full, p.axi5_ports.atomic
                                                  ? l.both(raccept, l.inv(l.either(r_face_local,
                                                                                   r_face_atomic)))
                                                  : raccept))));
  const auto rrsp_load = l.bind("rr.rsp_load", l.both(l.both(r_rrsp_valid, rrsp_ready), r_stream));
  const auto last_beat = l.eq(r_remaining, 0);
  auto tail_saved = zero, tail_in_staging = zero;
  if (p.local_decode_miss) {
    // Like a network tail, a miss tail frees the issue stage even under R backpressure.
    const auto saved = l.state("rr.miss_tail", 1);
    const auto miss = p.slverr_only ? one : l.b.slice(local_code, 0, 1);
    tail_saved = l.every(std::array{l.reset, r_face_local, last_beat, miss, l.inv(r_rready)});
    l.b.update(saved, l.pick(rrsp_load, zero, l.either(saved, tail_saved)));
    tail_in_staging = l.both(r_rsp_full, saved);
  }
  const auto network_last = reuse_read_count() ? r_rrsp_in.at("last") : last_beat;
  auto done =
      l.either(l.both(rrsp_load, network_last), l.both(l.both(raccept, r_face_local), last_beat));
  if (p.local_decode_miss)
    done = l.either(done, tail_saved);
  auto next_state =
      l.b.select(r_start, l.b.select(r_emit_fire, l.b.constant(2, 2), l.b.constant(2, 1)),
                 l.b.select(l.both(r_emitting, l.inv(r_sent)), l.b.constant(2, 3),
                            l.b.select(r_emit_fire, l.b.constant(2, 2),
                                       l.b.select(done, l.b.constant(2, 0), r_rr_state))));
  if (sends_atomic()) {
    next_state = l.b.select(w_atomic_pair_alloc, l.b.constant(2, 2), next_state);
    l.b.update(r_atomic_active,
               l.b.select(w_atomic_pair_alloc, one, l.b.select(done, zero, r_atomic_active)));
    if (p.id_bits)
      l.b.update(r_atomic_id, l.b.select(w_atomic_pair_alloc, w_cap.id_reg, r_atomic_id));
    if (p.echo.bits(false))
      l.b.update(r_atomic_echo, l.b.select(w_atomic_pair_alloc, w_atomic_r_echo, r_atomic_echo));
  }
  l.b.update(r_rr_state, next_state);
  const auto count_step = reuse_read_count() ? l.both(raccept, r_face_local)
                                             : l.either(rrsp_load, l.both(raccept, r_face_local));
  update_read_count(count_step);
  update_local_atomic_r(raccept);
  const auto stage = p.local_decode_miss ? l.either(rrsp_load, tail_saved) : rrsp_load;
  l.b.update(
      r_rsp_full,
      l.b.select(stage, one,
                 l.b.select(p.axi5_ports.atomic
                                ? l.both(raccept, l.inv(l.either(r_face_local, r_face_atomic)))
                                : l.both(raccept, l.inv(r_face_local)),
                            zero, r_rsp_full)));
  stage_beat(rrsp_load);
  if (p.id_bits) {
    const auto stage_id =
        sends_atomic() ? l.b.select(r_atomic_active, r_atomic_id, r_cap.id_reg) : r_cap.id_reg;
    l.b.update(r_rsp_id, l.b.select(stage, stage_id, r_rsp_id));
  }
  if (p.echo.bits(false)) {
    const auto stage_echo = sends_atomic()
                                ? l.b.select(r_atomic_active, r_atomic_echo, r_cap.echo_reg)
                                : r_cap.echo_reg;
    l.b.update(r_rsp_echo, l.b.select(stage, stage_echo, r_rsp_echo));
  }
  l.b.output("nl_rrsp_ready", rrsp_ready, "rrsp", "ready");
  r_arready = l.both(l.reset, l.either(r_taken, l.both(r_emitting, l.inv(r_sent))));
  r_ar_fire = l.bind("rr.ar_fire", l.both(r_ar.valid, r_arready));
  axi_output("arready", r_arready);
  axi_output("rvalid", r_rvalid);
  const auto face_local =
      p.local_decode_miss ? l.either(r_face_local, tail_in_staging) : r_face_local;
  const auto face_error =
      local_miss_decerr()
          ? local_response(l.either(tail_in_staging, l.b.slice(local_code, 0, 1)), p.rresp_bits)
          : local_code;
  const auto face_zero_data =
      p.axi5_ports.atomic ? l.either(face_local, r_face_atomic) : face_local;
  axi_output("rdata", l.b.select(face_zero_data, l.b.constant(p.data_bits, 0), r_rsp_data));
  auto rresp = l.b.select(face_local, face_error,
                          map_result(l, r_rsp_result, r_rsp_error, p.slverr_only, r_rsp_exclusive,
                                     p.rresp_bits, false, p.transfault, p.axi5_ports.prefetch,
                                     p.axi5_ports.shareable_cache, false, p.extended_read_ok));
  if (p.axi5_ports.atomic)
    rresp = l.b.select(r_face_atomic, local_atomic_r_code(), rresp);
  axi_output("rresp", rresp);
  auto rlast_val =
      l.b.select(r_face_local, last_beat,
                 p.local_decode_miss ? l.either(tail_in_staging, r_rsp_last) : r_rsp_last);
  if (p.axi5_ports.atomic)
    rlast_val = l.b.select(r_face_atomic, l.eq(w_lr_left, 0), rlast_val);
  axi_output("rlast", l.bind("rr.rlast", rlast_val));
  if (p.id_bits) {
    auto rid = l.b.select(r_face_local, r_cap.id_reg, r_rsp_id);
    if (p.axi5_ports.atomic)
      rid = l.b.select(r_face_atomic, w_lr_id, rid);
    axi_output("rid", rid);
  }
  auto echo = p.echo.bits(false) ? l.b.select(r_face_local, r_cap.echo_reg, r_rsp_echo) : zero;
  if (p.axi5_ports.atomic && p.echo.bits(false))
    echo = l.b.select(r_face_atomic, w_lr_echo, echo);
  echo_outputs("r", echo);
  read_group_outputs(face_zero_data, rresp, request_trace(echo, false));
}

void InitiatorLowering::read_response() {
  const auto &d = r_cap.d;
  auto local_code = l.num(p.rresp_bits, 2);
  if (local_miss_decerr())
    local_code = local_response(
        l.latch("rr.miss_response", r_decode_miss, l.both(r_issuing, l.inv(r_sent))), p.rresp_bits);
  if (multi) {
    // The R face passes response beats in arrival order (bursts of different IDs interleave as
    // the network delivers them); a beat's tag names its burst's slot, its last marker is RLAST.
    // The local completion in the issue stage (state 3) counts its beats against its descriptor
    // and takes the face when no beat is staged (nothing else issues meanwhile). An offered
    // beat stays until accepted (AXI A3.2.1); return_room controls refill on a pop.
    auto last_beat_raw = l.b.select(r_face_local, l.b.binary(Op::Equal, r_beat, d.len), r_rsp_last);
    if (p.axi5_ports.atomic)
      last_beat_raw = l.b.select(r_face_atomic, l.eq(w_lr_left, 0), last_beat_raw);
    const auto last_beat = l.bind("rr.last_beat", last_beat_raw);
    auto raccept = l.bind("rr.accept", l.both(r_rvalid, r_rready));
    const auto rrsp_room =
        return_room(r_rsp_full, p.axi5_ports.atomic
                                    ? l.both(raccept, l.inv(l.either(r_face_local, r_face_atomic)))
                                    : l.both(raccept, l.inv(r_face_local)));
    auto rrsp_ready = l.both(l.reset, rrsp_room);
    auto rrsp_load =
        l.bind("rr.rsp_load", l.both(l.both(r_rrsp_valid, rrsp_ready), owns(r_rrsp_in, r_track)));
    const auto pop = l.bind("rr.pop", l.both(raccept, last_beat));
    const auto local_issue = l.both(r_issuing, l.inv(r_sent));
    const auto push = l.bind("rr.push", l.either(r_emit_fire, local_issue));
    const auto enter = r_start;
    // A request passed straight through leaves the engine idle; a held one waits in state 2.
    const auto sent =
        held ? l.b.select(r_taken, l.b.constant(2, 0), l.b.constant(2, 2)) : l.b.constant(2, 0);
    l.b.update(
        r_rr_state,
        l.b.select(
            l.both(r_emit_fire, r_idle), sent,
            l.b.select(enter, l.b.constant(2, 1),
                       l.b.select(r_emit_fire, sent,
                                  l.b.select(local_issue, l.b.constant(2, 3),
                                             l.b.select(l.either(l.both(pop, r_face_local),
                                                                 held ? l.both(l.eq(r_rr_state, 2),
                                                                               r_taken)
                                                                      : zero),
                                                        l.b.constant(2, 0), r_rr_state))))));
    l.b.update(r_beat,
               l.b.select(l.both(pop, r_face_local), l.b.constant(p.axi_len_bits, 0),
                          l.b.select(l.both(raccept, r_face_local), l.inc(r_beat), r_beat)));
    const auto non_atomic_valid =
        p.axi5_ports.atomic ? l.both(r_rvalid, l.inv(r_face_atomic)) : r_rvalid;
    l.b.update(r_local_burst, l.b.select(non_atomic_valid, r_face_local, r_local_burst));
    l.b.update(r_offered, l.both(non_atomic_valid, l.inv(r_rready)));
    update_local_atomic_r(raccept);
    l.b.update(
        r_rsp_full,
        l.b.select(rrsp_load, one,
                   l.b.select(p.axi5_ports.atomic
                                  ? l.both(raccept, l.inv(l.either(r_face_local, r_face_atomic)))
                                  : l.both(raccept, l.inv(r_face_local)),
                              zero, r_rsp_full)));
    if (p.id_bits)
      l.b.update(r_rsp_id, l.b.select(rrsp_load, response_id(r_rrsp_in), r_rsp_id));
    if (p.echo.bits(false))
      l.b.update(r_rsp_echo,
                 l.b.select(rrsp_load, slot_field(l, r_track, "echo", slot_of(r_rrsp_in, r_track)),
                            r_rsp_echo));
    // The staged data matters only while staged: with room it may load every cycle.
    stage_beat(rrsp_load, p.early_r_data ? std::optional{rrsp_room} : std::nullopt);
    std::map<std::string, ValueId> captured;
    if (!p.lite && !p.apb && !p.ahb)
      captured["prefix"] =
          l.pick(l.eq(r_ar.burst, 1), l.b.slice(r_ar.addr, 0, std::countr_zero(be_bits)),
                 l.num(std::countr_zero(be_bits), 0));
    if (p.echo.bits(false))
      captured["echo"] = r_ar.echo;
    if (sends_atomic())
      captured["is_atomic"] = zero;
    std::optional<ExtraSlotFill> extra_fill;
    std::vector<ValueId> id_free_enable;
    if (sends_atomic()) {
      std::map<std::string, ValueId> atomic_vals{{"is_atomic", one}};
      if (multi)
        atomic_vals["pair_write"] = w_issue_tag;
      if (!p.lite && !p.apb && !p.ahb)
        atomic_vals["prefix"] = l.num(std::countr_zero(be_bits), 0);
      if (p.echo.bits(false))
        atomic_vals["echo"] = w_atomic_r_echo;
      extra_fill = ExtraSlotFill{w_atomic_pair_alloc, r_track.alloc_hi, std::move(atomic_vals)};
      id_free_enable = {l.inv(slot_field(l, r_track, "is_atomic", slot_of(r_rrsp_in, r_track))),
                        one};
      const auto pair_done =
          l.every(std::array{rrsp_load, r_rrsp_in.at("last"),
                             slot_field(l, r_track, "is_atomic", slot_of(r_rrsp_in, r_track))});
      const auto pair_of = slot_field(l, r_track, "pair_write", slot_of(r_rrsp_in, r_track));
      for (unsigned k = 0; k < w_pair_owed.size(); ++k)
        l.b.update(
            w_pair_owed[k],
            l.b.select(l.both(w_atomic_pair_alloc, l.eq(w_issue_tag, k)), one,
                       l.b.select(l.both(pair_done, l.eq(pair_of, k)), zero, w_pair_owed[k])));
    }
    close_tracker(l, r_track, r_start, captured, push, r_issue_tag, {}, d.id, r_dest.second,
                  p.crossing,
                  {{l.both(rrsp_load, r_rrsp_in.at("last")), slot_of(r_rrsp_in, r_track),
                    p.id_bits ? response_id(r_rrsp_in) : ValueId{}},
                   {l.both(pop, r_face_local), r_cap.tag, r_cap.id_reg}},
                  extra_fill, sends_atomic() ? &id_free_enable : nullptr);
    l.b.output("nl_rrsp_ready", rrsp_ready, "rrsp", "ready");
    if (held) {
      // The AR leaves the port pipe as the network takes its request, or on a local answer.
      r_arready = l.both(l.reset, l.either(r_taken, local_issue));
      r_ar_fire = l.bind("rr.ar_fire", l.both(r_ar.valid, r_arready));
    }
    axi_output("arready", r_arready);
    axi_output("rvalid", r_rvalid);
    const auto face_zero_data =
        p.axi5_ports.atomic ? l.either(r_face_local, r_face_atomic) : r_face_local;
    axi_output("rdata", l.b.select(face_zero_data, l.b.constant(p.data_bits, 0), r_rsp_data));
    auto rresp = l.b.select(r_face_local, local_code,
                            map_result(l, r_rsp_result, r_rsp_error, p.slverr_only, r_rsp_exclusive,
                                       p.rresp_bits, false, p.transfault, p.axi5_ports.prefetch,
                                       p.axi5_ports.shareable_cache, false, p.extended_read_ok));
    if (p.axi5_ports.atomic)
      rresp = l.b.select(r_face_atomic, local_atomic_r_code(), rresp);
    axi_output("rresp", rresp);
    // An AXI4-Lite face has neither RLAST nor RID.
    const auto rlast = l.bind("rr.rlast", last_beat);
    if (!p.lite)
      axi_output("rlast", rlast);
    if (p.id_bits && !p.lite) {
      auto rid = l.b.select(r_face_local, r_cap.id_reg, r_rsp_id);
      if (p.axi5_ports.atomic)
        rid = l.b.select(r_face_atomic, w_lr_id, rid);
      axi_output("rid", l.bind("rr.face_id", rid));
    }
    auto echo = p.echo.bits(false) ? l.b.select(r_face_local, r_cap.echo_reg, r_rsp_echo) : zero;
    if (p.axi5_ports.atomic && p.echo.bits(false))
      echo = l.b.select(r_face_atomic, w_lr_echo, echo);
    echo_outputs("r", echo);
    read_group_outputs(face_zero_data, rresp, request_trace(echo, false));
    // A tracked engine never reaches the APB tail (an APB face holds at most one
    // burst), so this return is the final finish of lower_axi4_initiator.
    return;
  }
  if (held) {
    read_response_held(local_code);
    return;
  }
  // Response beat skid buffer with flow-through; RLAST is forwarded from the fragment's last
  // marker. The local error stream counts rejected burst beats on the same valid/accept cone.
  auto raccept = l.bind("rr.accept", l.both(r_rvalid, r_rready));
  const auto read_accept = p.axi5_ports.atomic ? l.both(raccept, l.inv(r_face_atomic)) : raccept;
  // An idle engine takes and drops a beat (see wr.wrsp_fire).
  auto rrsp_ready =
      l.both(l.reset, l.either(r_idle, l.both(r_stream, return_room(r_rsp_full, read_accept))));
  auto rrsp_load = l.bind("rr.rsp_load", l.both(l.both(r_rrsp_valid, rrsp_ready), r_stream));
  // An APB burst has one beat.
  auto last_beat = p.apb ? one : l.eq(r_remaining, 0);
  const auto final = reuse_read_count() ? l.pick(r_errstream, last_beat, r_rsp_last) : last_beat;
  auto stream_done = l.both(read_accept, final);

  auto next_state =
      l.b.select(r_start, l.b.select(r_emit_fire, l.b.constant(2, 2), l.b.constant(2, 1)),
                 l.b.select(l.both(r_emitting, l.inv(r_sent)), l.b.constant(2, 3),
                            l.b.select(r_emit_fire, l.b.constant(2, 2),
                                       l.b.select(stream_done, l.b.constant(2, 0), r_rr_state))));
  if (sends_atomic()) {
    next_state = l.b.select(w_atomic_pair_alloc, l.b.constant(2, 2), next_state);
    l.b.update(r_atomic_active, l.b.select(w_atomic_pair_alloc, one,
                                           l.b.select(stream_done, zero, r_atomic_active)));
    if (p.id_bits)
      l.b.update(r_atomic_id, l.b.select(w_atomic_pair_alloc, w_cap.id_reg, r_atomic_id));
    if (p.echo.bits(false))
      l.b.update(r_atomic_echo, l.b.select(w_atomic_pair_alloc, w_atomic_r_echo, r_atomic_echo));
  }
  l.b.update(r_rr_state, next_state);
  update_read_count(reuse_read_count() ? l.both(read_accept, r_errstream) : read_accept);
  update_local_atomic_r(raccept);
  l.b.update(r_rsp_full,
             l.b.select(stream_done, zero,
                        l.b.select(rrsp_load, one, l.b.select(read_accept, zero, r_rsp_full))));
  stage_beat(rrsp_load);
  l.b.output("nl_rrsp_ready", rrsp_ready, "rrsp", "ready");

  axi_output("arready", r_arready);
  axi_output("rvalid", r_rvalid);
  const auto face_zero_data =
      p.axi5_ports.atomic ? l.either(r_errstream, r_face_atomic) : r_errstream;
  axi_output("rdata", l.b.select(face_zero_data, l.b.constant(p.data_bits, 0), r_rsp_data));
  auto rresp = l.b.select(r_errstream, local_code,
                          map_result(l, r_rsp_result, r_rsp_error, p.slverr_only, r_rsp_exclusive,
                                     p.rresp_bits, false, p.transfault, p.axi5_ports.prefetch,
                                     p.axi5_ports.shareable_cache, false, p.extended_read_ok));
  if (p.axi5_ports.atomic)
    rresp = l.b.select(r_face_atomic, local_atomic_r_code(), rresp);
  axi_output("rresp", rresp);
  auto last_val = l.b.select(r_errstream, last_beat, r_rsp_last);
  if (p.axi5_ports.atomic)
    last_val = l.b.select(r_face_atomic, l.eq(w_lr_left, 0), last_val);
  const auto last = l.bind("rr.rlast", last_val);
  if (!p.lite)
    axi_output("rlast", last);
  if (p.id_bits && !p.lite) {
    auto rid = sends_atomic() ? l.b.select(r_atomic_active, r_atomic_id, d.id) : d.id;
    if (p.axi5_ports.atomic)
      rid = l.b.select(r_face_atomic, w_lr_id, rid);
    axi_output("rid", rid);
  }
  auto echo = sends_atomic() && p.echo.bits(false)
                  ? l.b.select(r_atomic_active, r_atomic_echo, d.echo)
                  : d.echo;
  if (p.axi5_ports.atomic && p.echo.bits(false))
    echo = l.b.select(r_face_atomic, w_lr_echo, echo);
  echo_outputs("r", echo);
  read_group_outputs(face_zero_data, rresp, request_trace(echo, false));
}
void InitiatorLowering::apb_tail() {
  if (p.apb) {
    // PREADY is the registered B or R valid: one transfer held, answered no sooner than ACCESS.
    const auto bvalid = face_out.at("bvalid"), rvalid = face_out.at("rvalid");
    const auto bfail = l.b.slice(face_out.at("bresp"), 1, 1);
    const auto rfail = l.b.slice(face_out.at("rresp"), 1, 1);
    l.bind("wr.b_take", l.both(bvalid, apb_access));
    const auto answer = l.either(bvalid, rvalid);
    apb_data_user_tail(answer, l.both(rvalid, l.inv(rfail)));
    l.b.output("nl_apb_pready", answer, "apb", "pready");
    if (*p.apb == Protocol::Apb5 && p.response_user_port_bits)
      l.b.output("nl_apb_pbuser", l.b.select(bvalid, face_out.at("buser"), face_out.at("ruser")),
                 "apb", "pbuser");
    // PRDATA is zero unless the last answer is a read without error; its word stays in the staging,
    // which only the next read loads.
    const auto read_kept = l.state("rr.prdata_read", 1);
    const auto read_shown = l.b.select(answer, l.both(rvalid, l.inv(rfail)), read_kept);
    l.b.update(read_kept, read_shown);
    auto read_data = r_rsp_data;
    if (p.apb_data_bits < 32) {
      const auto lane_kept = l.state("rr.prdata_lane", 2);
      const auto lane = l.b.select(answer, l.b.slice(apb_read_address, 0, 2), lane_kept);
      l.b.update(lane_kept, lane);
      auto word = l.b.constant(p.apb_data_bits, 0);
      for (unsigned offset = 0; offset < 4; offset += face_bytes)
        word =
            l.b.select(l.eq(lane, offset), l.b.slice(read_data, offset * 8, p.apb_data_bits), word);
      read_data = word;
    }
    l.b.output("nl_apb_prdata", l.b.select(read_shown, read_data, l.b.constant(p.apb_data_bits, 0)),
               "apb", "prdata");
    // PSLVERR keeps the last answer until the next one.
    const auto kept = l.state("rr.pslverr", 1);
    const auto pslverr =
        l.b.select(answer, l.either(l.both(bvalid, bfail), l.both(rvalid, rfail)), kept);
    l.b.update(kept, pslverr);
    l.b.output("nl_apb_pslverr", pslverr, "apb", "pslverr");
  }
}

} // namespace

void InitiatorLowering::ahb_tail() {
  if (!p.ahb)
    return;
  const auto &a = ahb;
  const auto aw_fire = l.both(a.awvalid, face_out.at("awready"));
  const auto request = l.either(aw_fire, l.both(a.arvalid, face_out.at("arready")));
  const auto w_fire = l.both(a.wvalid, face_out.at("wready"));
  const auto bvalid = face_out.at("bvalid"), rvalid = face_out.at("rvalid");
  const auto r_fire = l.both(rvalid, a.rready);
  const auto bfail = l.b.slice(face_out.at("bresp"), 1, 1);
  const auto rfail = l.b.slice(face_out.at("rresp"), 1, 1);
  // B is always taken: a bufferable write ignores it, any other write ends on it.
  l.bind("wr.b_take", bvalid);
  const auto beat_w =
      l.both(l.both(a.serve, a.write), l.both(l.inv(a.done), w_fire)); // this beat's W
  const auto hold = l.both(l.inv(a.posted), a.beat_last);
  const auto answered = l.both(a.done, bvalid);
  const auto beat_r = l.both(l.both(a.serve, l.inv(a.write)), r_fire);
  const auto ok = l.either(l.either(l.both(beat_w, l.inv(hold)), l.both(answered, l.inv(bfail))),
                           l.both(beat_r, l.inv(rfail)));
  // The first ERROR cycle holds HREADYOUT low; the second (ahb.err) completes the beat.
  const auto fail =
      l.bind("ahb.fail", l.either(l.either(l.both(a.bad, l.inv(a.err)), l.both(answered, bfail)),
                                  l.both(beat_r, rfail)));
  const auto ready = l.bind("ahb.ready", l.either(l.inv(a.phase), l.either(a.err, ok)));
  l.b.output("nl_ahb_hreadyout", ready, "ahb", "hreadyout");
  l.b.output("nl_ahb_hresp", l.either(a.err, fail), "ahb", "hresp");
  if (p.ahb5 && p.response_user_port_bits) {
    const auto absent = l.num(p.response_user_port_bits, 0);
    const auto write = l.both(answered, l.inv(bfail));
    const auto read = l.both(beat_r, l.inv(rfail));
    l.b.output(
        "nl_ahb_hbuser",
        l.b.select(write, face_out.at("buser"), l.b.select(read, face_out.at("ruser"), absent)),
        "ahb", "hbuser");
  }
  auto read_data = face_out.at("rdata");
  if (p.local_decode_miss)
    read_data = l.pick(a.err, l.num(p.data_bits, 0), read_data);
  l.b.output("nl_ahb_hrdata", read_data, "ahb", "hrdata");
  // HEXOKAY: an EXOKAY completion, with HREADYOUT and never with HRESP (IHI0033C 10.3.1).
  if (p.hexcl) {
    const auto exokay = [&](const char *resp) { return l.eq(face_out.at(resp), 1); };
    const auto okay = l.either(l.both(answered, exokay("bresp")), l.both(beat_r, exokay("rresp")));
    l.b.output("nl_ahb_hexokay", l.both(okay, l.inv(l.either(a.err, fail))), "ahb", "hexokay");
  }
  // HRUSER: the groups of a read beat's lanes as it completes, zero otherwise. The second ERROR
  // cycle completes no beat, and HRUSER does not matter in the first (IHI0033C 11.2).
  if (p.data_user_port_bits)
    l.b.output("nl_ahb_hruser",
               strobed_groups(face_ruser, l.b.select(beat_r, a.lanes, l.num(be_bits, 0)), be_bits),
               "ahb", "hruser");
  l.b.update(a.err, fail);
  l.b.update(a.sent, l.both(l.inv(l.both(a.phase, ready)), l.either(a.sent, request)));
  l.b.update(a.done, l.b.select(answered, zero, l.either(a.done, l.both(beat_w, hold))));
  const auto left = l.minus(l.b.select(request, l.plus(l.zext(a.len, 5), l.num(5, 1)), a.left),
                            l.zext(l.either(w_fire, r_fire), 5));
  l.b.update(a.left, left);
  l.b.update(a.open_write, l.b.select(request, a.write, a.open_write));
  l.b.update(a.flight, l.b.select(aw_fire, one, l.b.select(bvalid, zero, a.flight)));
  // A piece with beats left ends when HREADY samples anything but a SEQ or BUSY of its burst: its
  // W beats go out unstrobed, its R beats are dropped.
  const auto continuing = l.both(a.hsel, l.either(l.eq(a.htrans, 3), l.eq(a.htrans, 1)));
  l.b.update(a.end,
             l.both(l.inv(l.eq(left, 0)), l.either(a.end, l.both(a.hready, l.inv(continuing)))));
}
Result<NodeHardware> lower_axi4_initiator(const Axi4InitiatorProfile &profile) {
  std::vector<Diagnostic> errors;
  initiator_width_errors(profile, errors);
  initiator_capacity_errors(profile, errors);
  // The route windows are checked only once the profile itself is clean.
  if (errors.empty())
    initiator_window_errors(profile, errors);
  if (!errors.empty())
    return Result<NodeHardware>::failure(std::move(errors));

  // Zero tag bits with several bursts in flight derive the narrowest field.
  auto resolved = profile;
  if (resolved.max_outstanding > 1 && !resolved.tag_bits)
    resolved.tag_bits = static_cast<unsigned>(std::bit_width(resolved.max_outstanding - 1));
  if (resolved.atomic && resolved.max_outstanding > 1 && !resolved.pair_tag_bits)
    resolved.pair_tag_bits = static_cast<unsigned>(std::bit_width(resolved.max_outstanding - 1));
  const auto &p = resolved;
  logic::Logic l;
  InitiatorLowering engine(l, p);
  engine.apb_face();
  engine.ahb_face();
  std::optional<TileLinkIngress> tilelink;
  std::optional<TileLinkUhIngress> tilelink_uh;
  if (p.tilelink_uh) {
    tilelink_uh.emplace(l, p);
    engine.face_in = tilelink_uh->inputs;
  } else if (p.tilelink) {
    tilelink.emplace(l, p);
    engine.face_in = tilelink->inputs;
  }

  if (p.axi5_ports.atomic) {
    // Open both channel states first so atomic writes can allocate a read slot and route local R.
    engine.write_issue_setup();
    engine.read_issue_setup();
    engine.write_issue_finish();
    engine.write_response_valid();
    engine.write_complete();
    engine.read_issue_finish();
    engine.read_response_valid();
    engine.read_response();
  } else {
    if (p.write) {
      engine.write_issue();
      engine.write_response_valid();
      if (!tilelink)
        engine.write_complete();
    }
    if (p.read) {
      engine.read_issue();
      engine.read_response_valid();
    }
    if (tilelink) {
      // Shared D arbitration must not couple the two network return lifecycles.
      engine.refill_return_on_pop = false;
      tilelink->response_ready({{"bvalid", engine.w_bvalid}, {"rvalid", engine.r_rvalid}});
      engine.w_bready = tilelink->inputs.at("bready");
      engine.r_rready = tilelink->inputs.at("rready");
      engine.write_complete();
    }
    if (p.read)
      engine.read_response();
  }

  engine.apb_tail();
  engine.ahb_tail();
  if (tilelink)
    tilelink->finish(engine.face_out);
  if (tilelink_uh)
    tilelink_uh->finish(engine.face_out);
  // An atomic TL-UH face routes each R beat by the ID that the engine shows.
  if (tilelink_uh && p.axi5_ports.atomic)
    return l.finish_wired("nocloom_axi4_initiator_" + p.name);
  return l.finish("nocloom_axi4_initiator_" + p.name);
}

} // namespace nocloom::detail
