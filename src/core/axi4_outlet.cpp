#include "axi4_outlet.hpp"
#include "atomic.hpp"
#include "atomic_engine.hpp"
#include "attribute_map.hpp"
#include "axi4_compact_outlet.hpp"
#include "axi5_attributes.hpp"
#include "beat_stage.hpp"
#include "burst_faces.hpp"
#include "byte_groups.hpp"
#include "capability.hpp"
#include "decode_packet.hpp"
#include "diagnostic.hpp"
#include "exclusive_id.hpp"
#include "exclusive_monitor.hpp"
#include "logic.hpp"
#include "mapping_decode.hpp"
#include "message.hpp"
#include "piece_count.hpp"
#include "shareable.hpp"
#include "strobe_lanes.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <functional>
#include <iterator>
#include <numeric>

namespace nocloom::detail {
namespace {
using logic::Logic;
using Fields = std::map<std::string, ValueId>;

// sizes bounds AxSIZE: 4 serves the 32/64-bit outlets; 5 to 8 add
// the 16- to 128-byte beats of 128- to 1024-bit outlets.
ValueId advance(Logic &l, ValueId address, const Fields &d, unsigned sizes) {
  const auto bits = l.b.ir.values.at(address.index).width;
  auto zero = l.b.constant(bits, 0);
  auto stride = l.pow2(d.at("size"), bits, sizes - 1);
  auto next = l.b.binary(Op::Subtract, address, l.b.binary(Op::Subtract, zero, stride));
  auto span = l.b.unary(Op::ZeroExtend, d.at("length"), bits);
  span = l.b.binary(Op::Subtract, span, l.b.constant(bits, (std::uint64_t{1} << bits) - 1));
  auto scaled = span;
  for (unsigned i = 1; i < sizes; ++i) {
    span = l.b.binary(Op::Subtract, span, l.b.binary(Op::Subtract, zero, span));
    scaled = l.b.select(l.eq(d.at("size"), i), span, scaled);
  }
  auto mask = l.dec(scaled);
  auto wrapped = l.b.binary(
      Op::BitOr, l.b.binary(Op::BitAnd, d.at("address"), l.b.unary(Op::BitNot, mask, bits)),
      l.b.binary(Op::BitAnd, next, mask));
  return l.b.select(l.eq(d.at("burst"), 0), address,
                    l.b.select(l.eq(d.at("burst"), 2), wrapped, next));
}

// RESP to the internal result: OKAY success, DECERR network miss, anything
// else a target error. EXOKAY succeeds only for an exclusive burst (lock)
// passed to the target; to a normal burst it is a protocol error. With a 3-bit
// response and a PRI-flow untranslated request (Issue L A13.6.4), TRANSFAULT
// (3'b101) maps to internal code 4; otherwise it becomes SLVERR.
ValueId result(Logic &l, ValueId response, ValueId fault,
               std::optional<ValueId> lock = std::nullopt, unsigned result_bits = 2,
               std::optional<ValueId> pri = std::nullopt, bool allow_prefetch = false,
               bool allow_okaydirty = false, bool allow_defer = false) {
  const auto fallback = [&] {
    ValueId code = pri ? l.b.select(l.both(*pri, l.eq(response, 5)),
                                    l.b.constant(result_bits, result_translation_fault),
                                    l.b.constant(result_bits, result_target_error))
                       : l.b.constant(result_bits, result_target_error);
    if (result_bits == 3 && l.width(response) == 3) {
      if (allow_prefetch)
        code = l.b.select(l.eq(response, 4), l.b.constant(result_bits, result_prefetched), code);
      if (allow_okaydirty)
        code = l.b.select(l.eq(response, 6), l.b.constant(result_bits, result_okaydirty), code);
      if (allow_defer) {
        code = l.b.select(l.eq(response, 4), l.b.constant(result_bits, result_defer), code);
        code = l.b.select(l.eq(response, 7), l.b.constant(result_bits, result_unsupported), code);
      }
    }
    return code;
  };
  if (!lock)
    return l.b.select(
        fault, l.b.constant(result_bits, 2),
        l.b.select(l.eq(response, 3), l.b.constant(result_bits, 1),
                   l.b.select(l.eq(response, 0), l.b.constant(result_bits, 0), fallback())));
  const auto success = l.either(l.eq(response, 0), l.both(*lock, l.eq(response, 1)));
  return l.b.select(fault, l.b.constant(result_bits, 2),
                    l.b.select(l.eq(response, 3), l.b.constant(result_bits, 1),
                               l.b.select(success, l.b.constant(result_bits, 0), fallback())));
}
// The target's EXOKAY to an exclusive burst passed to it.
ValueId exclusive_success(Logic &l, ValueId response, ValueId fault, ValueId lock) {
  return l.both(lock, l.both(l.eq(response, 1), l.inv(fault)));
}

// A combined B or the first part uses its live result alone. A saved part
// contributes with the same precedence as the other packet result merges.
ValueId merge_write_result(Logic &l, ValueId live, ValueId saved, ValueId has_saved) {
  if (l.width(live) != 2)
    return l.pick(has_saved, piece_count::merge(l, saved, live), live);
  // A two-bit target result is success, network_miss or target_error.
  const auto miss = l.either(l.b.slice(live, 0, 1), l.both(has_saved, l.b.slice(saved, 0, 1)));
  const auto failed = l.either(l.b.slice(live, 1, 1), l.both(has_saved, l.b.slice(saved, 1, 1)));
  return l.b.concat(l.both(failed, l.inv(miss)), miss);
}

// The lowest index whose condition holds (index 0 when none does).
ValueId first_of(Logic &l, const std::vector<ValueId> &conditions, unsigned width) {
  auto value = l.b.constant(width, 0);
  for (auto k = static_cast<unsigned>(conditions.size()); k-- > 0;)
    value = l.b.select(conditions[k], l.b.constant(width, k), value);
  return value;
}
// The first index whose condition holds in ring order from start (start when none does).
ValueId first_from(Logic &l, const std::vector<ValueId> &conditions, ValueId start,
                   unsigned width) {
  const auto n = static_cast<unsigned>(conditions.size());
  std::vector<ValueId> by_start;
  for (unsigned s = 0; s < n; ++s) {
    auto value = l.b.constant(width, s);
    for (unsigned j = n; j-- > 0;)
      value = l.b.select(conditions[(s + j) % n], l.b.constant(width, (s + j) % n), value);
    by_start.push_back(value);
  }
  auto value = by_start.front();
  for (unsigned s = 1; s < n; ++s)
    value = l.b.select(l.eq(start, s), by_start[s], value);
  return value;
}
ValueId any_of(Logic &l, const std::vector<ValueId> &conditions) {
  return std::accumulate(conditions.begin(), conditions.end(), l.bit(0),
                         [&](ValueId value, ValueId c) { return l.either(value, c); });
}
// Field k of a slot table selected by index.
ValueId pick(Logic &l, const std::vector<ValueId> &values, ValueId index) {
  auto value = values.front();
  for (unsigned k = 1; k < values.size(); ++k)
    value = l.b.select(l.eq(index, k), values[k], value);
  return value;
}

using beat_stage::Stage;
using beat_stage::stage;
using beat_stage::stage_field;
using beat_stage::staged;

struct WriteSlot {
  ValueId valid, local, bad, ahead, source, id, address, size, code, lock, tag, user;
  // Network monitor: the failed exclusive flag, the range fields, and dataless write clear flags.
  ValueId excluded, length, burst, no_clear, line_clear;
  // Multi-flow v3/v4 translation target: whether the write needs translation (flow 0).
  ValueId untranslated;
  // 3-bit response target with MMUFLOW: whether the write is an untranslated PRI request.
  ValueId pri;
  // Two-part write response merge (Axi4OutletProfile::two_part_b): 0 none, 1 Completion seen,
  // 2 Match Fail or Persist seen, 3 Match Pass seen; Completion sidebands saved when Completion
  // arrives before Match or Persist; expect_persist/expect_match/b_ready for out-of-order parts.
  ValueId b_part, b_user, b_trace, b_excl, expect_persist, expect_match, b_ready;
  // Native atomic: returns R data and owns read slot r_slot.
  ValueId atomic_ret, atomic_r_slot;
};

// The AXI5 attributes that a target's ports read (axi5_ports.hpp), in their order: a descriptor
// keeps them as its axi5 field.
static Axi5Attributes axi5_target_fields(const Axi4OutletProfile &p) {
  auto used = p.axi5_attributes;
  const auto &ports = p.axi5_ports;
  used.nsaid = ports.nsaid ? used.nsaid : 0;
  used.pbha = ports.pbha ? used.pbha : 0;
  used.subsystem_id = ports.subsystem_id ? used.subsystem_id : 0;
  used.mpam = ports.mpam ? used.mpam : 0;
  used.trace = ports.trace ? used.trace : 0;
  used.mmu_valid = ports.mmu_valid ? used.mmu_valid : 0;
  used.mmu_secsid = ports.mmu_secsid ? used.mmu_secsid : 0;
  used.mmu_sid = ports.mmu_sid ? used.mmu_sid : 0;
  used.mmu_ssid = ports.mmu_ssid ? used.mmu_ssid : 0;
  used.mmu_flow = (ports.mmu_atst || ports.mmu_flow) ? used.mmu_flow : 0;
  used.cmo_type = ports.write_cmo ? used.cmo_type : 0;
  used.stash_nid = ports.stash_nid ? used.stash_nid : 0;
  used.stash_lpid = ports.stash_lpid ? used.stash_lpid : 0;
  used.cmo = (ports.read_cmo || ports.deallocation || ports.shareable_cache) ? used.cmo : 0;
  used.domain = ports.domain ? used.domain : 0;
  used.snoop =
      (ports.write_snoop && (ports.domain || ports.any_extended_write_op())) ? used.snoop : 0;
  return used;
}

// The outlet engine for K = max_outstanding bursts in flight, reads and writes sharing one pool of
// K entries from a burst's head until its last response word leaves. Writes: the main entry (the
// AW stage) sends AW and every beat enters the one-entry W stage, each beat with its WLAST and drop
// flag; a head's AW and first beat enter apart. One burst keeps the main entry until its B leaves.
// With several, the main burst moves to one of K write slots once AW is accepted and its last beat
// taken; a slot keeps the response fields, the local code and the count of older writes of its
// target ID in flight (ahead), and completes on the B of its target ID, or locally, with ahead
// zero. Reads: a ring of K descriptors taken in order while at most one waits for its AR; AR
// issues in ring order, R fills the oldest issued entry of its RID (with one burst, the only
// entry) through the two-entry R stage, whose beats carry their entry, and a rejected entry
// streams its local beats once every older read is received (also in the cycle it is passed
// over).
struct EngineLowering {
  EngineLowering(const Axi4OutletProfile &p, unsigned address_bits, unsigned sizes);

  logic::Logic l;
  const Axi4OutletProfile &p;
  const unsigned address_bits, sizes;
  const unsigned depth;
  const bool several;
  // Several bursts use the joined response stage. One burst keeps the ordinary outlet and adds
  // only segment detection: no second read can interleave with it (Axi4OutletProfile::interleave).
  const bool ilv, segment;
  // Behind a target merge without segments R beats wait in one entry; RREADY is its room.
  const bool single_entry;
  // Two-part write response merge active on this target's write channel.
  const bool two_part;
  // Target port has MTE signals (MTE_Support != None), standard MTE BTAGMATCH, or Persist BPERSIST.
  const bool target_mte, target_mte_std, target_persist;
  const std::uint64_t address_space;
  const unsigned index_bits, count_bits, sources;
  const bool network;
  // Target mode: AxLOCK carries lock and EXOKAY answers it.
  const bool passthrough;
  // Target mode with owner flags: an exclusive access takes them as its sequence ID.
  const bool owned;
  // Several bursts in flight and target mode answer a request of a source outside id_sources
  // locally.
  const bool indexed;
  const bool atomic_native;
  const unsigned target_id_bits, flow_bits, timeout;
  const ValueId zero, one;
  // Any channel can fail the target until common reset. With on_expiry: report the
  // failed target absorbs every response.
  const ValueId failed;
  const bool report_only, write_timer;
  const ValueId silent;
  ValueId b_wait = zero, b_blocked = zero;
  const bool windowed;
  BurstProfile profile;
  // The in-flight pool shared by both directions: pool counts admitted bursts (heads) minus those
  // whose last response word left (a B pop or the last popped R beat). A head of either direction
  // enters while the pool is below K. Behind a target merge the two request faces may both offer
  // a head; the older takes the last free entry (the network delivers one packet at a time): a
  // read that waited while no write head did (read_first), else an offered write head.
  // With separate read and write paths both faces may offer a head at any time: with one entry
  // free they take it by turns (write_turn: the write's turn, set as a read enters, cleared as a
  // write head enters; a read first after reset).
  const unsigned pool_bits, ahead_bits;
  const ValueId pool, cap, pool_free, read_first;
  ValueId pool_w, write_turn = zero, pool_r{};
  // With several bursts an entry returns to the pool in the cycle after its last response word
  // left (a read's, a write's); empty counts those releases as done.
  const ValueId read_release, write_release, pool_empty;

  ValueId in(const std::string &face, const std::string &field, unsigned width) {
    return l.in(face, field, width);
  }
  void out(const std::string &face, const std::string &field, ValueId value) {
    l.out(face, field, value);
  }
  ValueId active(ValueId value) { return l.both(l.reset, value); }
  // Holds a port value from the cycle before expiry on.
  ValueId frozen(const std::string &name, ValueId value) {
    return l.b.select(failed, l.latch(name, value, l.inv(failed)), value);
  }
  bool dynamic_translation() const {
    return p.translation_target && p.axi5_ports.mmu_valid && p.axi5_attributes.mmu_valid;
  }
  bool tracks_pri() const {
    return p.result_bits == 3 && (p.bresp_bits == 3 || p.rresp_bits == 3) &&
           p.axi5_ports.mmu_flow && p.axi5_attributes.mmu_flow;
  }
  std::optional<ValueId> pri_desc(const Fields &d) {
    if (!tracks_pri())
      return std::nullopt;
    const auto used = axi5_used();
    const auto is_pri = l.eq(l.b.slice(d.at("axi5"), used.mmu_flow_offset(), 2), mmu_flow_pri);
    if (!p.axi5_ports.mmu_valid || p.axi5_ports.mmu_always_valid)
      return is_pri;
    if (!used.mmu_valid)
      return zero;
    return l.both(is_pri, l.b.slice(d.at("axi5"), used.mmu_valid_offset(), 1));
  }
  std::optional<ValueId> untranslated_req(const Fields &f) {
    if (!p.translation_target)
      return std::nullopt;
    if (dynamic_translation())
      return l.b.slice(
          f.at("user"),
          p.user_bits - p.axi5_attributes.bits() + p.axi5_attributes.mmu_valid_offset(), 1);
    return one;
  }
  std::optional<ValueId> untranslated_desc(const Fields &d) {
    if (!p.translation_target)
      return std::nullopt;
    if (dynamic_translation())
      return l.b.slice(d.at("axi5"), axi5_used().mmu_valid_offset(), 1);
    return one;
  }
  ValueId miss(ValueId address, std::optional<ValueId> untranslated = std::nullopt) {
    if (!windowed)
      return zero;
    if (untranslated && !dynamic_translation())
      return zero;
    const auto m =
        l.inv(p.stripes.empty() && p.mappings.front().size == address_space
                  ? one
                  : mapping_decode::any(l, address, address_bits, p.mappings, p.stripes));
    return untranslated ? l.both(l.inv(*untranslated), m) : m;
  }
  Fields request(const std::string &face) {
    return l.arrive(l.face(face, burst_request_fields(p.data_bits, profile, p.source_bits)));
  }
  // Fold the constant part of a transaction word to the sequence width.
  static std::uint64_t fold_slices(std::uint64_t route, unsigned width) {
    const auto mask = (std::uint64_t{1} << width) - 1;
    std::uint64_t folded = 0;
    for (; route; route >>= width)
      folded ^= route & mask;
    return folded;
  }
  ValueId fold_pair(ValueId a, ValueId c, unsigned width) {
    return l.both(l.either(a, c), l.b.unary(Op::BitNot, l.both(a, c), width));
  }
  // XOR the placed AxID slices with the folded route class and direction.
  ValueId fold_id(ValueId source, std::optional<ValueId> id, unsigned direction, unsigned width) {
    auto constant = l.b.constant(width, 0);
    for (unsigned k = sources; k-- > 0;) {
      const auto &entry = p.id_route->sources[k];
      // The source field's direction is 0 for a write, the route word's 1.
      const std::uint64_t written = entry.direction && direction == 0 ? 1 : 0;
      const auto value = [&](unsigned f) {
        return l.b.constant(width, fold_slices(entry.flows[f], width) ^ written);
      };
      auto flow = value(0);
      if (id && !entry.ranges.empty()) {
        std::vector<ValueId> values;
        for (unsigned f = 0; f < entry.flows.size(); ++f)
          values.push_back(value(f));
        flow = class_value(l.b, *id, entry.ranges, values);
      }
      constant =
          !p.source_bits
              ? flow
              : l.b.select(l.b.binary(Op::Equal, source,
                                      l.b.constant(p.source_bits, 2 * p.id_sources[k] + direction)),
                           flow, constant);
    }
    if (!id)
      return constant;
    const auto below = p.id_route->direction_bits;
    const auto placed = below ? l.b.concat(*id, l.b.constant(below, 0)) : *id;
    auto folded = constant;
    for (unsigned at = 0; at < p.id_bits + below; at += width)
      folded = fold_pair(
          folded, l.fit(l.b.slice(placed, at, std::min(width, p.id_bits + below - at)), width),
          width);
    return folded;
  }
  // The key of a request: a constant index by source and route class, below AxID.
  std::optional<ValueId> route_class_index(ValueId source, std::optional<ValueId> id,
                                           unsigned direction) {
    const auto flow_index_bits = p.id_key.index_bits;
    if (!flow_index_bits)
      return std::nullopt;
    std::optional<ValueId> index;
    for (unsigned k = 0; k < sources; ++k) {
      const auto &entry = p.id_key.sources[k];
      const auto value = [&](unsigned f) { return l.b.constant(flow_index_bits, entry.flows[f]); };
      auto flow = value(0);
      if (id && !entry.ranges.empty()) {
        std::vector<ValueId> values;
        for (unsigned f = 0; f < entry.flows.size(); ++f)
          values.push_back(value(f));
        flow = class_value(l.b, *id, entry.ranges, values);
      }
      if (p.source_bits)
        flow = l.b.select(l.eq(source, 2 * p.id_sources[k] + direction), flow,
                          l.b.constant(flow_index_bits, 0));
      index = index ? l.either(*index, flow) : flow;
    }
    return index;
  }
  std::optional<ValueId> id_key(ValueId source, std::optional<ValueId> id, unsigned direction,
                                unsigned width) {
    const auto id_bits = p.id_key.id_bits.value_or(std::min(p.id_bits, width));
    const auto index = route_class_index(source, id, direction);
    if (!id_bits)
      return index;
    const auto low = l.fit(*id, id_bits);
    return index ? l.b.concat(low, *index) : low;
  }
  // The owner flags of an exclusive access with the target's monitor, the first in the lowest bit.
  ValueId owner_flags(ValueId user) {
    const auto &flags = p.exclusive_target.id_flags;
    return std::accumulate(
        flags.begin() + 1, flags.end(), l.b.slice(user, flags.front(), 1),
        [&](ValueId low, unsigned flag) { return l.b.concat(l.b.slice(user, flag, 1), low); });
  }
  // Decode flow from address prefixes. The last mapping supplies the default flow.
  ValueId field_flow(ValueId address) {
    if (!p.stripes.empty())
      return mapping_decode::flow(l, address, address_bits, p.mappings, p.stripes, flow_bits);
    const auto fallback = p.mappings.back().flow;
    auto flow = l.b.constant(flow_bits, fallback);
    for (const auto &mapping : p.mappings)
      if (mapping.flow != fallback)
        flow = l.b.select(l.within(address, mapping.base, mapping.base + mapping.size),
                          l.b.constant(flow_bits, mapping.flow), flow);
    return flow;
  }
  // Compose the value used for response matching. The outlet keeps the flow above the sequence.
  ValueId target_id(ValueId source, std::optional<ValueId> id, unsigned direction, ValueId address,
                    std::optional<std::pair<ValueId, ValueId>> owner,
                    std::optional<ValueId> untranslated = std::nullopt) {
    const auto width = target_id_bits - flow_bits;
    std::optional<ValueId> sequence;
    if (width) {
      if (p.id_route) {
        auto folded = fold_id(source, id, direction, width);
        if (!p.id_route->target_paths.empty()) {
          auto number = l.b.constant(width, fold_slices(p.id_route->target_paths.front(), width));
          for (unsigned g = 1; g < p.id_route->target_paths.size(); ++g) {
            auto flow =
                mapping_decode::flow(l, address, address_bits, p.mappings, p.stripes, flow_bits);
            if (untranslated)
              flow = dynamic_translation() ? l.pick(*untranslated, l.b.constant(flow_bits, 0), flow)
                                           : l.b.constant(flow_bits, 0);
            number = l.b.select(
                l.eq(flow, g), l.b.constant(width, fold_slices(p.id_route->target_paths[g], width)),
                number);
          }
          folded = fold_pair(folded, number, width);
        }
        sequence = folded;
      } else {
        // The port carries the key in field order.
        const auto key = id_key(source, id, direction, width);
        sequence = key ? l.fit(*key, width) : l.b.constant(width, 0);
      }
      if (owner) {
        if (!p.exclusive_ids.sources.empty() && !p.exclusive_ids.shared) {
          const auto key =
              exclusive_sequence(l, p.exclusive_ids, source, id, owner->second, direction, width);
          sequence = l.pick(owner->first, key, *sequence);
        } else {
          // The first owner flag occupies the top bit on every port.
          const auto low_first = l.fit(owner_flags(owner->second), width);
          auto flags = l.b.slice(low_first, 0, 1);
          for (unsigned k = 1; k < width; ++k)
            flags = l.b.concat(flags, l.b.slice(low_first, k, 1));
          sequence = l.b.select(owner->first, flags, *sequence);
        }
      }
    }
    if (!flow_bits)
      return sequence.value_or(zero);
    auto flow = p.id_route || !width ? mapping_decode::flow(l, address, address_bits, p.mappings,
                                                            p.stripes, flow_bits)
                                     : field_flow(address);
    if (untranslated)
      flow = dynamic_translation() ? l.pick(*untranslated, l.b.constant(flow_bits, 0), flow)
                                   : l.b.constant(flow_bits, 0);
    return sequence ? l.b.concat(flow, *sequence) : flow;
  }
  // The port carries the flow number in its lowest bits.
  ValueId id_to_port(ValueId id) {
    const auto sequence = target_id_bits - flow_bits;
    if (!flow_bits || !sequence)
      return id;
    return l.b.concat(l.b.slice(id, 0, sequence), l.b.slice(id, sequence, flow_bits));
  }
  ValueId id_from_port(ValueId port) {
    const auto sequence = target_id_bits - flow_bits;
    if (!flow_bits || !sequence)
      return port;
    return l.b.concat(l.b.slice(port, 0, flow_bits), l.b.slice(port, flow_bits, sequence));
  }
  // Whether a head meets an earlier access of its source and AxID with either one exclusive.
  ValueId owner_order(const Fields &earlier, ValueId earlier_lock, const Fields &arriving) {
    auto same = l.either(earlier_lock, arriving.at("lock"));
    if (p.source_bits)
      same = l.both(same, l.b.binary(Op::Equal, earlier.at("source"), arriving.at("source")));
    if (p.id_bits)
      same = l.both(same, l.b.binary(Op::Equal, earlier.at("id"), arriving.at("id")));
    return same;
  }
  // Whether a read and a write have one initiator and one AxID. The low bit of a source number
  // is the direction.
  ValueId same_initiator(const Fields &a, const Fields &b) {
    auto same = one;
    if (p.source_bits > 1)
      same = l.same(l.b.slice(a.at("source"), 1, p.source_bits - 1),
                    l.b.slice(b.at("source"), 1, p.source_bits - 1));
    if (p.id_bits)
      same = l.both(same, l.same(a.at("id"), b.at("id")));
    return same;
  }
  // The target ID of a descriptor (no source field without sources).
  ValueId descriptor_id(const Fields &d, unsigned direction) {
    if (d.contains("target_id"))
      return d.at("target_id");
    const auto tr = d.contains("axi5") ? untranslated_desc(d) : untranslated_req(d);
    return target_id(
        d.contains("source") ? d.at("source") : zero,
        p.id_bits ? std::optional{d.at("id")} : std::nullopt, direction, d.at("address"),
        owned ? std::optional{std::pair{d.at("lock"), d.at("user")}} : std::nullopt, tr);
  }
  ValueId write_slot_id(const WriteSlot &slot) {
    const auto tr = !p.translation_target                ? std::nullopt
                    : dynamic_translation() && flow_bits ? std::optional{slot.untranslated}
                                                         : std::optional{one};
    return target_id(slot.source, p.id_bits ? std::optional{slot.id} : std::nullopt, 0,
                     slot.address,
                     owned ? std::optional{std::pair{slot.lock, slot.user}} : std::nullopt, tr);
  }
  // A request from a source outside id_sources has no target ID: it is an
  // error request answered locally with SLVERR, never aliased to source 0.
  ValueId unknown_source(ValueId source, unsigned direction) {
    const auto known = std::accumulate(
        p.id_sources.begin(), p.id_sources.end(), zero, [&](ValueId any, unsigned si) {
          return l.either(
              any, l.b.binary(Op::Equal, source, l.b.constant(p.source_bits, 2 * si + direction)));
        });
    return l.inv(known);
  }
  ValueId localized(ValueId address) {
    return !windowed ? address
                     : mapping_decode::local(l, address, address_bits, p.mappings, p.stripes);
  }
  Axi5Attributes axi5_used() const { return axi5_target_fields(p); }
  // IHI 0033C, table 3-7: Device (HPROT[3] low) is System, otherwise
  // HPROT[6] selects Outer Shareable or Non-shareable. AxCACHE[1] is HPROT[3].
  ValueId request_domain(const Fields &f, unsigned at, unsigned direction) {
    const auto cache = f.at("cache");
    const auto device = l.inv(l.b.slice(cache, 1, 1));
    const auto shared = l.b.slice(f.at("user"), p.ahb5_shareable_offset, 1);
    const auto ahb_domain = l.b.concat(l.either(device, shared), device);
    if (p.ahb5_domain_sources.size() == p.id_sources.size())
      return ahb_domain;
    const auto ahb_source =
        std::accumulate(p.ahb5_domain_sources.begin(), p.ahb5_domain_sources.end(), zero,
                        [&](ValueId found, unsigned si) {
                          return l.either(found, l.eq(f.at("source"), 2 * si + direction));
                        });
    const auto other = p.axi5_attributes.domain
                           ? l.b.slice(f.at("user"), at, p.axi5_attributes.domain)
                           : shareable::default_domain(l, cache);
    return l.b.select(ahb_source, ahb_domain, other);
  }
  // A shareable exclusive can use a network monitor. A target monitor would
  // require AxLOCK on a shareable transfer, which the target bus cannot carry.
  ValueId domain_reject(const Fields &f, ValueId rejected) {
    return passthrough && !p.ahb5_domain_sources.empty()
               ? l.either(rejected, l.both(f.at("lock"), shareable::shareable(l, f.at("domain"))))
               : rejected;
  }
  // A request packet's axi5 field: the attributes of its user field that the ports read. A
  // descriptor keeps it in place of the whole user field, and the domain and snoop fields apart.
  void axi5_field(Fields &f, unsigned direction) {
    const auto &all = p.axi5_attributes;
    const auto used = axi5_used();
    if (!used.bits() && p.ahb5_domain_sources.empty())
      return;
    std::optional<ValueId> word;
    unsigned at = p.user_bits - all.bits();
    for (const auto &[bits, kept] : {std::pair{all.nsaid, used.nsaid},
                                     {all.pbha, used.pbha},
                                     {all.subsystem_id, used.subsystem_id},
                                     {all.mpam, used.mpam},
                                     {all.trace, used.trace},
                                     {all.mmu_valid, used.mmu_valid},
                                     {all.mmu_secsid, used.mmu_secsid},
                                     {all.mmu_sid, used.mmu_sid},
                                     {all.mmu_ssid, used.mmu_ssid},
                                     {all.mmu_flow, used.mmu_flow}}) {
      if (kept) {
        const auto slice = l.b.slice(f.at("user"), at, bits);
        word = word ? l.b.concat(slice, *word) : slice;
      }
      at += bits;
    }
    if (word)
      f["axi5"] = *word;
    for (const auto &[name, bits, kept] :
         {std::tuple{"cmo_type", all.cmo_type, used.cmo_type},
          std::tuple{"stash_nid", all.stash_nid, used.stash_nid},
          std::tuple{"stash_lpid", all.stash_lpid, used.stash_lpid}}) {
      if (kept && direction == 0)
        f[name] = l.b.slice(f.at("user"), at, bits);
      at += bits;
    }
    if (used.cmo && direction == 1)
      f["cmo"] = l.b.slice(f.at("user"), at, all.cmo);
    at += all.cmo;
    if (!p.ahb5_domain_sources.empty())
      f["domain"] = request_domain(f, at, direction);
    else if (used.domain)
      f["domain"] = l.b.slice(f.at("user"), at, all.domain);
    if (used.snoop && direction == 0)
      f["snoop"] = l.b.slice(f.at("user"), at + all.domain, all.snoop);
  }
  // Half the container bytes of an atomic request: ((len[3:0] + 1) << size) >> 1 (values 1..16).
  ValueId atomic_half(const Fields &d) {
    const auto beats = l.plus(l.zext(l.fit(d.at("length"), 4), 6), l.num(6, 1));
    const auto total = l.shl(beats, d.at("size"), std::min(sizes - 1, 5U));
    return l.b.slice(total, 1, 5);
  }
  // Map internal 6-bit Weft atomic code back to AXI5 AWATOP[5:0].
  ValueId code_to_awatop_value(ValueId code) {
    const auto op4 = l.b.slice(code, 2, 4);
    const auto be = l.b.slice(code, 1, 1);
    const auto ret = l.b.slice(code, 0, 1);
    const auto cls = l.b.select(ret, l.num(2, 2), l.num(2, 1));
    std::vector<ValueId> arms;
    arms.reserve(16);
    for (unsigned op = 0; op < 16; ++op) {
      const auto kind = static_cast<AtomicOp>(op);
      if (const auto sub = atomic_op_to_awatop_subop(kind))
        arms.push_back(l.b.concat(l.b.concat(cls, be), l.num(3, *sub)));
      else if (kind == AtomicOp::Swap)
        arms.push_back(l.num(atomic_code_bits, 0x30U));
      else if (kind == AtomicOp::CompareLow || kind == AtomicOp::CompareHigh)
        arms.push_back(l.num(atomic_code_bits, 0x31U));
      else
        arms.push_back(l.num(atomic_code_bits, 0));
    }
    return l.by_index(op4, arms);
  }
  // Whether this outlet can receive any dataless write opcode over Weft.
  bool has_dataless_write() const {
    return p.axi5_ports.has_dataless_write() && axi5_used().snoop > 1;
  }
  // Dataless write opcodes. When include_translation is false, exclude translation stash opcodes
  // so only line-sized dataless writes regenerate a 64-byte line envelope on AW.
  ValueId write_is_dataless(ValueId snoop, bool include_translation = true) {
    if (!has_dataless_write())
      return zero;
    ValueId res = zero;
    if (p.axi5_ports.write_cmo)
      res = l.either(res, shareable::eq_op(l, snoop, write_op_cmo));
    if (p.axi5_ports.stash_basic || p.axi5_ports.stash_full) {
      res = l.either(res, shareable::eq_op(l, snoop, write_op_stash_once_shared));
      res = l.either(res, shareable::eq_op(l, snoop, write_op_stash_once_unique));
    }
    if (p.axi5_ports.prefetch)
      res = l.either(res, shareable::eq_op(l, snoop, write_op_prefetch));
    if (p.axi5_ports.write_zero)
      res = l.either(res, shareable::eq_op(l, snoop, write_op_write_zero));
    if (p.axi5_ports.invalidate_hint)
      res = l.either(res, shareable::eq_op(l, snoop, write_op_invalidate_hint));
    if (include_translation) {
      if (p.axi5_ports.has_stash_translation())
        res = l.either(res, shareable::eq_op(l, snoop, write_op_stash_translation));
      if (p.axi5_ports.unstash_translation)
        res = l.either(res, shareable::eq_op(l, snoop, write_op_unstash_translation));
    }
    return res;
  }
  // Dataless hints and CMOs clear no exclusive reservation; WriteZero clears its cache line.
  ValueId write_no_clear(ValueId snoop) {
    if (!has_dataless_write())
      return zero;
    auto dl = write_is_dataless(snoop);
    if (p.axi5_ports.write_zero)
      dl = l.both(dl, l.inv(shareable::eq_op(l, snoop, write_op_write_zero)));
    return dl;
  }
  ValueId write_is_cmo_op(ValueId snoop) {
    auto hit = shareable::eq_op(l, snoop, write_op_cmo);
    if (p.axi5_ports.write_plus_cmo)
      hit = l.either(hit, l.either(shareable::eq_op(l, snoop, write_op_write_ptl_cmo),
                                   shareable::eq_op(l, snoop, write_op_write_full_cmo)));
    return hit;
  }
  // The AxSNOOP bits of a write packet on a target that takes the snoop field: WriteUniqueFull
  // only when the packet, as it leaves, still holds the whole cache line, else zero
  // (WriteUniquePtl in the Shareable domain). The shape comes from the port values.
  ValueId write_opcode(const Fields &d, const std::map<std::string, ValueId> &sent) {
    const unsigned bits = p.axi5_ports.write_snoop_bits();
    if (!axi5_used().snoop)
      return l.num(bits, 0);
    // A packet of a line keeps its alignment (a mapping is whole pages or a naturally aligned
    // sub-page), so a packet split from the line fails on its length.
    const auto full = shareable::line_shape(l, sent.at("len"), sent.at("size"), p.data_bits / 8);
    if (axi5_used().snoop == 1) {
      auto enable = l.both(d.at("snoop"), full);
      if (atomic_native)
        enable = l.both(enable, l.eq(d.at("atomic"), 0));
      return l.b.concat(l.num(bits - 1, 0), enable);
    }
    const auto snoop = d.at("snoop");
    const bool has_stash = p.axi5_ports.stash_basic || p.axi5_ports.stash_full;
    auto is_wuf = shareable::eq_op(l, snoop, write_op_unique_full);
    if (!has_stash)
      is_wuf = l.either(is_wuf, shareable::eq_op(l, snoop, write_op_unique_full_stash));
    if (!p.axi5_ports.shareable_cache)
      is_wuf = l.either(is_wuf, shareable::eq_op(l, snoop, write_op_write_back_full));
    auto enable = p.axi5_ports.domain ? l.both(is_wuf, full) : zero;
    if (atomic_native)
      enable = l.both(enable, l.eq(d.at("atomic"), 0));
    auto code = l.b.concat(l.num(bits - 1, 0), enable);
    if (p.axi5_ports.write_cmo)
      code = l.pick(shareable::eq_op(l, snoop, write_op_cmo),
                    l.num(bits, write_op_to_awsnoop(write_op_cmo)), code);
    if (p.axi5_ports.write_plus_cmo) {
      code = l.pick(shareable::eq_op(l, snoop, write_op_write_ptl_cmo),
                    l.num(bits, write_op_to_awsnoop(write_op_write_ptl_cmo)), code);
      code = l.pick(shareable::eq_op(l, snoop, write_op_write_full_cmo),
                    l.pick(full, l.num(bits, write_op_to_awsnoop(write_op_write_full_cmo)),
                           l.num(bits, write_op_to_awsnoop(write_op_write_ptl_cmo))),
                    code);
    }
    if (has_stash) {
      code = l.pick(shareable::eq_op(l, snoop, write_op_stash_once_shared),
                    l.num(bits, write_op_to_awsnoop(write_op_stash_once_shared)), code);
      code = l.pick(shareable::eq_op(l, snoop, write_op_stash_once_unique),
                    l.num(bits, write_op_to_awsnoop(write_op_stash_once_unique)), code);
      code = l.pick(shareable::eq_op(l, snoop, write_op_unique_ptl_stash),
                    l.num(bits, write_op_to_awsnoop(write_op_unique_ptl_stash)), code);
      code = l.pick(shareable::eq_op(l, snoop, write_op_unique_full_stash),
                    l.pick(full, l.num(bits, write_op_to_awsnoop(write_op_unique_full_stash)),
                           l.num(bits, write_op_to_awsnoop(write_op_unique_ptl_stash))),
                    code);
    }
    if (p.axi5_ports.prefetch)
      code = l.pick(shareable::eq_op(l, snoop, write_op_prefetch),
                    l.num(bits, write_op_to_awsnoop(write_op_prefetch)), code);
    if (p.axi5_ports.write_zero)
      code = l.pick(shareable::eq_op(l, snoop, write_op_write_zero),
                    l.num(bits, write_op_to_awsnoop(write_op_write_zero)), code);
    if (p.axi5_ports.invalidate_hint)
      code = l.pick(shareable::eq_op(l, snoop, write_op_invalidate_hint),
                    l.num(bits, write_op_to_awsnoop(write_op_invalidate_hint)), code);
    if (p.axi5_ports.write_no_snoop_full || p.axi5_ports.shareable_cache)
      code = l.pick(
          shareable::eq_op(l, snoop, write_op_no_snoop_full),
          l.pick(full, l.num(bits, write_op_to_awsnoop(write_op_no_snoop_full)), l.num(bits, 0)),
          code);
    if (p.axi5_ports.write_deferrable)
      code = l.pick(shareable::eq_op(l, snoop, write_op_deferrable),
                    l.num(bits, write_op_to_awsnoop(write_op_deferrable)), code);
    if (p.axi5_ports.has_stash_translation())
      code = l.pick(shareable::eq_op(l, snoop, write_op_stash_translation),
                    l.num(bits, write_op_to_awsnoop(write_op_stash_translation)), code);
    if (p.axi5_ports.unstash_translation)
      code = l.pick(shareable::eq_op(l, snoop, write_op_unstash_translation),
                    l.num(bits, write_op_to_awsnoop(write_op_unstash_translation)), code);
    if (p.axi5_ports.shareable_cache) {
      code = l.pick(
          shareable::eq_op(l, snoop, write_op_write_back_full),
          l.pick(full, l.num(bits, write_op_to_awsnoop(write_op_write_back_full)), l.num(bits, 0)),
          code);
      code = l.pick(
          shareable::eq_op(l, snoop, write_op_write_evict_full),
          l.pick(full, l.num(bits, write_op_to_awsnoop(write_op_write_evict_full)), l.num(bits, 0)),
          code);
    }
    return code;
  }
  // ARSNOOP for a read packet: two-bit CMO uses cmo_opcode verbatim; wider read_op fields
  // decode each enabled read opcode explicitly so unsupported opcodes fall back to ReadOnce (0).
  ValueId read_opcode(const Fields &d) {
    if (!d.contains("cmo"))
      return l.num(4, 0);
    const auto code = d.at("cmo");
    if (p.axi5_attributes.cmo <= 2)
      return shareable::cmo_opcode(l, code);
    ValueId snoop = l.num(4, 0);
    const auto add = [&](const std::uint8_t op) {
      snoop = l.pick(shareable::eq_op(l, code, op), l.num(4, read_op_to_arsnoop(op)), snoop);
    };
    if (p.axi5_ports.read_cmo) {
      add(read_op_clean_shared);
      add(read_op_clean_invalid);
      add(read_op_make_invalid);
      if (p.axi5_ports.persist_cmo)
        add(read_op_clean_shared_persist);
    }
    if (p.axi5_ports.deallocation) {
      add(read_op_once_clean_invalid);
      add(read_op_once_make_invalid);
    }
    if (p.axi5_ports.shareable_cache) {
      add(read_op_read_shared);
      add(read_op_read_clean);
    }
    return snoop;
  }
  Fields address_signals(const std::string &prefix, const Fields &d, std::optional<ValueId> held) {
    const auto &ports = p.axi5_ports;
    std::vector<std::pair<std::string, std::string>> signals{
        {"addr", "address"}, {"len", "length"}, {"size", "size"}, {"burst", "burst"}};
    if (ports.cache)
      signals.emplace_back("cache", "cache");
    if (ports.prot)
      signals.emplace_back("prot", "protection");
    Fields sent;
    for (const auto &[signal, field] : signals) {
      auto value = d.at(field == "address" && p.start_address ? "start_address" : field);
      if (field == "address" && p.align_wrap && prefix == "ar")
        value = l.b.select(aligning(d), d.at("address"), value);
      // Absent attributes take the conventional AMBA mapping.
      if (const auto map = p.attributes.value_or(TargetAttributes::amba());
          field == "cache" || field == "protection") {
        const auto write = l.b.constant(1, prefix == "aw" ? 1 : 0);
        value = field == "cache"
                    ? map_attributes(l, prefix == "aw" ? map.write_cache : map.read_cache,
                                     d.at("cache"), d.at("protection"), write)
                    : map_attributes(l, map.prot, d.at("cache"), d.at("protection"), write);
      }
      if (field == "cache" && passthrough)
        value = exclusive_target_cache(l, p.axi3, d.at("lock"), d.at("cache"), value);
      if (field == "address" && windowed) {
        if (const auto tr = untranslated_desc(d)) {
          if (dynamic_translation())
            value = l.pick(*tr, value,
                           mapping_decode::local(l, value, address_bits, p.mappings, p.stripes));
        } else {
          value = mapping_decode::local(l, value, address_bits, p.mappings, p.stripes);
        }
      }
      if (atomic_native && prefix == "aw") {
        const auto is_cmp_hi =
            l.eq(l.b.slice(d.at("atomic"), 2, 4), static_cast<unsigned>(AtomicOp::CompareHigh));
        if (field == "address")
          value = l.pick(is_cmp_hi, l.either(value, l.zext(atomic_half(d), l.width(value))), value);
        else if (field == "burst")
          value = l.pick(is_cmp_hi, l.num(2, 2), value);
      }
      const auto apply_line_envelope = [&](ValueId cond) {
        const unsigned bytes = p.data_bits / 8;
        if (field == "address")
          value = l.pick(cond, shareable::line_base(l, value), value);
        else if (field == "length")
          value = l.pick(cond, l.num(l.width(value), shareable::line_length(bytes)), value);
        else if (field == "size")
          value = l.pick(cond, l.num(3, shareable::line_size(bytes)), value);
        else if (field == "burst")
          value = l.pick(cond, l.num(2, 1), value);
        else if (field == "cache")
          value = l.pick(cond, d.at("cache"), value);
      };
      if (d.contains("cmo")) {
        const auto cmo = p.axi5_attributes.cmo <= 2 ? l.inv(l.eq(d.at("cmo"), 0))
                                                    : shareable::is_read_cmo(l, d.at("cmo"));
        apply_line_envelope(cmo);
      }
      if (prefix == "aw" && has_dataless_write() && d.contains("snoop"))
        apply_line_envelope(write_is_dataless(d.at("snoop"), false));
      if (field == "address" && p.address_bits < address_bits)
        value = l.b.slice(value, 0, p.address_bits);
      if (held)
        value = frozen("timeout." + prefix + signal, value);
      if (field == "length")
        value = l.fit(value, p.axi_len_bits.value_or(p.packet_len_bits));
      out("axi", prefix + signal, value);
      sent[signal] = value;
    }
    return sent;
  }
  // With a timer, a failed target sees the frozen channel: held reports an
  // address still waiting for its ready from before expiry.
  void address_face(const std::string &prefix, const Fields &d, ValueId valid, ValueId id,
                    std::optional<ValueId> held) {
    out("axi", prefix + "valid", held ? l.b.select(failed, *held, active(valid)) : active(valid));
    const auto &ports = p.axi5_ports;
    const auto sent = address_signals(prefix, d, held);
    const auto freeze = [&](const std::string &signal, ValueId value) {
      return held ? frozen("timeout." + prefix + signal, value) : value;
    };
    // AxPRIV, AxINST and AxPAS of an AXI5 target without AxPROT take the mapped protection bits 0,
    // 2 and 1 (IHI 0022 Issue L, A4.5.1).
    std::optional<ValueId> protection;
    if (!ports.prot && (ports.priv_inst || ports.pas)) {
      const auto map = p.attributes.value_or(TargetAttributes::amba());
      protection =
          freeze("protection", map_attributes(l, map.prot, d.at("cache"), d.at("protection"),
                                              l.b.constant(1, prefix == "aw" ? 1 : 0)));
      if (ports.priv_inst) {
        out("axi", prefix + "priv", l.b.slice(*protection, 0, 1));
        out("axi", prefix + "inst", l.b.slice(*protection, 2, 1));
      }
      if (ports.pas)
        out("axi", prefix + "pas", l.b.slice(*protection, 1, 1));
    }
    // The target sees a Non-secure request when its AxPROT[1] or AxPAS is 1. Without either port
    // it sees no Non-secure request. Only an NSAID port reads it.
    std::optional<ValueId> nonsecure;
    if (ports.nsaid && axi5_used().nsaid && (ports.prot || ports.pas))
      nonsecure = l.b.slice(ports.prot ? sent.at("prot") : *protection, 1, 1);
    // AxREGION from the mapping that holds the packet: a packet never crosses a mapping edge.
    if (p.region_port) {
      auto region =
          !windowed ? l.num(4, 0)
                    : mapping_decode::region(l, d.at(p.start_address ? "start_address" : "address"),
                                             address_bits, p.mappings, p.stripes);
      if (const auto tr = untranslated_desc(d))
        region = dynamic_translation() ? l.pick(*tr, l.num(4, 0), region) : l.num(4, 0);
      out("axi", prefix + "region", freeze("region", region));
    }
    // AxQOS from the scheduling level of the packet (Axi4OutletProfile::axqos_levels).
    if (!p.axqos_levels.empty()) {
      std::vector<ValueId> arms;
      std::ranges::transform(p.axqos_levels, std::back_inserter(arms),
                             [&](unsigned v) { return l.num(4, v); });
      out("axi", prefix + "qos",
          freeze("qos", p.level_bits ? l.by_index(d.at("level"), arms) : arms.front()));
    }
    const auto used = axi5_used();
    axi5::target_attributes(l, used, ports, 0, d.contains("axi5") ? d.at("axi5") : zero,
                            d.at("protection"), nonsecure,
                            [&](const std::string &signal, ValueId value) {
                              out("axi", prefix + signal, freeze(signal, value));
                            });
    // AxDOMAIN from the request, or from its AxCACHE without the domain field (docs/ace5-lite.md).
    if (ports.domain) {
      auto domain =
          d.contains("domain") ? d.at("domain") : shareable::default_domain(l, d.at("cache"));
      // A CMO without a domain field comes from a source without AxDOMAIN.
      if (d.contains("cmo") && !p.axi5_attributes.domain)
        domain = l.pick(p.axi5_attributes.cmo <= 2 ? l.eq(d.at("cmo"), 0)
                                                   : l.inv(shareable::is_read_cmo(l, d.at("cmo"))),
                        domain, l.num(2, 0));
      if (prefix == "aw" && d.contains("snoop") && !p.axi5_attributes.domain) {
        auto nsh_op = has_dataless_write() ? write_is_dataless(d.at("snoop"), false) : zero;
        if (has_dataless_write() && ports.write_zero)
          nsh_op = l.both(nsh_op, l.inv(shareable::eq_op(l, d.at("snoop"), write_op_write_zero)));
        if (ports.write_plus_cmo)
          nsh_op = l.either(nsh_op,
                            l.either(shareable::eq_op(l, d.at("snoop"), write_op_write_ptl_cmo),
                                     shareable::eq_op(l, d.at("snoop"), write_op_write_full_cmo)));
        if (has_dataless_write() || ports.write_plus_cmo)
          domain = l.pick(nsh_op, l.num(2, 0), domain);
      }
      out("axi", prefix + "domain", freeze("domain", domain));
    }
    if (prefix == "aw" ? ports.write_snoop : ports.read_snoop) {
      const auto opcode = prefix == "aw" ? write_opcode(d, sent) : read_opcode(d);
      out("axi", prefix + "snoop",
          prefix == "aw" || d.contains("cmo") ? freeze("snoop", opcode) : opcode);
    }
    if (prefix == "aw" && ports.atomic) {
      const auto awatop =
          atomic_native ? code_to_awatop_value(d.at("atomic")) : l.num(atomic_code_bits, 0);
      out("axi", "awatop", freeze("atop", awatop));
    }
    if (prefix == "aw" && ports.write_cmo) {
      ValueId awcmo = l.num(2, 0);
      if (d.contains("cmo_type") && d.contains("snoop"))
        awcmo = l.pick(write_is_cmo_op(d.at("snoop")), d.at("cmo_type"), awcmo);
      out("axi", "awcmo", freeze("cmo", awcmo));
    }
    if (prefix == "aw" && (ports.stash_nid || ports.stash_lpid)) {
      ValueId is_stash = zero;
      if (d.contains("snoop") && ports.stash_full) {
        const auto snoop = d.at("snoop");
        is_stash = l.any(std::array{shareable::eq_op(l, snoop, write_op_unique_ptl_stash),
                                    shareable::eq_op(l, snoop, write_op_unique_full_stash),
                                    shareable::eq_op(l, snoop, write_op_stash_once_shared),
                                    shareable::eq_op(l, snoop, write_op_stash_once_unique)});
      }
      if (ports.stash_nid) {
        const auto active_nid =
            d.contains("stash_nid") ? l.both(is_stash, l.b.slice(d.at("stash_nid"), 11, 1)) : zero;
        const auto nid_val =
            d.contains("stash_nid")
                ? l.pick(active_nid, l.b.slice(d.at("stash_nid"), 0, 11), l.num(11, 0))
                : l.num(11, 0);
        out("axi", "awstashnid", freeze("stashnid", nid_val));
        out("axi", "awstashniden", freeze("stashniden", active_nid));
      }
      if (ports.stash_lpid) {
        const auto active_lpid =
            d.contains("stash_lpid") ? l.both(is_stash, l.b.slice(d.at("stash_lpid"), 5, 1)) : zero;
        const auto lpid_val =
            d.contains("stash_lpid")
                ? l.pick(active_lpid, l.b.slice(d.at("stash_lpid"), 0, 5), l.num(5, 0))
                : l.num(5, 0);
        out("axi", "awstashlpid", freeze("stashlpid", lpid_val));
        out("axi", "awstashlpiden", freeze("stashlpiden", active_lpid));
      }
    }
    // The network keeps its own echoes, so a target sees AxLOOP zero. With MTE, AxIDUNQ is 1 for
    // tagged operations and 0 for Invalid (IHI 0022 Issue L A12.2.4).
    if (target_mte) {
      ValueId axtagop = l.num(2, 0);
      if (p.memory_tags) {
        const auto op = d.at("tag_op");
        axtagop = prefix == "aw"
                      ? l.pick(l.eq(op, tag_op_transfer), l.num(2, 1),
                               l.pick(l.eq(op, tag_op_update), l.num(2, 2),
                                      l.pick(l.eq(op, tag_op_match), l.num(2, 3), l.num(2, 0))))
                      : l.pick(l.eq(op, tag_op_transfer), l.num(2, 1),
                               l.pick(l.eq(op, tag_op_fetch), l.num(2, 3), l.num(2, 0)));
      }
      out("axi", prefix + "tagop", freeze("tagop", axtagop));
    }
    if (p.echo.unique) {
      const bool mte_idunq = target_mte && p.memory_tags;
      const bool aw_unique_op = prefix == "aw" && d.contains("snoop") &&
                                (ports.prefetch || ports.write_zero || ports.invalidate_hint ||
                                 ports.write_deferrable || ports.unstash_translation);
      ValueId idunq = mte_idunq ? l.inv(l.eq(d.at("tag_op"), tag_op_none)) : zero;
      if (aw_unique_op) {
        const auto snoop = d.at("snoop");
        if (ports.prefetch)
          idunq = l.either(idunq, shareable::eq_op(l, snoop, write_op_prefetch));
        if (ports.write_zero)
          idunq = l.either(idunq, shareable::eq_op(l, snoop, write_op_write_zero));
        if (ports.invalidate_hint)
          idunq = l.either(idunq, shareable::eq_op(l, snoop, write_op_invalidate_hint));
        if (ports.write_deferrable)
          idunq = l.either(idunq, shareable::eq_op(l, snoop, write_op_deferrable));
        if (ports.unstash_translation)
          idunq = l.either(idunq, shareable::eq_op(l, snoop, write_op_unstash_translation));
      }
      out("axi", prefix + "idunq", mte_idunq || aw_unique_op ? freeze("idunq", idunq) : zero);
    }
    if (const auto loop = p.echo.loop(prefix == "aw"))
      out("axi", prefix + "loop", l.num(loop, 0));
    const auto lock = passthrough ? freeze("lock", d.at("lock")) : zero;
    out("axi", prefix + "lock", p.axi3 ? l.b.concat(zero, lock) : lock);
    if (!p.user.empty()) {
      // A network without user flags carries no user field: the list holds constants only.
      const auto flags = p.user_bits ? std::optional{d.at("user")} : std::nullopt;
      const auto user = map_attributes(l, p.user, d.at("cache"), d.at("protection"),
                                       l.b.constant(1, prefix == "aw" ? 1 : 0), flags);
      out("axi", prefix + "user", held ? frozen("timeout." + prefix + "user", user) : user);
    }
    if (target_id_bits)
      out("axi", prefix + "id", id_to_port(held ? frozen("timeout." + prefix + "id", id) : id));
  }
  void response_face(const std::string &face, const Fields &d, ValueId full, ValueId address,
                     ValueId code, ValueId first, ValueId last, ValueId data,
                     ValueId exclusive_okay, std::optional<ValueId> user,
                     std::optional<ValueId> data_groups = std::nullopt,
                     std::optional<ValueId> tag_match_val = std::nullopt,
                     std::optional<ValueId> granules_val = std::nullopt) {
    out(face, "valid", active(full));
    out(face, "address", address);
    out(face, "result", code);
    if (p.exclusive)
      out(face, "exclusive_okay", exclusive_okay);
    if (p.tag_match)
      out(face, "tag_match", tag_match_val.value_or(l.num(2, tag_match_none)));
    if (p.response_user_bits)
      out(face, "user", user.value_or(l.b.constant(p.response_user_bits, 0)));
    const auto beat_count = l.pow2(d.at("size"), burst_count_bits(p.data_bits), sizes - 1);
    // A packet's one word stays one fragment on every link.
    out(face, "count",
        p.failure_classes && face == "rrsp"
            ? l.b.select(local_error_on, l.b.constant(burst_count_bits(p.data_bits), 4), beat_count)
            : beat_count);
    out(face, "error", p.decode_flag && face == "rrsp" ? local_error_on : zero);
    out(face, "first", first);
    out(face, "last", last);
    out(face, "data", data);
    if (p.data_user_bits_per_byte)
      out(face, "data_user",
          data_groups.value_or(l.num(p.data_bits / 8 * p.data_user_bits_per_byte, 0)));
    if (p.memory_tags)
      out(face, "granules",
          granules_val.value_or(l.num(tag_granules_width(p.data_bits / 8, true), 0)));
    if (p.tag_bits)
      out(face, "tag", d.at("tag"));
    if (p.id_bits)
      out(face, "id", d.at("id"));
    if (p.source_bits)
      out(face, "source", d.at("source"));
  }
  // Only a local miss that never issued AR may replace its beats with a length word.
  // Native target responses always keep their own result and carry no descriptor mark.
  void local_error_states() {
    local_error_on = p.failure_classes ? l.state("r.local_error", 1) : zero;
  }
  ValueId local_error_word() {
    return p.failure_classes
               ? l.both(recv_rejecting, l.both(recv_miss, l.inv(l.eq(recv.at("length"), 0))))
               : zero;
  }
  void local_error_load(ValueId kept, const Stage &stage) {
    if (!p.failure_classes)
      return;
    if (single_entry) {
      l.b.update(local_error_on, l.b.select(kept, local_error_now, local_error_on));
      return;
    }
    const auto spare = l.state("r.spare_local_error", 1);
    l.b.update(spare, l.b.select(stage.to_spare, local_error_now, spare));
    l.b.update(local_error_on,
               l.b.select(l.either(stage.to_main, stage.shift),
                          l.b.select(rspare, spare, local_error_now), local_error_on));
  }
  void local_error_face(const Fields &d, ValueId &code, ValueId &data, ValueId &first,
                        ValueId &address) {
    if (!p.failure_classes)
      return;
    code = l.b.select(local_error_on, l.b.constant(p.result_bits, p.decode_flag ? 1 : 3), code);
    data =
        l.b.select(local_error_on, decode_packet::word_data(l, d.at("length"), p.data_bits), data);
    first = l.b.select(local_error_on, one, first);
    address = l.b.select(local_error_on, d.at("address"), address);
  }
  // The target's BUSER or RUSER as the response user field, zero where a beat or B did not come
  // from the target; none without the field or the port.
  std::optional<ValueId> target_user(const char *signal, ValueId taken) {
    if (!p.response_user_bits || !p.response_user_port_bits)
      return std::nullopt;
    const auto port = std::string_view(signal) == "ruser" && p.data_ports.user
                          ? l.b.slice(ruser_in(), 0, p.response_user_port_bits)
                          : in("axi", signal, p.response_user_port_bits);
    return l.b.select(taken, l.fit(port, p.response_user_bits),
                      l.b.constant(p.response_user_bits, 0));
  }
  // BTRACE of an AXI5 target: the trace bit of the B's byte groups where the outlet carries them.
  bool btrace_carried() const {
    return p.carry_groups && p.byte_groups.trace && p.data_ports.trace;
  }
  std::optional<ValueId> btrace_port;
  std::optional<ValueId> target_btrace(ValueId taken) {
    if (!btrace_carried())
      return std::nullopt;
    return l.b.select(taken, *btrace_port, zero);
  }
  // The B's byte groups: each group's trace bit is BTRACE.
  std::optional<ValueId> b_groups(std::optional<ValueId> trace) {
    if (!trace)
      return std::nullopt;
    const auto &g = p.byte_groups;
    return groups::flags(l, *trace, p.data_bits / 8, g.bits(), g.trace_bit());
  }
  std::optional<ValueId> bstored_trace;
  // RIDUNQ and RLOOP of an AXI5 target: the network returns its own echoes.
  void echo_inputs() {
    if (p.echo.unique)
      in("axi", "ridunq", 1);
    if (p.echo.read_loop)
      in("axi", "rloop", p.echo.read_loop);
  }
  // RUSER of an AXI5 target with data user bits: the response user port bits low, the data part
  // above them (IHI 0022 Issue L A12.5.3).
  std::optional<ValueId> ruser_port;
  ValueId ruser_in() {
    if (!ruser_port)
      ruser_port = in("axi", "ruser", p.response_user_port_bits + p.data_ports.user);
    return *ruser_port;
  }
  ValueId read_payload(ValueId ok) {
    if (!recv.contains("cmo"))
      return ok;
    return p.axi5_attributes.cmo <= 2
               ? l.both(ok, l.eq(recv.at("cmo"), 0))
               : l.both(ok, l.inv(shareable::is_read_cmo(l, recv.at("cmo"))));
  }
  ValueId read_data_ok(ValueId rresp, ValueId rfault) {
    if (p.rresp_bits == 3 && (p.axi5_ports.prefetch || p.axi5_ports.shareable_cache)) {
      auto ok =
          l.either(l.eq(rresp, 0), passthrough ? l.both(recv.at("lock"), l.eq(rresp, 1)) : zero);
      if (p.axi5_ports.prefetch)
        ok = l.either(ok, l.eq(rresp, 4));
      if (p.axi5_ports.shareable_cache)
        ok = l.either(ok, l.eq(rresp, 6));
      return l.both(l.inv(recv_miss), l.both(l.inv(rfault), ok));
    }
    return l.both(l.inv(recv_miss),
                  l.both(l.inv(rfault),
                         l.either(l.eq(rresp, 0),
                                  passthrough ? l.both(recv.at("lock"), l.eq(rresp, 1)) : zero)));
  }
  // The byte groups of the arriving R beat (byte_groups.hpp) from the data part of RUSER, RPOISON
  // and RTRACE, zero on a failed beat (ok clear); none unless the outlet carries them. The
  // ports exist whenever the target declares them.
  std::optional<ValueId> read_groups(ValueId ok) {
    const unsigned bytes = p.data_bits / 8;
    std::optional<ValueId> user, poison, trace;
    if (p.data_ports.user)
      user = l.b.slice(ruser_in(), p.response_user_port_bits, p.data_ports.user);
    if (p.data_ports.poison)
      poison = in("axi", "rpoison", (bytes + 7) / 8);
    if (p.data_ports.trace)
      trace = in("axi", "rtrace", 1);
    if (!p.carry_groups)
      return std::nullopt;
    // A CMO completion has no data sidebands, but RTRACE still marks the transfer.
    if (recv.contains("cmo") && (user || poison)) {
      const auto data = read_payload(l.bit(1));
      if (user)
        user = l.pick(data, *user, l.num(l.width(*user), 0));
      if (poison)
        poison = l.pick(data, *poison, l.num(l.width(*poison), 0));
    }
    const auto &g = p.byte_groups;
    const auto groups = groups::compose(
        l, g, bytes, g.user ? user : std::nullopt, g.poison ? poison : std::nullopt,
        g.trace ? trace : std::nullopt, l.b.unary(Op::BitNot, l.num(bytes, 0), bytes));
    return l.b.select(ok, groups, l.num(bytes * g.bits(), 0));
  }
  // WUSER, WPOISON and WTRACE of the W beat from its byte groups, each byte's group counted only
  // where its strobe is set; zero without groups.
  void write_group_outputs(std::optional<ValueId> held, ValueId strobes) {
    const unsigned bytes = p.data_bits / 8;
    const auto &g = p.byte_groups;
    std::optional<ValueId> groups;
    if (held)
      groups = l.both(*held, groups::gather(l, strobe_lanes(l.b, strobes, bytes), bytes, g.bits()));
    if (p.data_ports.user)
      out("axi", "wuser",
          groups && g.user ? groups::part(l, *groups, bytes, g.bits(), 0, g.user)
                           : l.num(p.data_ports.user, 0));
    if (p.data_ports.poison)
      out("axi", "wpoison",
          groups && g.poison ? groups::granules(l, *groups, bytes, g.bits(), g.poison_bit())
                             : l.num((bytes + 7) / 8, 0));
    if (p.data_ports.trace)
      out("axi", "wtrace",
          groups && g.trace ? groups::any_bit(l, *groups, bytes, g.bits(), g.trace_bit()) : zero);
  }
  // Upstream packing gives multi-word WRAP reads a full-word SIZE and preserves the raw start.
  // A narrow WRAP that passes through unchanged needs no saved-word replay.
  ValueId aligning(const Fields &d) {
    if (!p.align_wrap)
      return zero;
    const unsigned lw = static_cast<unsigned>(std::bit_width(p.data_bits / 8)) - 1;
    auto aligned = l.both(l.both(l.eq(d.at("burst"), 2), l.inv(l.eq(d.at("length"), 0))),
                          l.inv(l.eq(l.b.slice(d.at("start_address"), 0, lw), 0)));
    return l.both(aligned, l.eq(d.at("size"), lw));
  }
  // Timeout error responses keep the container's replay shape, including a saved start word.
  // A decode miss uses its length descriptor instead of replaying a data word.
  ValueId completion_alignment() {
    return l.both(aligning(recv),
                  l.either(l.inv(recv_rejecting), l.both(failed, l.inv(recv_miss))));
  }
  // The port inputs, taken from the handshakes that already read them.
  ValueId operand(ValueId value) { return l.b.ir.values.at(value.index).operands.at(1); }

  // A field of the main entry, loaded by the head.
  void entry_field(ValueId main, ValueId value) { l.b.update(main, l.b.select(head, value, main)); }

  // Write-side handles handed between the write phases; the read side and the
  // pool epilogue read some of them. Phase-assigned handles start at {}.
  Fields w;
  ValueId wb{}, wf{}, wd{}, wp{}, reject{}, bad{}, remaining{}, bf{};
  ValueId collecting{}, wr_ready{}, take_w{}, head{}, head_beat{}, head_pending{}, head_in{};
  // The first beat of a head word enters before its head.
  ValueId first_in{};
  ValueId w_load{}, w_room{}, admit{}, main_beat{}, in_last{};
  // The write a B completed in the previous cycle (owner_order).
  ValueId owner_gone{}, gone_lock{};
  Fields gone;
  ValueId aw_fire{}, push{}, drop{}, beat{}, aw_id{}, wlast{}, wdrop{}, wvalid{}, w_fire{};
  ValueId beat_error{};
  ValueId head_reject{}, head_missed{};
  ValueId failing{}, seen{}, missed_w{}, excluded{}, bdone{}, wsilent{};
  std::vector<std::string> descriptor;
  Fields issue_inputs;
  Fields aw;
  std::vector<WriteSlot> ws;
  std::vector<ValueId> free_slot;
  std::optional<ExclusiveMonitor> monitor;
  std::optional<ExclusiveReaders> readers;
  // Read-side handles the pool epilogue reads.
  Fields r;
  ValueId rr_ready{}, take_r{}, pop{}, read_claim{};
  // Each descriptor owns a replay slot until its last response leaves.
  ValueId align_word(const std::string &name, ValueId value, ValueId save, ValueId into,
                     ValueId from) {
    if (name.find("address") != std::string::npos)
      value = l.global(value);
    std::vector<ValueId> words;
    for (unsigned k = 0; k < depth; ++k)
      words.push_back(l.latch("r.slot" + std::to_string(k) + ".saved_" + name, value,
                              l.both(save, l.eq(into, k))));
    return pick(l, words, from);
  }
  ValueId align_save{}, align_into{};
  void align_valid() {
    if (!p.align_wrap)
      return;
    for (unsigned k = 0; k < depth; ++k) {
      const auto valid = l.state("r.slot" + std::to_string(k) + ".saved_valid", 1);
      const auto done = l.both(pop, l.eq(several ? rout : zero, k));
      const auto save = l.both(align_save, l.eq(align_into, k));
      l.b.update(valid, l.b.select(done, zero, l.b.select(save, one, valid)));
    }
  }

  // Read-side handles handed between the read phases.
  std::vector<Fields> rs;
  std::vector<ValueId> rejects, misses;
  ValueId count{}, pending{}, qhead{}, qtail{}, qissue{}, rf{}, rk{}, ra{}, rspare{};
  ValueId qrecv{}, received{}, recv_miss{}, recv_rejecting{}, rmiss{}, rreject{};
  bool issue_built = false;
  ValueId arvalid{}, ar_fire{}, held_ar{}, issue_ready{};
  ValueId skip{}, issued{}, rpush{}, rlast{}, current{}, rpop{}, rexclusive{};
  ValueId stored_result{}, stored_data{}, stored_first{}, stored_last{}, stored_addr{};
  ValueId response_offered{}, response_cut{}, block_count{};
  // A tagged length word belongs only to a locally rejected miss.
  ValueId local_error_on{}, local_error_now{}, aw_shown{};
  std::optional<ValueId> stored_user, bstored_user, stored_groups, stored_granules;
  ValueId complete{};
  Fields front, recv;
  // Several bursts: per entry allocated (valid), passed to the target or over (issued) and
  // received in full (received); the entry receiving a burst, the entry selected for this cycle's
  // beat and whether it streams local beats.
  std::vector<ValueId> rvalid, rissued, rdone;
  // Read slot states that the write side makes first (shared exclusive IDs, several slots).
  std::vector<Fields> reader_slots;
  ValueId rcur{}, rsel{}, rlocal{}, rout{};
  // WRAP read alignment: the held answer is the next main entry load (purging).
  ValueId purging{};
  // The write slot fields echoed on the B: the AxID and the response steering tag.
  std::vector<std::pair<std::string, ValueId WriteSlot::*>> echoed_slot_fields() const {
    std::vector<std::pair<std::string, ValueId WriteSlot::*>> out;
    for (const auto &[name, member, bits] : {std::tuple{"id", &WriteSlot::id, p.id_bits},
                                             std::tuple{"tag", &WriteSlot::tag, p.tag_bits}})
      if (bits)
        out.emplace_back(name, member);
    return out;
  }
  Fields select_fields(ValueId index) {
    Fields d;
    for (const auto &name : descriptor) {
      std::vector<ValueId> values;
      std::ranges::transform(rs, std::back_inserter(values),
                             [&](const Fields &s) { return s.at(name); });
      d[name] = pick(l, values, index);
    }
    return d;
  }

  // Interleave mode: a backward pipe's full flag, the word pushed into it now and that word's
  // fields; the joined stage's registers (full, holding a B, the last flag) and its events.
  struct Offer {
    ValueId full{}, push{};
    Fields live;
    // A direct outlet's local answer to a write head it takes now: pushed, it is offered from the
    // pipe in the next cycle, so no answer leaves in the cycle its request enters.
    std::optional<ValueId> wait{};
    // The word the pipe offers at once: the push, unless it waits.
    ValueId through(logic::Logic &g) const { return wait ? g.both(push, g.inv(*wait)) : push; }
    // The push apart from answers decided by the request now (a refused head).
    std::optional<ValueId> settled{};
  };
  Offer boffer, roffer;
  ValueId jfull{}, jwrite{}, jlast{}, b_held{}, bsilent_done{};
  struct ResponseJoin {
    bool hold{};
    ValueId read, phase{}, mid{};
    std::optional<ValueId> index;
  };
  ResponseJoin choose_response(const Fields &word, ValueId read_valid, ValueId write_valid);
  void advance_response(const ResponseJoin &join, ValueId last, ValueId write_valid, ValueId taken,
                        ValueId room);
  std::vector<ValueId> rbeat; // each read entry's beats received
  // Interleave mode with several bursts: reads take any free entry (ralloc, the lowest) and the
  // entries' ages order them, age[i][j] (i < j) set while entry i is older than entry j.
  ValueId ralloc{};
  std::vector<std::vector<ValueId>> age;
  // Native atomic tracking: per read-slot open-R / open-B flags, main-entry R slot, B-stage R
  // slot, silent B release, and atomic write-to-read descriptor.
  std::vector<ValueId> r_atomic_r, r_atomic_b, r_free;
  ValueId r_atomic_issued{}, head_atomic_r{}, head_atomic_reject{}, aw_atomic_r_slot{};
  ValueId b_out_atomic_ret{}, b_out_r_slot{}, w_silent_atomic_ret{}, w_silent_r_slot{};
  ValueId w_tail_pending{}, w_tail_slot{};
  ValueId pair_b_rel{}, pair_r_rel{}, r_any_atomic_pop{}, r_any_atomic_sil{};
  Fields w_as_r;
  ValueId oldest_of(const std::vector<ValueId> &set);
  ValueId beat_address(const Fields &d, ValueId index);
  void join_states();
  void read_receive_joined();
  void join_responses();
  void bypass_write_response();
  void read_update_joined();

  void write_accept();
  void write_reject();
  void write_data();
  void write_respond();
  // The B face of the write side: its fields, address, stored result, exclusive flag, optional
  // tag_match code, and a write-only outlet's B offered in its BREADY cycle.
  struct WriteFace {
    Fields fields;
    ValueId address{}, stored{}, exclusive{}, through{};
    std::optional<ValueId> tag_match{};
  };
  ValueId write_local_code();
  ValueId aw_expect_persist();
  void write_respond_several(ValueId bresp, ValueId bid, ValueId bcomp_in, ValueId btm_in,
                             ValueId bpersist_in, WriteFace &face);
  void write_respond_single(ValueId bresp, ValueId bid, ValueId bcomp_in, ValueId btm_in,
                            ValueId bpersist_in, WriteFace &face);
  // A B parked behind the response merger (Axi4OutletProfile::merger_hints): its flag, ID,
  // result and optional two-part registers, and the B in hand (the parked one, else the port's).
  struct ParkedB {
    ValueId parked{}, id{}, resp{}, bid{}, bresp{};
    ValueId comp{}, tagmatch{}, persist{}, bcomp{}, btagmatch{}, bpersist{};
    std::optional<ValueId> id_reg{}, resp_reg{}, comp_reg{}, tagmatch_reg{}, persist_reg{};
  };
  ParkedB park_b(ValueId bid, ValueId bresp, ValueId bcomp_in, ValueId btm_in, ValueId bpersist_in);
  // BREADY and the B taken into the stage (fire), and the B that parks in this cycle (load).
  std::pair<ValueId, ValueId> take_b(const ParkedB &b, ValueId spare, ValueId local_ahead,
                                     ValueId any_local, ValueId any_match, ValueId owed);
  std::pair<ValueId, ValueId> unaccepted_tail(ValueId alloc);
  void watchdog(ValueId rready, ValueId target_rvalid, ValueId receiving, ValueId r_owed);
  ValueId atomic_w_unaccepted(unsigned k);
  void update_atomic_pairs(ValueId r_pop_evt, ValueId r_sil_evt);
  // The BUSER of a B taken (fire), a parked one's from its register; none without the port.
  std::optional<ValueId> b_user(const ParkedB &b, ValueId fire, ValueId load);
  std::optional<ValueId> b_trace(const ParkedB &b, ValueId fire, ValueId load);
  void read_accept();
  void commit_exclusive_reader(ValueId r_fire, ValueId first, ValueId rresp, ValueId rfault);
  ValueId issue_ready_now();
  void read_issue();
  void segment_response(ValueId kept);
  void update_segment_last(const Stage &stage, ValueId moving, ValueId mload, ValueId inject);
  ValueId inside_block();
  void count_block_word(ValueId entering, ValueId last);
  struct ReadSelection {
    ValueId receiving, target_ready, r_owed;
    std::optional<ValueId> id_match;
  };
  ReadSelection select_read_burst(ValueId rid);
  void read_receive();
  void read_update();
  void count_pool();
  void build();
  Result<NodeHardware> finish();
};

EngineLowering::EngineLowering(const Axi4OutletProfile &p, unsigned address_bits, unsigned sizes)
    : p(p), address_bits(address_bits), sizes(sizes), depth(p.max_outstanding), several(depth > 1),
      ilv(p.interleave && (several || p.response_direct)), segment(p.interleave),
      single_entry(p.merged && !p.interleave), two_part(p.two_part_b && !p.read_only),
      target_mte(p.mte != Axi5Tagging::None),
      target_mte_std(p.mte == Axi5Tagging::Standard ||
                     (p.two_part_b && !(p.axi5_ports.write_cmo && p.axi5_ports.persist_cmo))),
      target_persist(p.axi5_ports.write_cmo && p.axi5_ports.persist_cmo && !p.read_only),
      address_space(std::uint64_t{1} << address_bits),
      index_bits(static_cast<unsigned>(std::bit_width(depth - 1))),
      count_bits(static_cast<unsigned>(std::bit_width(depth))),
      sources(
          static_cast<unsigned>(p.id_route ? p.id_route->sources.size() : p.id_key.sources.size())),
      network(p.exclusive_target.mode == ExclusiveAccess::Network),
      passthrough(p.exclusive_target.mode == ExclusiveAccess::Target),
      owned(passthrough && !p.exclusive_target.id_flags.empty()),
      indexed(several || passthrough ||
              (p.atomic && p.atomic_target == AtomicAccess::Target && p.source_bits != 0)),
      atomic_native(p.atomic && p.atomic_target == AtomicAccess::Target),
      target_id_bits(axi4_outlet_id_bits(p)),
      flow_bits(static_cast<unsigned>(std::bit_width(p.flows - 1))), timeout(p.timeout_cycles),
      zero(l.bind("c.zero", l.bit(0))), one(l.bind("c.one", l.bit(1))),
      failed(timeout ? l.state("timeout.failed", 1) : zero),
      report_only(timeout && !p.timeout_error_on_expiry), write_timer(timeout && !p.read_only),
      silent(report_only ? failed : zero), windowed(!p.mappings.empty() || !p.stripes.empty()),
      profile{p.id_bits, p.packet_len_bits, p.start_address, address_bits}, pool_bits(count_bits),
      ahead_bits(std::max(1U, index_bits)), pool(l.state("pool.count", pool_bits)),
      cap(l.b.constant(pool_bits, depth)), pool_free(l.below(pool, cap)),
      read_first(p.merged ? l.state("pool.read_first", 1) : zero),
      pool_w(p.separate ? zero
                        : l.bind("pool.write_ok",
                                 p.merged ? l.below(l.plus(l.fit(pool, pool_bits + 1),
                                                           l.fit(read_first, pool_bits + 1)),
                                                    l.b.constant(pool_bits + 1, depth))
                                          : pool_free)),
      read_release(several ? l.state("pool.read_release", 1) : zero),
      write_release(several ? l.state("pool.write_release", 1) : zero),
      pool_empty(
          l.bind("pool.empty", l.b.binary(Op::Equal, l.minus(pool, l.fit(read_release, pool_bits)),
                                          l.fit(write_release, pool_bits)))) {
  profile.exclusive = p.exclusive;
  profile.tag_bits = p.tag_bits;
  profile.user_bits = p.user_bits;
  profile.response_user_bits = p.response_user_bits;
  profile.data_user_bits_per_byte = p.data_user_bits_per_byte;
  profile.level_bits = p.level_bits;
  profile.result_bits = p.result_bits;
  profile.memory_tags = p.memory_tags;
  profile.tag_match = p.tag_match;
  profile.atomic = p.atomic;
  profile.pair_tag_bits = p.pair_tag_bits;
  l.block = p.arrival;
  l.block_bits = address_bits;
}

void EngineLowering::write_accept() {
  // ---------------- writes ----------------
  w = request("wreq");
  if (atomic_native) {
    for (unsigned k = 0; k < depth; ++k) {
      const auto at = "r.slot" + std::to_string(k) + ".";
      r_atomic_r.push_back(l.state(at + "atomic_r", 1));
      r_atomic_b.push_back(l.state(at + "atomic_b", 1));
    }
    if (several) {
      for (unsigned k = 0; k < depth; ++k) {
        rvalid.push_back(l.state("r.slot" + std::to_string(k) + ".valid", 1));
        r_free.push_back(l.both(l.inv(rvalid.back()), l.inv(r_atomic_b[k])));
      }
      ralloc = first_of(l, r_free, std::max(1U, index_bits));
    } else {
      ralloc = zero;
      r_atomic_issued = l.state("r.atomic_issued", 1);
    }
  }
  wb = l.state("w.busy", 1);
  wf = l.state("w.full", 1);
  wd = l.state("w.done", 1);
  wp = l.state("w.aw_pending", 1);
  reject = l.state("w.reject", 1);
  bad = l.state("w.bad", 1);
  remaining = l.state("w.remaining", p.packet_len_bits);
  // A direct or shared join only needs the spare entry when several bursts are in flight.
  bf = ilv && several && (!p.separate || p.response_direct) ? zero : l.state("w.response_full", 1);
  ws.resize(several ? depth : 0);
  for (unsigned k = 0; k < ws.size(); ++k) {
    const auto at = "w.slot" + std::to_string(k) + ".";
    ws[k].valid = l.state(at + "valid", 1);
    ws[k].local = l.state(at + "local", 1);
    ws[k].bad = l.state(at + "bad", 1);
    ws[k].ahead = l.state(at + "ahead", ahead_bits);
    ws[k].source = l.state(at + "source", p.source_bits);
    if (p.id_bits)
      ws[k].id = l.state(at + "id", p.id_bits);
    ws[k].address = l.address_state(at + "address", address_bits);
    ws[k].size = l.state(at + "size", 3);
    ws[k].code = l.state(at + "code", p.result_bits);
    ws[k].lock = passthrough || network ? l.state(at + "lock", 1) : zero;
    if (owned)
      ws[k].user = l.state(at + "user", p.user_bits);
    if (p.tag_bits)
      ws[k].tag = l.state(at + "tag", p.tag_bits);
    if (network) {
      ws[k].excluded = l.state(at + "exclusive_fail", 1);
      ws[k].length = l.state(at + "length", p.packet_len_bits);
      ws[k].burst = l.state(at + "burst", 2);
      if (has_dataless_write())
        ws[k].no_clear = l.state(at + "no_clear", 1);
      if (has_dataless_write() && p.axi5_ports.write_zero)
        ws[k].line_clear = l.state(at + "line_clear", 1);
    }
    if (dynamic_translation() && flow_bits)
      ws[k].untranslated = l.state(at + "untranslated", 1);
    if (tracks_pri())
      ws[k].pri = l.state(at + "pri", 1);
    if (two_part) {
      ws[k].b_part = l.state(at + "b_part", 2);
      if (p.response_user_bits && p.response_user_port_bits)
        ws[k].b_user = l.state(at + "b_user", p.response_user_bits);
      if (btrace_carried())
        ws[k].b_trace = l.state(at + "b_trace", 1);
      if (passthrough)
        ws[k].b_excl = l.state(at + "b_excl", 1);
      ws[k].b_ready = l.state(at + "b_ready", 1);
      if (target_persist)
        ws[k].expect_persist = l.state(at + "expect_persist", 1);
      if (target_mte_std && target_mte && p.memory_tags)
        ws[k].expect_match = l.state(at + "expect_match", 1);
    }
    if (atomic_native) {
      ws[k].atomic_ret = l.state(at + "atomic_ret", 1);
      ws[k].atomic_r_slot = l.state(at + "atomic_r_slot", std::max(1U, index_bits));
    }
  }
  std::ranges::transform(ws, std::back_inserter(free_slot),
                         [&](const WriteSlot &slot) { return l.inv(slot.valid); });
  // The main entry (w.busy, w.descriptor.*) is the AW stage: it sends AW and collects its burst's
  // beats; with several bursts the burst moves on to a write slot once its AW is accepted and its
  // last beat taken.
  collecting = l.bind("w.collecting", l.both(wb, l.inv(wd)));
  descriptor = {"address", "length", "size", "burst", "cache", "protection"};
  if (p.source_bits)
    descriptor.emplace_back("source");
  if (p.start_address)
    descriptor.emplace_back("start_address");
  if (p.id_bits)
    descriptor.emplace_back("id");
  if (passthrough || network)
    descriptor.emplace_back("lock");
  if (target_mte && p.memory_tags)
    descriptor.emplace_back("tag_op");
  if ((!p.user.empty() && p.user_bits) || (owned && several))
    descriptor.emplace_back("user");
  axi5_field(w, 0);
  for (const auto *name : {"axi5", "cmo_type", "stash_nid", "stash_lpid", "domain", "snoop"})
    if (w.contains(name))
      descriptor.emplace_back(name);
  if (p.level_bits)
    descriptor.emplace_back("level");
  // One burst keeps its target ID in its entry: no slots compare it, and its sum leaves the head's
  // path to the AW and AR ports. Several compute it per entry from the fields they keep.
  if (target_id_bits && !several) {
    w["target_id"] = descriptor_id(w, 0);
    descriptor.emplace_back("target_id");
  }
  if (p.tag_bits)
    descriptor.emplace_back("tag");
  if (atomic_native)
    descriptor.emplace_back("atomic");
  for (const auto &name : descriptor)
    aw[name] = l.state_like("w.descriptor." + name, w.at(name));
  // A packet head enters only below the pool capacity (which leaves a slot: every in-flight write
  // is in the main entry, a slot or the response stage); beats follow until the burst's last beat
  // is taken, each W entry beat with its own WLAST and drop flag. The W entry is one forward slot:
  // a beat enters while it is empty or leaves in this cycle, so the ready follows WREADY.
  wlast = l.state("w.beat_last", 1);
  wdrop = l.state("w.beat_drop", 1);
  const auto dropping = timeout ? l.either(wdrop, failed) : wdrop;
  aw_shown = wp;
  // A separate Match or Persist response keeps no order (IHI 0022 Issue L A12.2.6 and A9.8.4), so
  // only one write per target ID may wait for one: a later write that can take a separate second
  // part holds its AW until each older such write of the ID has its second part. Then every
  // separate second part has one write it can belong to.
  ValueId second_wait = zero;
  const bool holds_second = several && two_part;
  if (holds_second) {
    const auto id = target_id_bits ? descriptor_id(aw, 0) : zero;
    for (const auto &slot : ws) {
      auto expects = zero;
      if (target_mte_std && target_mte && p.memory_tags)
        expects = slot.expect_match;
      if (target_persist)
        expects = l.either(expects, slot.expect_persist);
      second_wait = l.either(
          second_wait, l.every(std::array{
                           slot.valid, target_persist ? l.inv(slot.b_ready) : one, expects,
                           l.eq(l.b.slice(slot.b_part, 1, 1), 0),
                           target_id_bits ? l.b.binary(Op::Equal, write_slot_id(slot), id) : one}));
    }
    auto takes_second = aw_expect_persist();
    if (target_mte_std && target_mte && p.memory_tags)
      takes_second = l.either(takes_second, l.eq(aw.at("tag_op"), tag_op_match));
    second_wait = l.bind("w.second_wait", l.both(takes_second, second_wait));
    aw_shown = l.both(wp, l.inv(second_wait));
  }
  // A beat already shown stays shown.
  const auto w_shown = l.state("w.fixed_shown", 1);
  wvalid = l.bind("w.valid", active(l.both(wf, l.inv(dropping))));
  const auto target_wready = in("axi", "wready", 1);
  w_fire = l.both(wvalid, target_wready);
  l.b.update(w_shown, l.both(wvalid, l.inv(w_fire)));
  beat = l.bind("w.beat", l.either(w_fire, l.both(active(wf), dropping)));
  // With several bursts the main burst moves to a slot once its AW is accepted and its last beat
  // taken, possibly in that same cycle; staged beats follow on W. The push only updates registers,
  // so no port depends on it. One burst leaves the main entry when its B leaves (below). A failed
  // target owes no AW: its burst moves on and completes locally.
  const auto target_awready = in("axi", "awready", 1);
  aw_fire = l.both(active(aw_shown), target_awready);
  // READY releases a pending obligation. Its common path needs no VALID qualifier.
  const auto aw_ready =
      holds_second ? active(l.both(target_awready, l.inv(second_wait))) : active(target_awready);
  const auto aw_owed = l.either(l.inv(wp), timeout ? l.either(aw_ready, failed) : aw_ready);
  // The pool admits a head word once; then its AW and its first beat enter apart, each when it
  // has room: the AW takes the main entry (the AW stage) once it is free or its burst moves on (all
  // its beats taken, its AW accepted); the beat takes the W entry once it has room. The word leaves
  // the network face when both are in: a beat in first waits there for its AW (w.head_beat_in,
  // later beats wait behind it), an AW in first leaves the word as its burst's first beat
  // (w.head_pending). A refused head (answered here) takes a pool entry like any other head: the
  // target never sees it.
  // An occupied slot can refill on READY or a local drop.
  // The registered slot occupancy selects immediate admission or refill.
  const auto room = l.b.select(wf, l.either(target_wready, dropping), one);
  w_room = room;
  if (!several) {
    // One burst: the pool admits a head only with the burst before it answered, so the main entry
    // and the W entry are free and the head word enters whole.
    const auto head_ok = p.admitted ? one : pool_w;
    wr_ready = active(l.both(room, l.b.select(collecting, one, head_ok)));
    out("wreq", "ready", wr_ready);
    take_w = l.bind("w.accept", l.both(w.at("valid"), wr_ready));
    head = l.bind("w.head", l.both(take_w, l.inv(collecting)));
    admit = head_beat = head;
    head_pending = zero;
    w_load = l.bind("w.load", take_w);
  } else {
    head_in = l.state("w.head_beat_in", 1);
    // With owner flags an exclusive write waits for older writes of its source and AxID, and any
    // write for the exclusive ones: they would share or lose their target ID's order.
    auto owner_wait = owned ? l.both(wb, owner_order(aw, aw.at("lock"), w)) : zero;
    if (owned)
      owner_wait = std::accumulate(
          ws.begin(), ws.end(), owner_wait, [&](ValueId any, const WriteSlot &slot) {
            return l.either(
                any, l.both(slot.valid,
                            owner_order({{"source", slot.source}, {"id", slot.id}}, slot.lock, w)));
          });
    if (owned) {
      // The access still counts in the cycle after its B completes it.
      owner_gone = l.state("w.owner_gone", 1);
      gone = {{"source", l.state("w.gone.source", p.source_bits)},
              {"id", p.id_bits ? l.state("w.gone.id", p.id_bits) : zero}};
      gone_lock = l.state("w.gone.lock", 1);
      owner_wait = l.either(owner_wait, l.both(owner_gone, owner_order(gone, gone_lock, w)));
    }
    const auto pool_head = l.both(p.admitted ? one : l.either(head_in, pool_w), l.inv(owner_wait));
    const auto moving = l.both(l.both(wb, wd), aw_owed);
    const auto head_ok = l.both(pool_head, l.b.select(wb, moving, one));
    const auto beat_room = l.both(l.both(room, l.inv(head_in)), pool_head);
    wr_ready = active(l.b.select(collecting, room, l.both(head_ok, l.either(head_in, room))));
    out("wreq", "ready", wr_ready);
    take_w = l.bind("w.accept", l.both(w.at("valid"), wr_ready));
    const auto head_word = active(l.both(w.at("valid"), l.inv(collecting)));
    head = l.bind("w.head", l.both(head_word, head_ok));
    // The pool takes the head at its first part in.
    admit = l.both(l.both(head_word, l.inv(head_in)), l.either(head_ok, beat_room));
    // The W entry takes a beat of the main burst, or a head word's beat not yet in.
    w_load = l.bind("w.load", l.either(l.both(take_w, collecting), l.both(head_word, beat_room)));
    head_beat = l.both(head, l.either(head_in, room));
    head_pending = l.state("w.head_pending", 1);
    l.b.update(head_pending, l.b.select(l.both(head, l.inv(l.either(head_in, room))), one,
                                        l.b.select(take_w, zero, head_pending)));
    first_in = l.both(head_word, beat_room);
    l.b.update(head_in, l.b.select(take_w, zero, l.b.select(first_in, one, head_in)));
  }
  // A beat after the head belongs to the main burst.
  main_beat = l.both(take_w, collecting);
  // The beat taken is its burst's last: a one-beat head, or the beat that
  // counts the remaining beats down to one (a waiting first beat counts its length).
  const auto one_beat = l.eq(w.at("length"), 0);
  const auto counted = l.eq(remaining, 1);
  in_last =
      l.bind("w.input_last",
             l.b.select(collecting, several ? l.b.select(head_pending, one_beat, counted) : counted,
                        one_beat));
  push = several
             ? l.bind("w.push",
                      active(l.both(wb, l.both(aw_owed, l.either(wd, l.both(main_beat, in_last))))))
             : zero;
  for (const auto &name : descriptor)
    entry_field(aw.at(name), w.at(name));
  if (atomic_native) {
    head_atomic_r = l.both(head, l.b.slice(w.at("atomic"), 0, 1));
    if (several)
      aw_atomic_r_slot = l.latch("w.atomic_r_slot", ralloc, head);
  }
}

void EngineLowering::write_reject() {
  auto wmiss = miss(w.at("address"), untranslated_req(w));
  auto wreject = p.read_only ? one : windowed ? l.either(w.at("error"), wmiss) : w.at("error");
  wreject = domain_reject(w, wreject);
  if (indexed)
    wreject = l.either(wreject, unknown_source(w.at("source"), 0));
  // Network monitor: an exclusive write without a matching reservation goes to the target with zero
  // WDATA and WSTRB and answers OKAY without exclusive_okay, whatever its B.
  failing = zero;
  if (network) {
    monitor.emplace(l, "exclusive",
                    monitor_profile(p.exclusive_target, address_bits, p.source_bits, p.id_bits));
    const auto region = monitor->region(localized(w.at("address")), w.at("length"), w.at("size"));
    failing = l.both(w.at("lock"),
                     l.both(l.inv(monitor->holds(monitor->key(w), region)), l.inv(wreject)));
    if (several)
      // The first beat of a write can enter before its head, and an exclusive
      // read can change the reservation between the two. The beat and the
      // head use one verdict.
      failing = l.b.select(head_in, l.latch("w.exclusive_held", failing, first_in), failing);
    failing = l.bind("w.exclusive_failing", failing);
  }
  if (p.exclusive_ids.shared) {
    readers.emplace(l, p);
    auto matches = readers->matches(w, id_to_port(descriptor_id(w, 0)));
    if (several) {
      // An exclusive read can reach the outlet before an exclusive write that
      // its initiator started first. The table then names the owner of the
      // write while the target can still hold the reservation of another
      // owner. The write fails here while that read holds a slot.
      // read_accept() takes these slot states.
      auto reading = zero;
      for (unsigned k = 0; k < depth; ++k) {
        const auto at = "r.slot" + std::to_string(k) + ".";
        if (!atomic_native)
          rvalid.push_back(l.state(at + "valid", 1));
        Fields slot{{"lock", l.state(at + "lock", 1)}};
        if (p.source_bits)
          slot["source"] = l.state(at + "source", p.source_bits);
        if (p.id_bits)
          slot["id"] = l.state(at + "id", p.id_bits);
        reading =
            l.either(reading, l.both(l.both(rvalid[k], slot.at("lock")), same_initiator(slot, w)));
        reader_slots.push_back(std::move(slot));
      }
      matches = l.both(matches, l.inv(reading));
    }
    failing = l.both(w.at("lock"), l.both(l.inv(matches), l.inv(wreject)));
    if (several)
      // The first beat of a write can enter before its head, and the read can
      // leave its slot between the two. The beat and the head use one verdict.
      failing = l.b.select(head_in, l.latch("w.exclusive_held", failing, first_in), failing);
    wreject = l.either(wreject, failing);
  }
  // A write timer exists only where writes reach the target. The monitor
  // sees a write whether or not the target has failed.
  seen = wreject;
  head_reject = wreject;
  head_missed = l.either(wmiss, w.at("error"));
  if (write_timer)
    wreject = l.either(wreject, failed);
  if (atomic_native)
    head_atomic_reject = wreject;
  missed_w = zero;
  if (windowed) {
    missed_w = l.state("w.miss", 1);
    entry_field(missed_w, l.either(wmiss, w.at("error")));
  }
  excluded = (network || readers) ? l.latch("w.exclusive_fail", failing, head) : zero;
  // A field of the main entry: the head loads it, beats may update it in place.
  const auto entry = [&](ValueId main, ValueId head_value, ValueId now) {
    l.b.update(main, l.b.select(head, head_value, now));
  };
  beat_error = w.at("error");
  entry(reject, wreject, reject);
  // done: the burst's last beat is taken.
  entry(wd, l.both(in_last, head_beat), l.b.select(main_beat, in_last, wd));
  // AW pending: an accepted burst owes AW.
  entry(wp, l.inv(wreject), l.both(wp, l.inv(aw_fire)));
  entry(bad, beat_error, l.either(bad, l.both(main_beat, beat_error)));
  // The beats of a rejected burst drain locally, and so do those of a failed target.
  // A dataless write sends AW and no W beats, so its single network fragment drains locally.
  drop = has_dataless_write()
             ? l.b.select(collecting, l.either(reject, write_is_dataless(aw.at("snoop"))),
                          l.either(wreject, write_is_dataless(w.at("snoop"))))
             : l.b.select(collecting, reject, wreject);
  // remaining: beats still to take after the head's beat.
  l.b.update(remaining,
             l.b.select(several ? l.either(head, l.both(take_w, head_pending)) : head,
                        w.at("length"),
                        l.b.select(several ? main_beat : take_w, l.dec(remaining), remaining)));
}

void EngineLowering::write_data() {
  l.b.update(wf, l.b.select(w_load, one, l.b.select(beat, zero, wf)));
  // An error beat carries no strobes, and neither does a beat of a failing exclusive write; its
  // data is cleared as well. After expiry the W payload stays with the beat left waiting.
  const auto void_beat =
      network ? l.either(beat_error, l.b.select(collecting, excluded, failing)) : beat_error;
  const auto hold = write_timer ? std::optional{failed} : std::nullopt;
  auto load = hold ? l.both(w_load, l.inv(*hold)) : w_load;
  // The entry loads whenever it has room; its content matters only while it holds a beat.
  if (p.early_data && !hold)
    load = w_room;
  auto wdata =
      l.latch("w.data", l.b.select(void_beat, l.b.constant(p.data_bits, 0), w.at("data")), load);
  auto strobes = l.b.select(void_beat, l.b.constant(p.data_bits / 8, 0), w.at("be"));
  auto wstrb = l.latch("w.strobes", strobes, load);
  std::optional<ValueId> wgroups;
  if (p.carry_groups)
    wgroups = l.latch("w.data_user",
                      l.b.select(void_beat, l.num(p.data_bits / 8 * p.data_user_bits_per_byte, 0),
                                 w.at("data_user")),
                      load);
  std::optional<ValueId> wgranules;
  if (target_mte && p.memory_tags)
    wgranules = l.latch("w.granules",
                        l.b.select(void_beat, l.num(tag_granules_width(p.data_bits / 8, false), 0),
                                   w.at("granules")),
                        load);
  l.b.update(wlast, l.b.select(w_load, in_last, wlast));
  l.b.update(wdrop, l.b.select(load, drop, wdrop));
  aw_id = target_id_bits ? descriptor_id(aw, 0) : zero;
  ValueId held_aw = zero, held_w = zero;
  if (write_timer) {
    held_aw = l.state("timeout.awvalid", 1);
    held_w = l.state("timeout.wvalid", 1);
  }
  address_face("aw", aw, aw_shown, aw_id, write_timer ? std::optional{held_aw} : std::nullopt);
  out("axi", "wvalid", write_timer ? l.b.select(failed, held_w, wvalid) : wvalid);
  out("axi", "wdata", wdata);
  out("axi", "wstrb", wstrb);
  if (target_mte) {
    const unsigned gcount = tag_granule_count(p.data_bits / 8);
    if (wgranules) {
      std::optional<ValueId> wtag, wtagupdate;
      for (unsigned g = 0; g < gcount; ++g) {
        const auto nibble = l.b.slice(*wgranules, g * 5, 4);
        const auto upd = l.b.slice(*wgranules, g * 5 + 4, 1);
        wtag = wtag ? l.b.concat(nibble, *wtag) : nibble;
        wtagupdate = wtagupdate ? l.b.concat(upd, *wtagupdate) : upd;
      }
      out("axi", "wtag", *wtag);
      out("axi", "wtagupdate", *wtagupdate);
    } else {
      out("axi", "wtag", l.num(gcount * 4, 0));
      out("axi", "wtagupdate", l.num(gcount, 0));
    }
  }
  out("axi", "wlast", write_timer ? frozen("timeout.wlast", wlast) : wlast);
  if (p.axi3 && target_id_bits) {
    // With one burst the W entry beat belongs to the main entry, so WID is its AWID; with several
    // the beat keeps the ID of its burst: the head's own, else the main entry's.
    auto wid = aw_id;
    if (several)
      wid =
          l.latch("w.id", l.b.select(collecting, descriptor_id(aw, 0), descriptor_id(w, 0)), load);
    out("axi", "wid", id_to_port(write_timer ? frozen("timeout.wid", wid) : wid));
  }
  write_group_outputs(wgroups, wstrb);
  // The target's response echoes are not read.
  if (p.echo.unique)
    in("axi", "bidunq", 1);
  if (p.echo.write_loop)
    in("axi", "bloop", p.echo.write_loop);
  if (write_timer) {
    const auto awready = operand(aw_fire), wready = operand(w_fire);
    l.b.update(held_aw, l.b.select(failed, l.b.select(awready, zero, held_aw),
                                   l.both(active(aw_shown), l.inv(aw_fire))));
    l.b.update(held_w,
               l.b.select(failed, l.b.select(wready, zero, held_w), l.both(wvalid, l.inv(w_fire))));
  }
}

EngineLowering::ParkedB EngineLowering::park_b(ValueId bid, ValueId bresp, ValueId bcomp_in,
                                               ValueId btm_in, ValueId bpersist_in) {
  ParkedB b{zero,   bid,         bresp,    bid,    bresp,      bcomp_in,
            btm_in, bpersist_in, bcomp_in, btm_in, bpersist_in};
  if (!p.merger_hints && !ilv)
    return b;
  b.parked = l.state("w.b_parked", 1);
  if (target_id_bits) {
    b.id_reg = l.state_like("w.b_parked_id", bid);
    b.id = l.b.select(b.parked, *b.id_reg, bid);
  }
  b.resp_reg = l.state_like("w.b_parked_resp", bresp);
  b.resp = l.b.select(b.parked, *b.resp_reg, bresp);
  if (two_part) {
    b.comp_reg = l.state("w.b_parked_comp", 1);
    b.comp = l.b.select(b.parked, *b.comp_reg, bcomp_in);
    if (target_mte_std) {
      b.tagmatch_reg = l.state("w.b_parked_tagmatch", 2);
      b.tagmatch = l.b.select(b.parked, *b.tagmatch_reg, btm_in);
    }
    if (target_persist) {
      b.persist_reg = l.state("w.b_parked_persist", 1);
      b.persist = l.b.select(b.parked, *b.persist_reg, bpersist_in);
    }
  }
  return b;
}

// Without the merger BREADY takes only a B that names the oldest write of its target ID; behind
// it BREADY reads no BID, and a B that names no write whose turn has come parks and is matched
// from the register. After expiry BREADY stays high and a late B is taken and discarded. A local
// answer that goes first (local_ahead) also holds BREADY low. The B timer stops while any local
// answer waits (any_local), whichever goes first.
std::pair<ValueId, ValueId> EngineLowering::take_b(const ParkedB &b, ValueId spare,
                                                   ValueId local_ahead, ValueId any_local,
                                                   ValueId any_match, ValueId owed) {
  // Behind the merger a B in the main entry that the merger does not offer holds BREADY low too.
  if (!p.merger_hints && !ilv) {
    const auto bready = active(l.both(l.inv(spare), l.both(l.inv(local_ahead), any_match)));
    out("axi", "bready", timeout ? l.either(bready, active(failed)) : bready);
    const auto valid = in("axi", "bvalid", 1);
    const auto fire = l.bind("w.b_fire", l.both(bready, valid));
    if (timeout) {
      const auto room = l.both(l.inv(spare), l.inv(any_local));
      b_wait = l.both(room, l.both(owed, l.inv(fire)));
      b_blocked = l.both(l.both(valid, any_match), l.inv(room));
    }
    return {fire, zero};
  }
  // In interleave mode the B pipe's full flag alone holds BREADY low.
  const auto unoffered =
      ilv ? zero : l.both(bf, l.inv(l.b.input("nl_hint_write_picked", 1, "hint", "write_picked")));
  const auto room = l.both(l.inv(l.either(spare, unoffered)), l.inv(local_ahead));
  const auto bready = active(l.both(room, l.inv(b.parked)));
  out("axi", "bready", timeout ? l.either(bready, active(failed)) : bready);
  const auto valid = in("axi", "bvalid", 1);
  const auto arriving = l.both(bready, valid);
  const auto fire =
      l.bind("w.b_fire", active(l.both(l.either(b.parked, arriving), l.both(room, any_match))));
  if (timeout) {
    const auto timed_room = l.both(l.inv(l.either(spare, unoffered)), l.inv(any_local));
    b_wait = l.both(timed_room, l.both(owed, l.inv(fire)));
    // A parked B already crossed the target port. Check the current offer.
    b_blocked = l.both(l.both(valid, owed), l.inv(active(l.both(timed_room, l.inv(b.parked)))));
  }
  const auto load = l.both(arriving, l.inv(fire));
  const auto keep = l.both(l.either(b.parked, arriving), l.inv(fire));
  l.b.update(b.parked, timeout ? l.both(keep, l.inv(failed)) : keep);
  if (b.id_reg)
    l.b.update(*b.id_reg, l.b.select(load, b.bid, *b.id_reg));
  l.b.update(*b.resp_reg, l.b.select(load, b.bresp, *b.resp_reg));
  if (b.comp_reg)
    l.b.update(*b.comp_reg, l.b.select(load, b.bcomp, *b.comp_reg));
  if (b.tagmatch_reg)
    l.b.update(*b.tagmatch_reg, l.b.select(load, b.btagmatch, *b.tagmatch_reg));
  if (b.persist_reg)
    l.b.update(*b.persist_reg, l.b.select(load, b.bpersist, *b.persist_reg));
  return {fire, load};
}

std::optional<ValueId> EngineLowering::b_trace(const ParkedB &b, ValueId fire, ValueId load) {
  const auto trace = target_btrace(fire);
  if (!trace || !(p.merger_hints || ilv))
    return trace;
  return l.b.select(l.both(fire, b.parked), l.latch("w.b_parked_trace", *btrace_port, load),
                    *trace);
}
std::optional<ValueId> EngineLowering::b_user(const ParkedB &b, ValueId fire, ValueId load) {
  if (!p.response_user_bits || !p.response_user_port_bits)
    return std::nullopt;
  const auto port = l.fit(in("axi", "buser", p.response_user_port_bits), p.response_user_bits);
  const auto user = l.b.select(fire, port, l.b.constant(p.response_user_bits, 0));
  return p.merger_hints || ilv
             ? l.b.select(l.both(fire, b.parked), l.latch("w.b_parked_user", port, load), user)
             : user;
}

// The local code of a write: DECERR for a window miss or an error request, else SLVERR; a failed
// exclusive write answers OKAY, a target timeout included.
ValueId EngineLowering::write_local_code() {
  auto code = windowed ? l.b.select(missed_w, l.b.constant(p.result_bits, 1),
                                    l.b.constant(p.result_bits, 2))
                       : l.b.constant(p.result_bits, 2);
  return (network || readers) ? l.b.select(excluded, l.b.constant(p.result_bits, 0), code) : code;
}

ValueId EngineLowering::aw_expect_persist() {
  if (!target_persist || !aw.contains("cmo_type") || !aw.contains("snoop"))
    return zero;
  const auto is_cmo_op = write_is_cmo_op(aw.at("snoop"));
  return l.both(is_cmo_op, l.b.slice(aw.at("cmo_type"), 1, 1));
}

void EngineLowering::write_respond() {
  if (ilv)
    join_states();
  const auto bresp = in("axi", "bresp", p.bresp_bits);
  const auto bid = target_id_bits ? id_from_port(in("axi", "bid", target_id_bits)) : zero;
  const auto bcomp_in = two_part ? in("axi", "bcomp", 1) : one;
  const auto btm_in = two_part && target_mte_std ? in("axi", "btagmatch", 2) : zero;
  const auto bpersist_in = two_part && target_persist ? in("axi", "bpersist", 1) : zero;
  if (p.data_ports.trace)
    btrace_port = in("axi", "btrace", 1);
  WriteFace face{aw, aw.at("address"), {}, zero, zero};
  if (several)
    write_respond_several(bresp, bid, bcomp_in, btm_in, bpersist_in, face);
  else
    write_respond_single(bresp, bid, bcomp_in, btm_in, bpersist_in, face);
  if (ilv) {
    if (p.separate)
      bypass_write_response();
    return;
  }
  response_face("wrsp", face.fields, p.write_only ? l.either(bf, face.through) : bf, face.address,
                face.stored, one, one, l.b.constant(p.data_bits, 0), face.exclusive, bstored_user,
                b_groups(bstored_trace), face.tag_match);
}

std::pair<ValueId, ValueId> EngineLowering::unaccepted_tail(ValueId alloc) {
  // A burst can move to its B slot while its last W beat is still in the W entry.
  // B becomes due only after that beat has crossed the target port.
  const auto tail_pending = l.state("timeout.w_tail_pending", 1);
  const auto loaded = l.both(main_beat, in_last);
  // A head stored before its AW belongs to the next burst.
  const auto held = l.bind("timeout.w_tail_held",
                           l.every(std::array{wvalid, wlast, l.inv(w_fire), l.inv(head_in)}));
  const auto no_w =
      has_dataless_write() ? l.either(reject, write_is_dataless(aw.at("snoop"))) : reject;
  const auto defer = l.both(l.both(push, l.inv(no_w)), l.either(loaded, held));
  const auto slot = l.latch("timeout.w_tail_slot", alloc, defer);
  l.b.update(tail_pending, l.either(defer, l.both(tail_pending, l.inv(w_fire))));
  return {tail_pending, slot};
}

// Several bursts: the write slots, the B match and the response stage.
void EngineLowering::write_respond_several(ValueId bresp, ValueId bid, ValueId bcomp_in,
                                           ValueId btm_in, ValueId bpersist_in, WriteFace &face) {
  ValueId bpop{};
  // The main burst's error flag including a beat taken in the push cycle.
  const auto bad_now = l.either(bad, l.both(main_beat, beat_error));
  const auto alloc = first_of(l, free_slot, std::max(1U, index_bits));
  const auto [tail_pending, tail_slot] = timeout ? unaccepted_tail(alloc) : std::pair{zero, zero};
  w_tail_pending = tail_pending;
  w_tail_slot = tail_slot;
  // Responses: a B selects the slot of its target ID whose older writes of
  // the same source are done; a local slot completes when its turn comes.
  // A failed target answers every slot locally (in the same order) and matches no B.
  std::vector<ValueId> network_slot, matched, eligible_network, eligible_local, slot_ids, owed;
  const auto held_b = park_b(bid, bresp, bcomp_in, btm_in, bpersist_in);
  bresp = held_b.resp;
  const auto mte_comp_only =
      two_part && target_mte_std ? l.both(held_b.comp, l.eq(held_b.tagmatch, 1)) : zero;
  const auto mte_match_only = two_part && target_mte_std ? l.inv(held_b.comp) : zero;
  const auto mte_combined =
      two_part
          ? (target_mte_std ? l.both(held_b.comp, l.inv(l.eq(held_b.tagmatch, 1))) : held_b.comp)
          : one;
  // A full MTE slot table can share the index decode across its fields.
  const bool decoded_slots = two_part && target_mte_std && std::has_single_bit(depth);
  const auto pick_values = [&](const std::vector<ValueId> &values, ValueId index) {
    if (!decoded_slots)
      return pick(l, values, index);
    const auto none = l.num(l.width(values.front()), 0);
    std::vector<ValueId> selected;
    for (unsigned k = 0; k < depth; ++k)
      selected.push_back(l.pick(l.eq(index, k), values[k], none));
    return l.any(selected);
  };
  const auto pick_slot = [&](auto member, ValueId index) {
    std::vector<ValueId> values;
    std::ranges::transform(ws, std::back_inserter(values),
                           [&](const WriteSlot &s) { return s.*member; });
    return pick_values(values, index);
  };
  for (const auto &slot : ws) {
    const auto turn = l.eq(slot.ahead, 0);
    const auto local = timeout ? l.either(slot.local, failed) : slot.local;
    const auto active_net = two_part ? l.both(l.inv(local), l.inv(slot.b_ready)) : l.inv(local);
    network_slot.push_back(l.both(slot.valid, active_net));
    eligible_network.push_back(l.both(network_slot.back(), turn));
    if (timeout) {
      const auto staged = l.both(tail_pending, l.eq(tail_slot, owed.size()));
      owed.push_back(
          l.both(two_part ? network_slot.back() : eligible_network.back(), l.inv(staged)));
    }
    const auto drainable = two_part ? l.either(local, slot.b_ready) : local;
    eligible_local.push_back(l.both(slot.valid, l.both(drainable, turn)));
    slot_ids.push_back(target_id_bits ? write_slot_id(slot) : zero);
    if (!two_part) {
      auto slot_match =
          l.both(eligible_network.back(),
                 target_id_bits ? l.b.binary(Op::Equal, slot_ids.back(), held_b.id) : one);
      matched.push_back(slot_match);
    }
  }
  ValueId any_match_expr{}, b_slot{}, is_comp_only{}, is_match_only{}, is_combined{}, b_ep{};
  if (two_part) {
    // Persistent two-part B matching (IHI 0022 Issue L A9.8.4): Completion matches the oldest
    // same-ID slot still awaiting Completion, and Persist (or MTE Match) matches the oldest
    // same-ID slot still awaiting Persist (or Match). A slot that finishes behind an older same-ID
    // slot stages its merged response in b_ready until ahead reaches zero.
    const auto oldest_write_slot =
        [&](const std::vector<ValueId> &cand) -> std::pair<ValueId, ValueId> {
      struct Node {
        ValueId hit, idx, ahead;
      };
      const unsigned idx_bits = std::max(1U, index_bits);
      std::vector<Node> cur;
      cur.reserve(depth);
      for (unsigned k = 0; k < depth; ++k)
        cur.push_back({cand[k], l.num(idx_bits, k), ws[k].ahead});
      while (cur.size() > 1) {
        std::vector<Node> next;
        next.reserve((cur.size() + 1) / 2);
        for (std::size_t i = 0; i < cur.size(); i += 2) {
          if (i + 1 == cur.size()) {
            next.push_back(cur[i]);
            continue;
          }
          const auto &a = cur[i], &b = cur[i + 1];
          const auto take_a = l.both(a.hit, l.either(l.inv(b.hit), l.below(a.ahead, b.ahead)));
          next.push_back({l.either(a.hit, b.hit), l.pick(take_a, a.idx, b.idx),
                          l.pick(take_a, a.ahead, b.ahead)});
        }
        cur = std::move(next);
      }
      return {cur[0].hit, cur[0].idx};
    };
    std::vector<ValueId> comp_cand, per_cand, match_cand;
    comp_cand.reserve(depth);
    per_cand.reserve(depth);
    if (target_mte_std)
      match_cand.reserve(depth);
    for (unsigned k = 0; k < depth; ++k) {
      const auto id_hit = l.both(
          network_slot[k], target_id_bits ? l.b.binary(Op::Equal, slot_ids[k], held_b.id) : one);
      const auto no_second = l.eq(l.b.slice(ws[k].b_part, 1, 1), 0);
      comp_cand.push_back(l.both(id_hit, l.inv(l.eq(ws[k].b_part, 1))));
      if (target_persist)
        per_cand.push_back(l.both(id_hit, l.both(ws[k].expect_persist, no_second)));
      if (target_mte_std) {
        const auto m_slot = target_mte && p.memory_tags ? ws[k].expect_match
                            : target_persist            ? l.inv(ws[k].expect_persist)
                                                        : one;
        match_cand.push_back(l.both(id_hit, l.both(m_slot, no_second)));
      }
    }
    const auto [has_comp, comp_idx] = oldest_write_slot(comp_cand);
    const auto [has_per, per_idx] =
        target_persist ? oldest_write_slot(per_cand) : std::pair{zero, comp_idx};
    // AW admission leaves at most one outstanding Match per target ID.
    const auto [has_match, match_idx] =
        target_mte_std && target_mte && p.memory_tags
            ? std::pair{any_of(l, match_cand), first_of(l, match_cand, std::max(1U, index_bits))}
        : target_mte_std ? oldest_write_slot(match_cand)
                         : std::pair{zero, comp_idx};
    const auto in_per_only = l.both(l.inv(held_b.comp), held_b.persist);
    const auto in_per_comb = l.both(held_b.comp, held_b.persist);
    const auto in_mte_only =
        target_mte_std ? l.both(l.inv(held_b.comp), l.inv(held_b.persist)) : zero;
    const auto in_mte_comp =
        target_mte_std
            ? l.every(std::array{held_b.comp, l.inv(held_b.persist), l.eq(held_b.tagmatch, 1)})
            : zero;
    const auto in_mte_comb = target_mte_std ? l.every(std::array{held_b.comp, l.inv(held_b.persist),
                                                                 l.b.slice(held_b.tagmatch, 1, 1)})
                                            : zero;
    const auto in_plain_comp =
        target_mte_std
            ? l.every(std::array{held_b.comp, l.inv(held_b.persist), l.eq(held_b.tagmatch, 0)})
            : l.both(held_b.comp, l.inv(held_b.persist));
    const auto comp_ep = target_persist ? pick_slot(&WriteSlot::expect_persist, comp_idx) : zero;
    const auto comp_part = pick_slot(&WriteSlot::b_part, comp_idx);
    const auto comp_em = target_mte_std && target_mte && p.memory_tags
                             ? pick_slot(&WriteSlot::expect_match, comp_idx)
                             : zero;
    const auto m_per_only = l.both(in_per_only, has_per);
    // A combined response follows the Completion order: it belongs to the oldest write of its
    // target ID awaiting Completion, which must expect that second part and have no part yet.
    const auto m_per_comb =
        l.both(in_per_comb, l.every(std::array{has_comp, comp_ep, l.eq(comp_part, 0)}));
    const auto m_plain = l.both(in_plain_comp, l.both(has_comp, l.inv(comp_em)));
    any_match_expr = l.any(std::array{m_per_only, m_per_comb, m_plain});
    if (target_mte_std) {
      const auto m_mte_only = l.both(in_mte_only, has_match);
      const auto m_mte_comp = l.both(
          in_mte_comp, l.both(has_comp, target_mte && p.memory_tags ? comp_em : l.inv(comp_ep)));
      const auto m_mte_comb = l.both(
          in_mte_comb,
          l.every(std::array{has_comp, target_mte && p.memory_tags ? comp_em : l.inv(comp_ep),
                             l.eq(comp_part, 0)}));
      any_match_expr = l.any(std::array{any_match_expr, m_mte_only, m_mte_comp, m_mte_comb});
    }
    b_slot = l.pick(in_per_only, per_idx,
                    target_mte_std ? l.pick(in_mte_only, match_idx, comp_idx) : comp_idx);
    b_ep = target_persist ? pick_slot(&WriteSlot::expect_persist, b_slot) : zero;
    is_comp_only = l.either(l.both(in_plain_comp, b_ep), in_mte_comp);
    is_match_only = l.either(in_per_only, in_mte_only);
    is_combined = l.either(in_per_comb, l.either(in_mte_comb, l.both(in_plain_comp, l.inv(b_ep))));
  } else {
    any_match_expr = any_of(l, matched);
    is_comp_only = mte_comp_only;
    is_match_only = mte_match_only;
    is_combined = mte_combined;
    b_ep = zero;
  }
  // A local slot whose turn has come and a B take the stage by turns (b_turn): after a local
  // answer the next B that matches goes first, so a stream of local answers never starves the
  // target's B. A B completes only the oldest write of its target ID: a B for a burst still in the
  // issue stage, or for no burst at all, waits (take_b; a protocol error stalls rather than
  // completing another burst). A slot freed in the cycle the stage pushes is never the slot
  // pushed, and the pushed slot's count of older writes leaves the freed one out.
  const auto any_local = any_of(l, eligible_local);
  const auto any_match = l.bind("w.id_match", any_match_expr);
  const auto b_turn = l.state("w.b_turn", 1);
  // Responses leave face.through a two-entry stage (beat_stage.hpp): a completion enters while the
  // spare entry is empty, so BREADY reads that register and one B passes per cycle.
  auto bspare = l.state("w.response_spare", 1);
  const auto b_owed = timeout ? l.bind("timeout.b_owed", any_of(l, owed)) : zero;
  const auto [b_fire, load] =
      take_b(held_b, bspare, l.both(any_local, l.inv(b_turn)), any_local, any_match, b_owed);
  if (!ilv)
    bdone = bpop = l.both(active(bf), in("wrsp", "ready", 1));
  if (!(two_part))
    b_slot = first_of(l, matched, std::max(1U, index_bits));
  const auto local_slot = first_of(l, eligible_local, std::max(1U, index_bits));
  const auto local_fire =
      l.bind("w.local_fire", active(l.both(l.inv(bspare), l.both(any_local, l.inv(b_fire)))));
  l.b.update(b_turn, l.b.select(local_fire, one, l.b.select(b_fire, zero, b_turn)));
  const auto freed = l.b.select(local_fire, local_slot, b_slot);
  const auto b_slot_part = two_part ? pick_slot(&WriteSlot::b_part, b_slot) : zero;
  const auto b_completes =
      two_part
          ? l.either(is_combined, l.either(l.both(is_comp_only, l.either(l.eq(b_slot_part, 2),
                                                                         l.eq(b_slot_part, 3))),
                                           l.both(is_match_only, l.eq(b_slot_part, 1))))
          : one;
  const auto b_complete_fire =
      two_part ? l.bind("w.b_complete", l.both(b_fire, b_completes)) : b_fire;
  if (two_part && target_id_bits)
    l.bind("w.b_complete_id", held_b.id);
  const auto b_slot_turn = two_part ? l.eq(pick_slot(&WriteSlot::ahead, b_slot), 0) : one;
  const auto b_complete_now = two_part ? l.both(b_complete_fire, b_slot_turn) : b_complete_fire;
  const auto b_defer_fire = two_part ? l.both(b_complete_fire, l.inv(b_slot_turn)) : zero;
  const auto b_partial_fire =
      two_part ? l.bind("w.b_partial", l.both(b_fire, l.inv(b_completes))) : zero;
  const auto releasing = l.either(b_complete_now, local_fire);
  // Whether a slot's target ID is this one: the key of the write response order.
  const auto same_id = [&](unsigned k, ValueId id) {
    return target_id_bits ? l.b.binary(Op::Equal, slot_ids[k], id) : one;
  };
  // A refused one-word head answers as it enters when nothing else competes for the stage and no
  // older write of its target ID waits; it then takes no main entry and no slot.
  const auto head_id = target_id_bits ? descriptor_id(w, 0) : zero;
  auto older = zero;
  for (unsigned k = 0; k < depth; ++k)
    older = l.either(older, l.both(ws[k].valid, same_id(k, head_id)));
  auto refusable = timeout ? l.both(head_reject, l.inv(failed)) : head_reject;
  if (atomic_native)
    refusable = l.both(refusable, l.inv(l.b.slice(w.at("atomic"), 0, 1)));
  const auto refused =
      l.bind("w.refused",
             active(l.both(
                 l.both(take_w, l.both(l.inv(wb), l.both(in_last, refusable))),
                 l.both(l.inv(older), l.both(l.inv(bspare), l.inv(l.either(any_local, b_fire)))))));
  l.b.update(wb, l.b.select(head, l.inv(refused), l.b.select(push, zero, wb)));
  const auto answered = [&](const std::string &name, ValueId value) {
    return l.b.select(releasing, value, w.at(name));
  };
  const auto freed_deferred = two_part ? pick_slot(&WriteSlot::b_ready, freed) : zero;
  const auto deferred_fire = two_part ? l.both(local_fire, freed_deferred) : zero;
  // A silent completion frees its slot without a response; the pool counts it apart from bpop.
  wsilent = report_only ? (two_part ? l.both(local_fire, l.both(silent, l.inv(freed_deferred)))
                                    : l.both(local_fire, silent))
                        : zero;
  const auto freed_source = pick_slot(&WriteSlot::source, freed);
  const auto freed_bad = pick_slot(&WriteSlot::bad, freed);
  const auto freed_lock = passthrough || network ? pick_slot(&WriteSlot::lock, freed) : zero;
  const auto freed_excluded = network ? pick_slot(&WriteSlot::excluded, freed) : zero;
  const auto freed_pri =
      tracks_pri() ? std::optional{pick_slot(&WriteSlot::pri, freed)} : std::nullopt;
  ValueId freed_atomic_ret = zero, freed_atomic_r_slot = zero;
  if (atomic_native) {
    freed_atomic_ret = pick_slot(&WriteSlot::atomic_ret, freed);
    freed_atomic_r_slot = pick_slot(&WriteSlot::atomic_r_slot, freed);
    w_silent_atomic_ret = report_only ? l.both(wsilent, freed_atomic_ret) : zero;
    w_silent_r_slot = freed_atomic_r_slot;
  }
  auto bcode =
      l.bind("w.result",
             result(l, bresp, freed_bad, passthrough ? std::optional{freed_lock} : std::nullopt,
                    p.result_bits, freed_pri, false, false, p.axi5_ports.write_deferrable));
  if (network)
    bcode = l.b.select(freed_excluded, l.b.constant(p.result_bits, 0), bcode);
  const bool accumulate_errors = two_part && target_mte_std && p.result_bits == 2;
  const auto prioritize_errors = [&](ValueId errors) {
    const auto miss = l.b.slice(errors, 0, 1);
    return l.b.concat(l.both(l.b.slice(errors, 1, 1), l.inv(miss)), miss);
  };
  ValueId final_bcode = bcode, freed_code{};
  if (two_part && target_mte_std) {
    freed_code = pick_slot(&WriteSlot::code, freed);
    final_bcode = accumulate_errors
                      ? l.either(bcode, freed_code)
                      : merge_write_result(l, bcode, freed_code, l.inv(l.eq(b_slot_part, 0)));
  } else {
    if (two_part) {
      const auto saved_code = pick_slot(&WriteSlot::code, b_slot);
      final_bcode =
          l.pick(b_ep, l.pick(is_combined, bcode, piece_count::merge(l, saved_code, bcode)),
                 l.b.select(is_match_only, saved_code, bcode));
    }
    freed_code = pick_slot(&WriteSlot::code, freed);
  }
  const auto freed_local_flag = timeout && two_part ? pick_slot(&WriteSlot::local, freed) : zero;
  const auto local_slot_code =
      timeout && two_part
          ? l.b.select(l.either(freed_local_flag, freed_deferred), freed_code,
                       network ? l.b.select(freed_excluded, l.b.constant(p.result_bits, 0),
                                            l.b.constant(p.result_bits, 2))
                               : l.b.constant(p.result_bits, 2))
          : freed_code;
  // A write-only target offers a B to the network in the cycle it arrives while the stage is
  // empty; the B enters the stage only when the network refuses it.
  auto bpush = l.either(report_only ? l.both(releasing, l.inv(wsilent)) : releasing, refused);
  if (p.write_only) {
    face.through = l.both(b_complete_now, l.inv(bf));
    const auto passed = l.both(face.through, operand(bpop));
    bpush = l.both(bpush, l.inv(passed));
    bdone = l.either(bpop, passed);
  }
  const auto offer = [&](ValueId main, ValueId now) {
    return p.write_only ? l.b.select(bf, main, now) : main;
  };
  auto refused_code = windowed ? l.b.select(head_missed, l.b.constant(p.result_bits, 1),
                                            l.b.constant(p.result_bits, 2))
                               : l.b.constant(p.result_bits, 2);
  if (readers)
    refused_code = l.pick(failing, l.num(p.result_bits, 0), refused_code);
  const auto selected_code =
      l.pick(b_complete_now, final_bcode, l.pick(local_fire, local_slot_code, refused_code));
  const auto bnow = accumulate_errors ? prioritize_errors(selected_code) : selected_code;
  const auto answer_address =
      l.global(l.b.select(releasing, pick_slot(&WriteSlot::address, freed), w.at("address")));
  std::optional<ValueId> b_tag_match;
  if (two_part && target_mte_std && p.tag_match) {
    const auto freed_part = pick_slot(&WriteSlot::b_part, freed);
    const auto saved = l.either(is_comp_only, deferred_fire);
    const auto raw_tm = l.pick(saved, freed_part, held_b.tagmatch);
    const auto emits_match = l.either(l.both(b_complete_now, l.inv(b_ep)), deferred_fire);
    const auto valid = l.both(emits_match, l.b.slice(raw_tm, 1, 1));
    const auto passed = l.b.slice(raw_tm, 0, 1);
    b_tag_match = l.b.concat(l.both(valid, passed), l.both(valid, l.inv(passed)));
  }
  std::optional<ValueId> live_buser, live_btrace;
  const auto live_bexcl = passthrough ? exclusive_success(l, bresp, freed_bad, freed_lock) : zero;
  const auto final_bexcl =
      passthrough && two_part
          ? l.b.select(is_match_only, pick_slot(&WriteSlot::b_excl, b_slot), live_bexcl)
          : live_bexcl;
  const auto emit_bexcl =
      passthrough
          ? (two_part ? l.either(l.both(b_complete_now, final_bexcl),
                                 l.both(deferred_fire, pick_slot(&WriteSlot::b_excl, freed)))
                      : l.both(b_complete_fire, final_bexcl))
          : zero;
  if (ilv) {
    // The B pipe takes the completion; the joined stage (join_responses) takes it on.
    Fields live{{"result", bnow}};
    if (passthrough)
      live["response_exclusive"] = emit_bexcl;
    else if (network)
      live["response_exclusive"] = l.both(l.both(freed_lock, l.inv(freed_excluded)), l.eq(bnow, 0));
    if (b_tag_match)
      live["tag_match"] = *b_tag_match;
    if (const auto user = b_user(held_b, b_fire, load)) {
      live_buser = *user;
      const auto live_final =
          two_part ? l.b.select(is_match_only, pick_slot(&WriteSlot::b_user, b_slot), *user)
                   : *user;
      const auto idle_user = two_part
                                 ? l.b.select(deferred_fire, pick_slot(&WriteSlot::b_user, freed),
                                              l.b.constant(p.response_user_bits, 0))
                                 : l.b.constant(p.response_user_bits, 0);
      live["user"] = two_part ? l.b.select(b_complete_now, live_final, idle_user) : *user;
    }
    if (const auto trace = b_trace(held_b, b_fire, load)) {
      live_btrace = *trace;
      const auto live_final =
          two_part ? l.b.select(is_match_only, pick_slot(&WriteSlot::b_trace, b_slot), *trace)
                   : *trace;
      const auto idle_trace =
          two_part ? l.b.select(deferred_fire, pick_slot(&WriteSlot::b_trace, freed), zero) : zero;
      live["trace"] = two_part ? l.b.select(b_complete_now, live_final, idle_trace) : *trace;
    }
    live["size"] = answered("size", pick_slot(&WriteSlot::size, freed));
    live["source"] = answered("source", freed_source);
    for (const auto &[name, member] : echoed_slot_fields())
      live[name] = answered(name, pick_slot(member, freed));
    live["address"] = answer_address;
    if (atomic_native) {
      live["atomic_ret"] = l.both(releasing, freed_atomic_ret);
      live["atomic_r_slot"] = freed_atomic_r_slot;
    }
    boffer = {bspare, bpush, live};
    if (p.response_direct)
      boffer.wait = refused;
    if (p.early_data && !p.response_direct && !p.write_only)
      boffer.settled = report_only ? l.both(releasing, l.inv(wsilent)) : releasing;
  }
  const auto bs_stage = ilv ? Stage{} : stage(l, bf, bspare, bpush, bpop);
  if (!ilv)
    face.stored = offer(staged(l, bs_stage, "w.response", "w.rsp_spare.response", bnow), bnow);
  if (ilv) {
  } else if (passthrough)
    face.exclusive =
        staged(l, bs_stage, "w.response_exclusive", "w.rsp_spare.response_exclusive", emit_bexcl);
  else if (network)
    face.exclusive =
        l.both(staged(l, bs_stage, "w.response_exclusive", "w.rsp_spare.response_exclusive",
                      l.both(freed_lock, l.inv(freed_excluded))),
               l.eq(face.stored, 0));
  const auto held = [&](const std::string &name, const std::string &spare, ValueId value) {
    return offer(staged(l, bs_stage, name, spare, value), value);
  };
  face.fields.clear();
  if (!ilv) {
    if (b_tag_match)
      face.tag_match = held("w.rsp.tag_match", "w.rsp_spare.tag_match", *b_tag_match);
    if (const auto user = b_user(held_b, b_fire, load)) {
      live_buser = *user;
      const auto live_final =
          two_part ? l.b.select(is_match_only, pick_slot(&WriteSlot::b_user, b_slot), *user)
                   : *user;
      const auto idle_user = two_part
                                 ? l.b.select(deferred_fire, pick_slot(&WriteSlot::b_user, freed),
                                              l.b.constant(p.response_user_bits, 0))
                                 : l.b.constant(p.response_user_bits, 0);
      const auto final_user = two_part ? l.b.select(b_complete_now, live_final, idle_user) : *user;
      bstored_user = held("w.rsp.user", "w.rsp_spare.user", final_user);
    }
    if (const auto trace = b_trace(held_b, b_fire, load)) {
      live_btrace = *trace;
      const auto live_final =
          two_part ? l.b.select(is_match_only, pick_slot(&WriteSlot::b_trace, b_slot), *trace)
                   : *trace;
      const auto idle_trace =
          two_part ? l.b.select(deferred_fire, pick_slot(&WriteSlot::b_trace, freed), zero) : zero;
      const auto final_trace =
          two_part ? l.b.select(b_complete_now, live_final, idle_trace) : *trace;
      bstored_trace = held("w.rsp.trace", "w.rsp_spare.trace", final_trace);
    }
    face.fields["size"] = held("w.rsp.size", "w.rsp_spare.size",
                               answered("size", pick_slot(&WriteSlot::size, freed)));
    face.fields["source"] =
        held("w.rsp.source", "w.rsp_spare.source", answered("source", freed_source));
    // The echoed fields of a write in flight (id, tag) that the network carries.
    for (const auto &[name, member] : echoed_slot_fields())
      face.fields[name] =
          held("w.rsp." + name, "w.rsp_spare." + name, answered(name, pick_slot(member, freed)));
    face.address = held("w.rsp.address", "w.rsp_spare.address", answer_address);
    if (atomic_native) {
      b_out_atomic_ret =
          held("w.rsp.atomic_ret", "w.rsp_spare.atomic_ret", l.both(releasing, freed_atomic_ret));
      b_out_r_slot = held("w.rsp.atomic_r_slot", "w.rsp_spare.atomic_r_slot", freed_atomic_r_slot);
    }
  }
  if (owned) {
    l.b.update(owner_gone, releasing);
    l.b.update(gone.at("source"), freed_source);
    if (p.id_bits)
      l.b.update(gone.at("id"), pick_slot(&WriteSlot::id, freed));
    l.b.update(gone_lock, freed_lock);
  }
  // Older writes of the pushed burst's target ID still in flight.
  const auto freed_id = target_id_bits ? pick_values(slot_ids, freed) : zero;
  auto ahead = l.b.constant(ahead_bits, 0);
  for (unsigned k = 0; k < depth; ++k) {
    const auto freeing = l.both(releasing, l.eq(freed, k));
    ahead = l.b.select(l.both(ws[k].valid, l.both(same_id(k, aw_id), l.inv(freeing))), l.inc(ahead),
                       ahead);
  }
  const auto match_part_code =
      two_part ? (target_mte_std ? l.pick(l.eq(held_b.tagmatch, 3), l.num(2, 3), l.num(2, 2))
                                 : l.num(2, 2))
               : zero;
  const auto defer_tm_code =
      two_part && target_mte_std
          ? l.pick(l.eq(held_b.tagmatch, 3), l.num(2, 3),
                   l.pick(l.eq(held_b.tagmatch, 2), l.num(2, 2), l.num(2, 0)))
          : zero;
  const auto aw_ep = two_part ? aw_expect_persist() : zero;
  const auto aw_em = two_part && target_mte_std && target_mte && p.memory_tags
                         ? l.eq(aw.at("tag_op"), tag_op_match)
                         : zero;
  const auto save_result =
      two_part && target_mte_std ? l.both(b_fire, l.inv(b_complete_now)) : zero;
  ValueId issued_code{};
  if (two_part && target_mte_std) {
    issued_code = write_local_code();
    if (p.result_bits == 2)
      issued_code = l.pick(reject, issued_code, l.num(p.result_bits, result_ok));
  }
  for (unsigned k = 0; k < depth; ++k) {
    const auto write = l.both(push, l.eq(alloc, k));
    const auto freeing = l.both(releasing, l.eq(freed, k));
    const auto behind =
        l.both(l.both(ws[k].valid, l.inv(freeing)), l.both(releasing, same_id(k, freed_id)));
    const auto partial_k = two_part ? l.both(b_partial_fire, l.eq(b_slot, k)) : zero;
    const auto partial_comp_k = two_part ? l.both(partial_k, is_comp_only) : zero;
    const auto partial_match_k = two_part ? l.both(partial_k, is_match_only) : zero;
    const auto defer_k = two_part ? l.both(b_defer_fire, l.eq(b_slot, k)) : zero;
    const auto save_code_k =
        two_part && !target_mte_std
            ? l.either(partial_comp_k, l.both(partial_match_k, ws[k].expect_persist))
            : partial_comp_k;
    const auto save_comp_meta_k =
        two_part ? l.either(partial_comp_k, l.both(defer_k, l.inv(is_match_only))) : partial_comp_k;
    const auto second_part_k = two_part && target_persist
                                   ? l.pick(ws[k].expect_persist, l.num(2, 2), match_part_code)
                                   : match_part_code;
    l.b.update(ws[k].valid, l.b.select(write, one, l.b.select(freeing, zero, ws[k].valid)));
    l.b.update(ws[k].ahead,
               l.b.select(write, ahead, l.b.select(behind, l.dec(ws[k].ahead), ws[k].ahead)));
    l.b.update(ws[k].local, l.b.select(write, reject, ws[k].local));
    l.b.update(ws[k].bad, l.b.select(write, bad_now, ws[k].bad));
    l.b.update(ws[k].source, l.b.select(write, aw.at("source"), ws[k].source));
    if (owned)
      l.b.update(ws[k].user, l.b.select(write, aw.at("user"), ws[k].user));
    for (const auto &[name, member] : echoed_slot_fields())
      l.b.update(ws[k].*member, l.b.select(write, aw.at(name), ws[k].*member));
    l.b.update(ws[k].address, l.b.select(write, aw.at("address"), ws[k].address));
    l.b.update(ws[k].size, l.b.select(write, aw.at("size"), ws[k].size));
    auto next_code = ws[k].code;
    if (two_part && target_mte_std) {
      const auto save_k = l.both(save_result, l.eq(b_slot, k));
      // A two-bit slot accumulates the error flags locally, starting at zero for a network write.
      // Apply DECERR precedence when the result leaves the slot.
      next_code = accumulate_errors ? l.either(next_code, l.pick(save_k, bcode, l.num(2, 0)))
                                    : l.b.select(save_k, final_bcode, next_code);
    } else if (two_part) {
      next_code = l.b.select(defer_k, final_bcode, l.b.select(save_code_k, bcode, next_code));
    }
    // Plain targets keep the original result construction and storage.
    const auto initial_code = two_part && target_mte_std ? issued_code : write_local_code();
    l.b.update(ws[k].code, l.b.select(write, initial_code, next_code));
    if (passthrough || network)
      l.b.update(ws[k].lock, l.b.select(write, aw.at("lock"), ws[k].lock));
    if (network) {
      l.b.update(ws[k].excluded, l.b.select(write, excluded, ws[k].excluded));
      l.b.update(ws[k].length, l.b.select(write, aw.at("length"), ws[k].length));
      l.b.update(ws[k].burst, l.b.select(write, aw.at("burst"), ws[k].burst));
      if (has_dataless_write())
        l.b.update(ws[k].no_clear,
                   l.b.select(write, write_no_clear(aw.at("snoop")), ws[k].no_clear));
      if (has_dataless_write() && p.axi5_ports.write_zero)
        l.b.update(ws[k].line_clear,
                   l.b.select(write, shareable::eq_op(l, aw.at("snoop"), write_op_write_zero),
                              ws[k].line_clear));
    }
    if (dynamic_translation() && flow_bits)
      l.b.update(ws[k].untranslated, l.b.select(write, *untranslated_desc(aw), ws[k].untranslated));
    if (tracks_pri())
      l.b.update(ws[k].pri, l.b.select(write, *pri_desc(aw), ws[k].pri));
    if (two_part) {
      auto next_b_part =
          l.b.select(write, l.num(2, 0),
                     l.b.select(partial_comp_k, l.num(2, 1),
                                l.b.select(partial_match_k, second_part_k, ws[k].b_part)));
      if (target_mte_std) {
        const auto mte_part_k = l.pick(is_comp_only, ws[k].b_part, defer_tm_code);
        const auto defer_part_k =
            target_persist ? l.pick(ws[k].expect_persist, l.num(2, 0), mte_part_k) : mte_part_k;
        next_b_part = l.b.select(defer_k, defer_part_k, next_b_part);
      } else {
        next_b_part = l.b.select(defer_k, l.num(2, 0), next_b_part);
      }
      l.b.update(ws[k].b_part, next_b_part);
      if (live_buser)
        l.b.update(ws[k].b_user, l.b.select(save_comp_meta_k, *live_buser, ws[k].b_user));
      if (live_btrace)
        l.b.update(ws[k].b_trace, l.b.select(save_comp_meta_k, *live_btrace, ws[k].b_trace));
      if (passthrough)
        l.b.update(ws[k].b_excl,
                   l.b.select(write, zero, l.b.select(save_comp_meta_k, live_bexcl, ws[k].b_excl)));
      l.b.update(ws[k].b_ready, l.b.select(l.either(write, freeing), zero,
                                           l.b.select(defer_k, one, ws[k].b_ready)));
      if (target_persist)
        l.b.update(ws[k].expect_persist, l.b.select(write, aw_ep, ws[k].expect_persist));
      if (target_mte_std && target_mte && p.memory_tags)
        l.b.update(ws[k].expect_match, l.b.select(write, aw_em, ws[k].expect_match));
    }
    if (atomic_native) {
      l.b.update(ws[k].atomic_ret,
                 l.b.select(write, l.b.slice(aw.at("atomic"), 0, 1), ws[k].atomic_ret));
      l.b.update(ws[k].atomic_r_slot, l.b.select(write, aw_atomic_r_slot, ws[k].atomic_r_slot));
    }
  }
}

// One burst: its B or local answer in the response register.
void EngineLowering::write_respond_single(ValueId bresp, ValueId bid, ValueId bcomp_in,
                                          ValueId btm_in, ValueId bpersist_in, WriteFace &face) {
  ValueId bpop{};
  if (atomic_native) {
    b_out_atomic_ret =
        l.pick(head, l.b.slice(w.at("atomic"), 0, 1), l.b.slice(aw.at("atomic"), 0, 1));
    b_out_r_slot = zero;
  }
  // One burst: BREADY waits until AW is accepted and every beat has left the stage, and takes any
  // B (another BID answers SLVERR); a rejected burst answers locally with its last drained beat.
  // A failed target drains the burst in flight locally and keeps BREADY high: a late B is
  // accepted and discarded.
  const auto rejecting = timeout ? l.either(reject, failed) : reject;
  const auto left = l.both(wd, l.inv(wf));
  // In interleave mode the burst's B is held from its pipe until it leaves the joined stage.
  b_held = ilv ? l.either(bf, l.both(jfull, jwrite)) : bf;
  auto bready =
      active(l.both(wb, l.both(left, l.both(l.inv(wp), l.both(l.inv(rejecting), l.inv(b_held))))));
  out("axi", "bready", timeout ? l.either(bready, active(failed)) : bready);
  const auto bvalid = in("axi", "bvalid", 1);
  auto b_fire = l.both(bready, bvalid);
  if (timeout) {
    b_wait = l.both(bready, l.inv(b_fire));
    const auto owed = l.both(l.both(wb, left), l.both(l.inv(wp), l.inv(rejecting)));
    b_blocked = l.both(l.both(owed, bvalid), b_held);
  }
  if (!ilv)
    bdone = bpop = l.both(active(bf), in("wrsp", "ready", 1));
  const auto bfault =
      target_id_bits ? l.either(bad, l.inv(l.b.binary(Op::Equal, bid, aw_id))) : bad;
  auto bcode =
      l.bind("w.result",
             result(l, bresp, bfault, passthrough ? std::optional{aw.at("lock")} : std::nullopt,
                    p.result_bits, pri_desc(aw), false, false, p.axi5_ports.write_deferrable));
  // A refused burst answers as its last word enters, by the head's own decode when that word is
  // the head; a burst drained after the target failed answers with its last drained beat.
  const auto refused =
      l.both(l.either(l.both(head, head_reject),
                      l.both(l.inv(head), timeout ? l.both(reject, l.inv(failed)) : reject)),
             l.both(take_w, in_last));
  const auto drained =
      timeout
          ? l.both(failed, l.both(l.either(left, l.both(beat, wlast)), l.both(wb, l.inv(b_held))))
          : zero;
  const auto local_b = active(l.either(refused, drained));
  const auto bfired_live =
      network ? l.b.select(excluded, l.b.constant(p.result_bits, 0), bcode) : bcode;
  const auto ep = two_part && target_persist ? aw_expect_persist() : zero;
  const auto mte_comp_only = two_part && target_mte_std ? l.both(bcomp_in, l.eq(btm_in, 1)) : zero;
  const auto mte_match_only = two_part && target_mte_std ? l.inv(bcomp_in) : zero;
  const auto mte_combined =
      two_part ? (target_mte_std ? l.both(bcomp_in, l.inv(l.eq(btm_in, 1))) : bcomp_in) : one;
  const auto is_comp_only = two_part && target_persist
                                ? l.pick(ep, l.both(bcomp_in, l.inv(bpersist_in)), mte_comp_only)
                                : mte_comp_only;
  const auto is_match_only = two_part && target_persist
                                 ? l.pick(ep, l.both(l.inv(bcomp_in), bpersist_in), mte_match_only)
                                 : mte_match_only;
  const auto is_combined = two_part && target_persist
                               ? l.pick(ep, l.both(bcomp_in, bpersist_in), mte_combined)
                               : mte_combined;
  ValueId b_complete_fire = b_fire;
  ValueId partial_comp = zero;
  ValueId bfired = bfired_live;
  std::optional<ValueId> b_tag_match, saved_excl;
  if (two_part) {
    const auto b_part_reg = l.state("w.b_part", 2);
    const auto b_code_reg = l.state("w.b_comp_code", p.result_bits);
    const auto b_completes =
        l.either(is_combined,
                 l.either(l.both(is_comp_only, l.either(l.eq(b_part_reg, 2), l.eq(b_part_reg, 3))),
                          l.both(is_match_only, l.eq(b_part_reg, 1))));
    b_complete_fire = l.bind("w.b_complete", l.both(b_fire, b_completes));
    const auto b_partial = l.bind("w.b_partial", l.both(b_fire, l.inv(b_completes)));
    partial_comp = l.both(b_partial, l.both(is_comp_only, l.eq(b_part_reg, 0)));
    const auto partial_match = l.both(b_partial, l.both(is_match_only, l.eq(b_part_reg, 0)));
    const auto match_code =
        target_mte_std ? l.pick(l.eq(btm_in, 3), l.num(2, 3), l.num(2, 2)) : l.num(2, 2);
    const auto second_code = target_persist ? l.pick(ep, l.num(2, 2), match_code) : match_code;
    const auto save_code =
        l.either(partial_comp, target_mte_std ? partial_match : l.both(partial_match, ep));
    l.b.update(b_part_reg,
               l.b.select(l.either(head, l.either(b_complete_fire, local_b)), l.num(2, 0),
                          l.b.select(partial_comp, l.num(2, 1),
                                     l.b.select(partial_match, second_code, b_part_reg))));
    l.b.update(b_code_reg, l.b.select(save_code, bfired_live, b_code_reg));
    if (target_mte_std) {
      bfired = merge_write_result(l, bfired_live, b_code_reg, l.inv(is_combined));
    } else {
      const auto completion =
          l.b.select(is_match_only, l.b.select(bfault, l.b.constant(p.result_bits, 2), b_code_reg),
                     bfired_live);
      bfired = l.pick(
          ep, l.pick(is_combined, bfired_live, piece_count::merge(l, b_code_reg, bfired_live)),
          completion);
    }
    if (passthrough) {
      const auto live_excl = exclusive_success(l, bresp, bfault, aw.at("lock"));
      const auto excl_reg = l.state("w.b_comp_excl", 1);
      l.b.update(excl_reg, l.b.select(head, zero, l.b.select(partial_comp, live_excl, excl_reg)));
      saved_excl = l.b.select(is_match_only, l.both(l.inv(bfault), excl_reg), live_excl);
    }
    if (target_mte_std && p.tag_match) {
      const auto decoded_tm = l.pick(
          bfault, l.num(2, tag_match_fail),
          l.pick(l.eq(btm_in, 3), l.num(2, tag_match_pass),
                 l.pick(l.eq(btm_in, 2), l.num(2, tag_match_fail), l.num(2, tag_match_none))));
      const auto stored_tm =
          l.pick(l.eq(b_part_reg, 3), l.num(2, tag_match_pass), l.num(2, tag_match_fail));
      const auto raw_tm = l.pick(b_complete_fire, l.pick(is_comp_only, stored_tm, decoded_tm),
                                 l.num(2, tag_match_none));
      b_tag_match = target_persist ? l.pick(ep, l.num(2, tag_match_none), raw_tm) : raw_tm;
    }
  }
  const auto bpush = l.either(b_complete_fire, local_b);
  if (ilv) {
    // The B pipe takes the B (or the local one); the joined stage takes it on, and the burst
    // keeps the main entry until its B leaves (join_responses).
    // A head refused as it enters answers by its own decode: the main entry takes it only now.
    auto local_code =
        windowed
            ? l.b.select(head,
                         l.b.select(head_missed, l.num(p.result_bits, 1), l.num(p.result_bits, 2)),
                         write_local_code())
            : write_local_code();
    if (readers)
      local_code = l.pick(l.both(head, failing), l.num(p.result_bits, 0), local_code);
    const auto bnow = l.b.select(local_b, local_code, bfired);
    Fields live{{"result", bnow}};
    if (network)
      live["response_exclusive"] = l.both(aw.at("lock"), l.both(l.inv(excluded), l.eq(bnow, 0)));
    else if (passthrough)
      live["response_exclusive"] = l.both(
          l.inv(local_b), saved_excl.value_or(exclusive_success(l, bresp, bfault, aw.at("lock"))));
    if (b_tag_match)
      live["tag_match"] = *b_tag_match;
    if (const auto buser = target_user("buser", l.inv(local_b))) {
      if (two_part) {
        const auto saved_u = l.latch("w.b_comp_user", *buser, partial_comp);
        live["user"] = l.b.select(local_b, l.b.constant(p.response_user_bits, 0),
                                  l.b.select(is_match_only, saved_u, *buser));
      } else {
        live["user"] = *buser;
      }
    }
    if (const auto trace = target_btrace(l.inv(local_b))) {
      if (two_part) {
        const auto saved_t = l.latch("w.b_comp_trace", *trace, partial_comp);
        live["trace"] = l.b.select(local_b, zero, l.b.select(is_match_only, saved_t, *trace));
      } else {
        live["trace"] = *trace;
      }
    }
    const auto store = report_only ? l.both(bpush, l.inv(silent)) : bpush;
    bsilent_done = report_only ? l.both(bpush, silent) : zero;
    boffer = {bf, store, live};
    if (p.response_direct)
      boffer.wait = local_b;
    return;
  }
  // A refused burst's code is its own decode, kept in the main entry; only a B or a drained answer
  // is stored.
  const auto answer = l.either(b_complete_fire, drained);
  face.stored = l.b.select(
      reject, write_local_code(),
      l.latch("w.response", l.b.select(b_complete_fire, bfired, write_local_code()), answer));
  if (b_tag_match) {
    const auto held_tm = l.latch("w.response_tag_match", *b_tag_match, bpush);
    face.tag_match = p.write_only ? l.b.select(bf, held_tm, *b_tag_match) : held_tm;
  }
  if (const auto buser = target_user("buser", l.inv(local_b))) {
    ValueId final_u = *buser;
    if (two_part) {
      const auto saved_u = l.latch("w.b_comp_user", *buser, partial_comp);
      final_u = l.b.select(local_b, l.b.constant(p.response_user_bits, 0),
                           l.b.select(is_match_only, saved_u, *buser));
    }
    const auto held_user = l.latch("w.response_user", final_u, bpush);
    bstored_user = p.write_only ? l.b.select(bf, held_user, final_u) : held_user;
  }
  if (const auto trace = target_btrace(l.inv(local_b))) {
    ValueId final_t = *trace;
    if (two_part) {
      const auto saved_t = l.latch("w.b_comp_trace", *trace, partial_comp);
      final_t = l.b.select(local_b, zero, l.b.select(is_match_only, saved_t, *trace));
    }
    const auto held_trace = l.latch("w.response_trace", final_t, bpush);
    bstored_trace = p.write_only ? l.b.select(bf, held_trace, final_t) : held_trace;
  }
  // A write-only target offers its B to the network in the cycle it arrives while no response
  // waits (no read response to alternate with); it is stored only when the network refuses it.
  if (p.write_only) {
    face.through = report_only ? l.both(b_complete_fire, l.inv(silent)) : b_complete_fire;
    face.stored = l.b.select(bf, face.stored, bfired);
  }
  // exclusive_okay of the B: a network exclusive write that passed its
  // monitor and completed without error, or the target's own EXOKAY.
  if (network)
    face.exclusive = l.both(aw.at("lock"), l.both(l.inv(excluded), l.eq(face.stored, 0)));
  else if (passthrough)
    face.exclusive =
        l.latch("w.response_exclusive",
                l.both(l.inv(local_b),
                       saved_excl.value_or(exclusive_success(l, bresp, bfault, aw.at("lock")))),
                bpush);
  // A silent B is dropped here and ends its burst at once.
  auto bstore = report_only ? l.both(bpush, l.inv(silent)) : bpush;
  if (report_only)
    bdone = l.either(bpop, l.both(bpush, silent));
  if (p.write_only) {
    const auto passed = l.both(face.through, operand(bpop));
    bstore = l.both(bstore, l.inv(passed));
    bdone = l.either(bdone, passed);
  }
  const auto head_busy = report_only ? l.inv(l.both(local_b, silent)) : one;
  l.b.update(wb, l.b.select(head, head_busy, l.b.select(bdone, zero, wb)));
  l.b.update(bf, l.b.select(bstore, one, l.b.select(bpop, zero, bf)));
}

void EngineLowering::read_accept() {
  // ---------------- reads ----------------
  if (!p.separate)
    r = request("rreq");
  if (target_id_bits && !several)
    r["target_id"] = descriptor_id(r, 1);
  axi5_field(r, 1);
  // The write descriptor keeps write-only ACE5-Lite fields and AWATOP, and the read descriptor
  // keeps read_op.
  for (const auto *name : {"snoop", "cmo_type", "stash_nid", "stash_lpid"})
    std::erase(descriptor, std::string(name));
  if (atomic_native)
    std::erase(descriptor, std::string("atomic"));
  if (r.contains("cmo"))
    descriptor.emplace_back("cmo");
  if (atomic_native) {
    const auto op4 = l.b.slice(w.at("atomic"), 2, 4);
    const auto is_cmp_lo = l.eq(op4, static_cast<unsigned>(AtomicOp::CompareLow));
    const auto is_cmp_hi = l.eq(op4, static_cast<unsigned>(AtomicOp::CompareHigh));
    const auto is_cmp = l.either(is_cmp_lo, is_cmp_hi);
    const auto single_beat = l.eq(w.at("length"), 0);
    const auto r_size =
        l.pick(l.both(is_cmp, single_beat), l.minus(w.at("size"), l.num(3, 1)), w.at("size"));
    const auto r_len = l.pick(
        is_cmp,
        l.pick(single_beat, l.num(p.packet_len_bits, 0),
               l.zext(l.b.slice(w.at("length"), 1, p.packet_len_bits - 1), p.packet_len_bits)),
        w.at("length"));
    const auto r_addr =
        l.pick(is_cmp_hi, l.either(w.at("address"), l.zext(atomic_half(w), address_bits)),
               w.at("address"));
    for (const auto &name : descriptor) {
      if (name == "address" || name == "start_address")
        w_as_r[name] = r_addr;
      else if (name == "length")
        w_as_r[name] = r_len;
      else if (name == "size")
        w_as_r[name] = r_size;
      else if (name == "burst")
        w_as_r[name] = l.num(2, 1);
      else if (name == "source")
        w_as_r[name] = l.either(w.at("source"), l.num(p.source_bits, 1));
      else if (name == "lock")
        w_as_r[name] = zero;
      else if (name == "cmo")
        w_as_r[name] = l.num(l.width(r.at("cmo")), 0);
      else if (name == "tag")
        w_as_r[name] = p.pair_tag_bits ? l.fit(w.at("pair_tag"), p.tag_bits) : l.num(p.tag_bits, 0);
      else
        w_as_r[name] = w.at(name);
    }
  }
  if (several && p.early_data && !p.align_wrap) {
    // Only one accepted read can still owe AR, so the AR alone keeps these attributes.
    for (const auto *name : {"cache", "protection", "start_address"}) {
      if (!r.contains(name))
        continue;
      issue_inputs[name] = r.at(name);
      std::erase(descriptor, std::string(name));
    }
  }
  rs.resize(depth);
  for (unsigned k = 0; k < depth; ++k) {
    const auto at = "r.slot" + std::to_string(k) + ".";
    for (const auto &name : descriptor) {
      const auto made = k < reader_slots.size() && reader_slots[k].contains(name);
      rs[k][name] = made ? reader_slots[k].at(name) : l.state_like(at + name, r.at(name));
    }
    rejects.push_back(l.state(at + "reject", 1));
    misses.push_back(l.state(at + "miss", 1));
  }
  count = l.state("r.count", count_bits);
  pending = l.state("r.unissued", count_bits);
  qtail = (ilv || atomic_native) && several ? zero : l.state("r.tail", std::max(1U, index_bits));
  qissue = l.state("r.issue", std::max(1U, index_bits));
  // In interleave mode r.full is the joined stage's, and with several bursts each entry counts
  // its own beats.
  rf = ilv ? jfull : l.state("r.full", 1);
  if (!(ilv && several)) {
    rk = l.state("r.beat", p.packet_len_bits);
    ra = l.address_state("r.address", address_bits);
  }
  rspare = single_entry ? zero : l.state("r.spare", 1);
  // A write head word offered here takes the last free entry before a read (one request transport
  // never offers both; behind a merge an older waiting read goes first, read_first).
  // Heads admitted ahead are counted already, so no head here claims an entry.
  auto claim = p.admitted ? zero : l.both(w.at("valid"), l.inv(collecting));
  if (several && !p.admitted)
    claim = l.both(claim, l.inv(head_in));
  read_claim = claim;
  const auto bits = pool_bits + 1;
  const auto claimed = p.one_head   ? zero
                       : p.separate ? l.both(claim, write_turn)
                                    : l.both(claim, l.inv(read_first));
  pool_r = l.below(l.plus(l.fit(pool, bits), l.fit(claimed, bits)), l.b.constant(bits, depth));
  pool_r = l.bind("pool.read_ok", pool_r);
  // Heads admitted ahead of the outlet are counted already.
  // A refused request (answered here) takes an entry like any other head.
  const auto read_ok = p.admitted ? one : pool_r;
  rr_ready = active(read_ok);
  if (several) {
    for (unsigned k = 0; k < depth; ++k) {
      const auto at = "r.slot" + std::to_string(k) + ".";
      if (!atomic_native && reader_slots.empty())
        rvalid.push_back(l.state(at + "valid", 1));
      rissued.push_back(l.state(at + "issued", 1));
      rdone.push_back(l.state(at + "received", 1));
    }
    rcur = l.state("r.current", std::max(1U, index_bits));
    // A read takes the next entry in ring order once it is free and no other read waits for its
    // AR, or the one waiting is passed to the target in this cycle (one AR entry).
    // The occupancy selects empty admission or refill of the sole pending AR.
    // In the refill arm, pending == 1 already supplies the issue qualification.
    const auto ar_room =
        l.b.select(l.eq(pending, 0), one, l.both(l.eq(pending, 1), issue_ready_now()));
    auto room = ilv || atomic_native
                    ? ar_room
                    : l.both(l.both(read_ok, l.inv(pick(l, rvalid, qtail))), ar_room);
    if (ilv || atomic_native) {
      // Interleave or native atomic mode: reads complete in any order, taking the lowest free slot.
      if (!atomic_native) {
        std::vector<ValueId> free;
        std::ranges::transform(rvalid, std::back_inserter(free),
                               [&](ValueId v) { return l.inv(v); });
        ralloc = first_of(l, free, std::max(1U, index_bits));
        room = l.both(room, l.both(read_ok, any_of(l, free)));
      } else {
        room = l.both(room, l.both(read_ok, any_of(l, r_free)));
      }
      age.resize(depth);
      for (unsigned i = 0; i < depth; ++i)
        for (unsigned j = 0; j < depth; ++j)
          age[i].push_back(i < j ? l.state("r.age" + std::to_string(i) + "_" + std::to_string(j), 1)
                                 : zero);
    }
    // With owner flags an exclusive read waits for older reads of its source and AxID, and any read
    // for the exclusive ones.
    if (owned)
      for (unsigned k = 0; k < depth; ++k)
        room = l.both(room, l.inv(l.both(rvalid[k], owner_order(rs[k], rs[k].at("lock"), r))));
    rr_ready = active(room);
  } else {
    // The entry receiving beats runs ahead of the head, whose beat waits in
    // the stage: received counts the entries whose last beat is staged.
    qhead = l.state("r.head", 1);
    qrecv = l.state("r.receive", 1);
    received = l.state("r.received", count_bits);
    front = select_fields(qhead);
    recv = select_fields(qrecv);
    const auto recv_reject = pick(l, rejects, qrecv);
    recv_miss = pick(l, misses, qrecv);
    // A failed target answers every beat left locally.
    recv_rejecting = timeout ? l.either(recv_reject, failed) : recv_reject;
  }
  if (atomic_native) {
    const auto atomic_offer =
        l.both(l.both(w.at("valid"), l.inv(collecting)), l.b.slice(w.at("atomic"), 0, 1));
    rr_ready = l.both(rr_ready, l.inv(atomic_offer));
  }
  if (readers && several) {
    // The target may test its monitor after AW. Protect the reader through
    // the data phase and the write slot's B, including the handoff cycle.
    auto busy = l.both(l.either(admit, head_in), w.at("lock"));
    const auto key = descriptor_id(r, 1);
    busy = l.either(busy, l.every(std::array{wb, l.inv(reject), aw.at("lock"),
                                             l.same(descriptor_id(aw, 0), key)}));
    busy = std::accumulate(ws.begin(), ws.end(), busy, [&](ValueId blocked, const WriteSlot &slot) {
      return l.either(blocked, l.every(std::array{slot.valid, l.inv(slot.local), slot.lock,
                                                  l.same(write_slot_id(slot), key)}));
    });
    for (unsigned k = 0; k < depth; ++k)
      busy = l.either(busy, l.both(rvalid[k], rs[k].at("lock")));
    rr_ready = l.both(rr_ready, l.inv(l.both(r.at("lock"), busy)));
  }
  rr_ready = l.bind("r.ready", rr_ready);
  out("rreq", "ready", rr_ready);
  take_r = l.bind("r.accept", l.both(r.at("valid"), rr_ready));
  if (p.separate)
    l.b.update(write_turn, l.b.select(admit, zero, l.b.select(take_r, one, write_turn)));
  if (p.merged)
    l.b.update(read_first,
               l.b.select(take_r, zero,
                          l.b.select(l.both(r.at("valid"), l.inv(read_claim)), one, read_first)));
  rmiss = miss(r.at("address"), untranslated_req(r));
  rreject = p.write_only ? one : windowed ? l.either(r.at("error"), rmiss) : r.at("error");
  rreject = domain_reject(r, rreject);
  if (indexed)
    rreject = l.either(rreject, unknown_source(r.at("source"), 1));
  if (readers) {
    const auto rreject_eff = timeout ? l.either(rreject, failed) : rreject;
    readers->start(r, id_to_port(descriptor_id(r, 1)), l.both(take_r, l.inv(rreject_eff)));
  }
  // An exclusive read records its reservation at its head; every write that goes to the target
  // drops the reservations it overlaps. With one burst the in-flight pool admits the read only once
  // no write is in flight, so no write can overlap its head. With several, a read changes no
  // reservation while a write that reaches the target overlaps it: the head arriving now, the issue
  // stage's entries and the slots until their B. A write answered locally (failed exclusive, window
  // miss, error, timed-out target) never reaches the target.
  if (network) {
    const auto region = monitor->region(localized(r.at("address")), r.at("length"), r.at("size"));
    const auto line_range = [&](ValueId is_line, ValueId addr, ValueId len, ValueId sz,
                                ValueId bst) {
      const unsigned bytes = p.data_bits / 8;
      return packet_range(
          l, l.pick(is_line, shareable::line_base(l, addr), addr),
          l.pick(is_line, l.num(p.packet_len_bits, shareable::line_length(bytes)), len),
          l.pick(is_line, l.num(3, shareable::line_size(bytes)), sz),
          l.pick(is_line, l.num(2, 1), bst));
    };
    const auto incoming =
        has_dataless_write() && p.axi5_ports.write_zero
            ? line_range(shareable::eq_op(l, w.at("snoop"), write_op_write_zero),
                         localized(w.at("address")), w.at("length"), w.at("size"), w.at("burst"))
            : packet_range(l, localized(w.at("address")), w.at("length"), w.at("size"),
                           w.at("burst"));
    // A failing exclusive write changes nothing: it neither records nor clears. Dataless hints
    // and CMOs clear no reservations; WriteZero clears the whole cache line.
    const auto reaching = has_dataless_write()
                              ? l.both(l.both(head, l.both(l.inv(seen), l.inv(failing))),
                                       l.inv(write_no_clear(w.at("snoop"))))
                              : l.both(head, l.both(l.inv(seen), l.inv(failing)));
    const auto read = l.bind("r.exclusive_read", l.both(take_r, r.at("lock")));
    const auto writes = l.bind("w.exclusive_clear", reaching);
    auto record = read;
    if (several) {
      const auto over = [&](ValueId held, const Fields &f, ValueId address, ValueId size,
                            std::optional<ValueId> is_line = std::nullopt) {
        const auto rng =
            is_line ? line_range(*is_line, localized(address), f.at("length"), size, f.at("burst"))
                    : packet_range(l, localized(address), f.at("length"), size, f.at("burst"));
        return l.both(held, monitor->overlaps(rng, region));
      };
      auto contaminated = l.both(reaching, monitor->overlaps(incoming, region));
      const auto aw_held = has_dataless_write()
                               ? l.both(l.both(wb, l.inv(l.either(reject, excluded))),
                                        l.inv(write_no_clear(aw.at("snoop"))))
                               : l.both(wb, l.inv(l.either(reject, excluded)));
      const auto aw_line =
          has_dataless_write() && p.axi5_ports.write_zero
              ? std::optional{shareable::eq_op(l, aw.at("snoop"), write_op_write_zero)}
              : std::nullopt;
      contaminated =
          l.either(contaminated, over(aw_held, aw, aw.at("address"), aw.at("size"), aw_line));
      contaminated = std::accumulate(
          ws.begin(), ws.end(), contaminated, [&](ValueId any, const WriteSlot &slot) {
            const auto slot_held =
                has_dataless_write()
                    ? l.both(l.both(slot.valid, l.inv(l.either(slot.local, slot.excluded))),
                             l.inv(slot.no_clear))
                    : l.both(slot.valid, l.inv(l.either(slot.local, slot.excluded)));
            const auto slot_line = has_dataless_write() && p.axi5_ports.write_zero
                                       ? std::optional{slot.line_clear}
                                       : std::nullopt;
            return l.either(any, over(slot_held, {{"length", slot.length}, {"burst", slot.burst}},
                                      slot.address, slot.size, slot_line));
          });
      record = l.both(read, l.inv(l.bind("r.exclusive_contaminated", contaminated)));
    }
    monitor->update(record, monitor->key(r), region, writes, incoming);
  }
  if (timeout)
    rreject = l.either(rreject, failed);
}

void EngineLowering::commit_exclusive_reader(ValueId r_fire, ValueId first, ValueId rresp,
                                             ValueId rfault) {
  if (!readers)
    return;
  const auto excl_ok = l.state("r.exclusive_ok", 1);
  const auto beat_ok = exclusive_success(l, rresp, rfault, recv.at("lock"));
  const auto take_excl = l.both(r_fire, recv.at("lock"));
  const auto next_ok = l.b.select(first, beat_ok, l.both(excl_ok, beat_ok));
  const auto clear_ok =
      timeout ? l.either(l.both(take_excl, rlast), failed) : l.both(take_excl, rlast);
  l.b.update(excl_ok, l.b.select(clear_ok, zero, l.b.select(take_excl, next_ok, excl_ok)));
  readers->commit(id_to_port(descriptor_id(recv, 1)), l.both(l.both(take_excl, rlast), next_ok));
}

ValueId EngineLowering::issue_ready_now() {
  // AR in queue order; a rejected entry is passed over without AR, and so is
  // an entry still owing AR at a failed target.
  if (issue_built)
    return issue_ready;
  issue_built = true;
  const auto issuing_reject = pick(l, rejects, qissue);
  const auto has_pending = l.inv(l.eq(pending, 0));
  arvalid = l.both(has_pending, l.inv(issuing_reject));
  if (timeout)
    held_ar = l.state("timeout.arvalid", 1);
  const auto target_arready = in("axi", "arready", 1);
  ar_fire = l.both(active(arvalid), target_arready);
  skip = active(l.both(has_pending, timeout ? l.either(issuing_reject, failed) : issuing_reject));
  // Rejection advances without AR, absorbing the VALID qualifier on READY.
  const auto ready = l.either(target_arready, issuing_reject);
  issue_ready = active(timeout ? l.either(ready, failed) : ready);
  issued = l.bind("r.issued", l.both(has_pending, issue_ready));
  return issue_ready;
}

void EngineLowering::read_issue() {
  issue_ready_now();
  auto issuing = select_fields(qissue);
  for (const auto &[name, input] : issue_inputs)
    issuing[name] = l.latch("r.issue_" + name, input, take_r);
  address_face("ar", issuing, arvalid, target_id_bits ? descriptor_id(issuing, 1) : zero,
               timeout ? std::optional{held_ar} : std::nullopt);
  if (timeout)
    l.b.update(held_ar, l.b.select(failed, l.b.select(operand(ar_fire), zero, held_ar),
                                   l.both(active(arvalid), l.inv(ar_fire))));
}

void EngineLowering::segment_response(ValueId kept) {
  stored_last = l.state("r.response_last", 1);
  purging = zero;
  if (p.align_wrap)
    purging = l.state("r.align_purge", 1);
  beat_stage::ResponseSegment window{l, l.state("r.segment_phase", 2)};
  const auto shown = l.either(l.either(rspare, kept), purging);
  const auto inside = inside_block();
  response_offered = window.offered(rf, stored_last, shown, inside);
  response_cut = window.cut(stored_last, shown, zero, inside);
  rpop = l.both(active(response_offered), in("rrsp", "ready", 1));
  window.advance(rpop, shown, rf, inside);
}

void EngineLowering::update_segment_last(const Stage &stage, ValueId moving, ValueId mload,
                                         ValueId inject) {
  const auto entering =
      p.align_wrap ? l.either(inject, mload) : l.either(stage.to_main, stage.shift);
  const auto tail = p.align_wrap ? l.either(inject, moving) : moving;
  l.b.update(stored_last, l.pick(entering, tail, stored_last));
  if (p.interleave_beats > 1)
    count_block_word(entering, tail);
}

// Position zero is a block boundary. A packet tail resets the position.
ValueId EngineLowering::inside_block() {
  if (p.interleave_beats < 2)
    return zero;
  block_count = l.state("r.join_block", std::bit_width(p.interleave_beats) - 1);
  return l.inv(l.eq(block_count, 0));
}

void EngineLowering::count_block_word(ValueId entering, ValueId last) {
  l.b.update(block_count,
             l.pick(entering, l.pick(last, l.num(l.width(block_count), 0), l.inc(block_count)),
                    block_count));
}

ValueId EngineLowering::atomic_w_unaccepted(unsigned k) {
  if (!several)
    return l.both(r_atomic_r[0], l.both(wb, l.either(wp, l.either(l.inv(wd), wf))));
  const auto in_main =
      l.both(wb, l.both(l.b.slice(aw.at("atomic"), 0, 1),
                        l.both(l.eq(aw_atomic_r_slot, k), l.either(wp, l.either(l.inv(wd), wf)))));
  std::vector<ValueId> slot_r;
  slot_r.reserve(depth);
  std::ranges::transform(ws, std::back_inserter(slot_r), &WriteSlot::atomic_r_slot);
  const auto in_tail = l.both(w_tail_pending, l.eq(pick(l, slot_r, w_tail_slot), k));
  return l.both(r_atomic_r[k], l.either(in_main, in_tail));
}

void EngineLowering::update_atomic_pairs(ValueId r_pop_evt, ValueId r_sil_evt) {
  pair_b_rel = zero;
  pair_r_rel = zero;
  r_any_atomic_pop = zero;
  r_any_atomic_sil = zero;
  for (unsigned k = 0; k < depth; ++k) {
    const auto atomic_into = l.both(head_atomic_r, several ? l.eq(ralloc, k) : one);
    const auto r_pop_k = l.both(r_atomic_r[k], l.both(r_pop_evt, several ? l.eq(rout, k) : one));
    const auto r_sil_k = l.both(r_atomic_r[k], l.both(r_sil_evt, several ? l.eq(rsel, k) : one));
    const auto r_evt = l.either(r_pop_k, r_sil_k);
    const auto b_pop_k = several ? l.both(l.both(bdone, b_out_atomic_ret), l.eq(b_out_r_slot, k))
                                 : l.both(bdone, b_out_atomic_ret);
    const auto b_sil_k =
        several && report_only ? l.both(w_silent_atomic_ret, l.eq(w_silent_r_slot, k)) : zero;
    const auto b_evt_raw = l.either(b_pop_k, b_sil_k);
    const auto b_evt = l.both(r_atomic_b[k], b_evt_raw);
    l.b.update(r_atomic_r[k], l.b.select(atomic_into, one, l.b.select(r_evt, zero, r_atomic_r[k])));
    l.b.update(r_atomic_b[k],
               l.b.select(atomic_into, l.inv(b_evt_raw), l.b.select(b_evt, zero, r_atomic_b[k])));
    pair_b_rel = l.either(pair_b_rel, l.both(b_evt, l.either(l.inv(r_atomic_r[k]), r_evt)));
    pair_r_rel = l.either(pair_r_rel, l.both(r_evt, l.inv(r_atomic_b[k])));
    r_any_atomic_pop = l.either(r_any_atomic_pop, r_pop_k);
    r_any_atomic_sil = l.either(r_any_atomic_sil, r_sil_k);
  }
}

void EngineLowering::watchdog(ValueId rready, ValueId target_rvalid, ValueId receiving,
                              ValueId r_owed) {
  if (!timeout)
    return;
  auto owed = several ? r_owed : l.both(receiving, l.inv(recv_rejecting));
  if (atomic_native && !several)
    owed = l.both(owed, l.inv(atomic_w_unaccepted(0)));
  const auto aw_wait = l.both(active(aw_shown), l.inv(aw_fire));
  const auto w_wait = l.both(wvalid, l.inv(w_fire));
  const auto ar_wait = l.both(active(arvalid), l.inv(ar_fire));
  const auto r_wait = atomic_native ? l.both(l.both(rready, owed), l.inv(target_rvalid))
                                    : l.both(rready, l.inv(target_rvalid));
  const auto r_blocked = l.both(l.both(owed, target_rvalid), l.inv(rready));
  // A target can share its response path and hold off requests until its offered
  // response is accepted. A handshake on an open channel ends only its own wait.
  l.axi_watchdog(failed, timeout, {aw_wait, w_wait, ar_wait, b_wait, r_wait},
                 l.either(b_blocked, r_blocked));
  out("status", "timed_out", failed);
}

EngineLowering::ReadSelection EngineLowering::select_read_burst(ValueId rid) {
  // Receive a whole burst from the oldest matching entry or report SLVERR on the fallback.
  // A local entry waits for all older entries.
  const unsigned width = std::max(1U, index_bits);
  std::vector<ValueId> waiting, from_target, owed_target, matching, rejecting, id_matches;
  for (unsigned k = 0; k < depth; ++k) {
    const auto open = l.both(rvalid[k], l.inv(rdone[k]));
    const auto passed = l.both(skip, l.eq(qissue, k));
    rejecting.push_back(timeout ? l.either(rejects[k], failed) : rejects[k]);
    auto ready_wait = l.either(rissued[k], passed);
    if (atomic_native && timeout)
      ready_wait = l.either(ready_wait, l.both(r_atomic_r[k], failed));
    waiting.push_back(l.both(open, ready_wait));
    from_target.push_back(l.both(l.both(open, rissued[k]), l.inv(rejecting.back())));
    if (atomic_native && timeout)
      owed_target.push_back(l.both(from_target.back(), l.inv(atomic_w_unaccepted(k))));
    const auto match = target_id_bits ? l.b.binary(Op::Equal, descriptor_id(rs[k], 1), rid) : one;
    matching.push_back(target_id_bits ? l.both(from_target.back(), match) : from_target.back());
    id_matches.push_back(match);
  }
  const auto busy = l.inv(l.eq(rk, 0));
  const auto oldest = atomic_native ? oldest_of(waiting) : first_from(l, waiting, qtail, width);
  rlocal = l.bind("r.local", l.b.select(busy, pick(l, rejecting, rcur),
                                        l.both(any_of(l, waiting), pick(l, rejecting, oldest))));
  const auto any_match = any_of(l, matching);
  const auto by_id = atomic_native
                         ? l.b.select(any_match, oldest_of(matching), oldest_of(from_target))
                         : l.b.select(any_match, first_from(l, matching, qtail, width),
                                      first_from(l, from_target, qtail, width));
  // A selected network entry already matched, except the fallback or a burst in progress.
  std::optional<ValueId> received_id_match;
  if (!p.id_route && target_id_bits > flow_bits)
    received_id_match = l.b.select(busy, pick(l, id_matches, rcur), any_match);
  rsel = l.bind("r.select", l.b.select(busy, rcur, l.b.select(rlocal, oldest, by_id)));
  recv = select_fields(rsel);
  recv_miss = pick(l, misses, rsel);
  recv_rejecting = rlocal;
  const auto receiving = l.either(busy, any_of(l, waiting));
  const auto r_owed = atomic_native && timeout ? any_of(l, owed_target) : any_of(l, from_target);
  const auto target_ready = l.either(busy, any_of(l, from_target));
  return {receiving, target_ready, r_owed, received_id_match};
}

// WRAP read alignment sits between the stage's spare and main entries: a beat moving into the
// main entry (from the spare entry, else as it arrives) that is an aligned read's first beat
// answers its lanes from the start address up and holds the lanes below, with its result,
// address, entry and user field; after that read's last target beat the next main entry load
// is the held answer, the packet's last word, while the spare entry and the arriving beat wait.
void EngineLowering::read_receive() {
  local_error_states();
  // The receiving entry's beats: R from the target once issued, or local
  // beats, while the stage's spare entry is free (behind a merge: while its one entry is free or
  // leaves in this cycle).
  const auto rid = target_id_bits ? id_from_port(in("axi", "rid", target_id_bits)) : zero;
  ReadSelection sel{};
  if (several) {
    sel = select_read_burst(rid);
  } else {
    auto recv_ok =
        l.both(l.inv(l.b.binary(Op::Equal, count, received)), l.either(l.eq(pending, 0), skip));
    if (atomic_native)
      recv_ok = l.both(recv_ok,
                       l.either(l.inv(r_atomic_r[0]), l.either(r_atomic_issued, recv_rejecting)));
    sel = {recv_ok, one, zero, std::nullopt};
  }
  const auto receiving = sel.receiving;
  const auto target_ready = sel.target_ready;
  const auto r_owed = sel.r_owed;
  const auto received_id_match = sel.id_match;
  if (!segment) {
    rpop = l.both(active(rf), l.both(in("rrsp", "ready", 1), l.inv(zero)));
  }
  // Behind the response merger an R beat in the main entry that it does not offer also holds
  // RREADY low.
  const auto held =
      several && p.merger_hints && !p.merged
          ? l.either(rspare,
                     l.both(rf, l.inv(l.b.input("nl_hint_read_picked", 1, "hint", "read_picked"))))
          : rspare;
  auto read_room =
      active(l.both(receiving, single_entry ? l.either(l.inv(rf), rpop) : l.inv(held)));
  auto rready = l.both(read_room, l.both(target_ready, l.inv(recv_rejecting)));
  out("axi", "rready", timeout ? l.either(rready, active(failed)) : rready);
  const auto rvalid_input = in("axi", "rvalid", 1);
  auto r_fire = l.both(rready, rvalid_input);
  // With several bursts a silent beat waits for the stage to empty, so that the burst it completes
  // is the queue head and its drop never meets the pop of a staged last beat.
  const auto local_room =
      several && report_only ? l.both(read_room, l.inv(l.both(silent, rf))) : read_room;
  rpush = l.bind("r.push", l.either(r_fire, l.both(local_room, recv_rejecting)));
  local_error_now = local_error_word();
  rlast = l.bind("r.last", l.either(local_error_now, l.b.binary(Op::Equal, rk, recv.at("length"))));
  auto rlast_bad = l.inv(l.b.binary(Op::Equal, in("axi", "rlast", 1), rlast));
  auto rid_bad = zero;
  if (target_id_bits)
    rid_bad = l.inv(received_id_match ? *received_id_match
                                      : l.b.binary(Op::Equal, rid, descriptor_id(recv, 1)));
  watchdog(rready, rvalid_input, receiving, r_owed);
  // Target mode keeps the response and fault for the EXOKAY decision.
  const auto rresp = in("axi", "rresp", p.rresp_bits);
  const auto rfault = l.either(recv_rejecting, l.either(rid_bad, rlast_bad));
  auto rcode =
      l.bind("r.result",
             passthrough ? result(l, rresp, rfault, recv.at("lock"), p.result_bits, pri_desc(recv),
                                  p.axi5_ports.prefetch, p.axi5_ports.shareable_cache, false)
                         : result(l, rresp, rfault, std::nullopt, p.result_bits, pri_desc(recv),
                                  p.axi5_ports.prefetch, p.axi5_ports.shareable_cache, false));
  if (windowed)
    rcode = l.b.select(recv_miss, l.b.constant(p.result_bits, 1), rcode);
  const auto data_ok = read_data_ok(rresp, rfault);
  auto rdata = in("axi", "rdata", p.data_bits);
  std::optional<ValueId> rgranules;
  if (target_mte) {
    const auto gbits = tag_granules_width(p.data_bits / 8, true);
    const auto rtag = in("axi", "rtag", gbits);
    if (p.memory_tags)
      rgranules = l.b.select(read_payload(data_ok), rtag, l.num(gbits, 0));
  }
  echo_inputs();
  const auto rgroups = read_groups(data_ok);
  const auto groups_of = [&](ValueId mask) {
    return groups::gather(l, mask, p.data_bits / 8, p.data_user_bits_per_byte);
  };
  const auto first = l.eq(rk, 0);
  commit_exclusive_reader(r_fire, first, rresp, rfault);
  current = l.b.select(first, recv.at("address"), ra);
  // A silent beat is dropped here; the burst still advances.
  auto kept = report_only ? l.both(rpush, l.inv(silent)) : rpush;
  Stage rs_stage{};
  ValueId aligned_first{}, aligned_tail{}, mload{}, inject{};
  if (segment)
    segment_response(kept);
  if (single_entry)
    l.b.update(rf, l.b.select(kept, one, l.b.select(rpop, zero, rf)));
  else if (!p.align_wrap)
    rs_stage = stage(l, rf, rspare, kept, rpop);
  else {
    if (!segment)
      purging = l.state("r.align_purge", 1);
    const auto opening = l.either(l.inv(rf), rpop);
    inject = l.both(opening, purging);
    const auto shift = l.both(opening, l.both(l.inv(purging), rspare));
    const auto to_main = l.both(opening, l.both(l.inv(purging), l.both(l.inv(rspare), kept)));
    const auto to_spare = l.both(kept, l.inv(to_main));
    rs_stage = Stage{to_main, to_spare, shift};
    mload = l.either(shift, to_main);
    l.b.update(rf, l.b.select(l.either(inject, mload), one, l.b.select(rpop, zero, rf)));
    l.b.update(rspare, l.b.select(to_spare, one, l.b.select(shift, zero, rspare)));
  }
  local_error_load(kept, rs_stage);
  // The value moving into the main entry: the spare entry's, else the arriving one.
  const auto candidate = [&](const std::string &spare_name, ValueId value) {
    return l.b.select(rspare, l.latch(spare_name, value, rs_stage.to_spare), value);
  };
  ValueId below{};
  ValueId align_index = zero, purge_index = zero;
  if (p.align_wrap) {
    const unsigned lanes = p.data_bits / 8, lw = static_cast<unsigned>(std::bit_width(lanes)) - 1;
    const auto arriving_below =
        l.b.unary(Op::BitNot,
                  l.shl(l.b.unary(Op::BitNot, l.num(lanes, 0), lanes),
                        l.b.slice(recv.at("start_address"), 0, lw), lanes - 1),
                  lanes);
    const auto aligned = timeout && p.timeout_error_on_expiry
                             ? completion_alignment()
                             : l.both(aligning(recv), l.inv(recv_rejecting));
    below = strobe_lanes(l.b, candidate("r.spare_align_below", arriving_below), lanes);
    const auto cand_aligned = candidate("r.spare_aligned", aligned);
    aligned_first = l.both(cand_aligned, candidate("r.spare_align_first", first));
    aligned_tail = l.both(cand_aligned, candidate("r.spare_align_tail", rlast));
    l.b.update(purging,
               l.b.select(inject, zero, l.b.select(l.both(mload, aligned_tail), one, purging)));
    align_index = several ? candidate("r.spare_align_index", rsel) : zero;
    purge_index = l.latch("r.align_index", align_index, l.both(mload, aligned_tail));
    align_save = l.both(mload, aligned_first);
    align_into = align_index;
  }
  // A main entry field: the held answer's value on injection (held: latched from the aligned
  // first beat), else the candidate (transformed by load) as it moves in.
  const auto entry = [&](const std::string &name, const std::string &spare, ValueId value,
                         std::optional<ValueId> held = std::nullopt,
                         const std::function<ValueId(ValueId)> &load = {}) {
    if (single_entry)
      return l.latch(name, value, kept);
    if (segment && name == "r.response_last") {
      auto moving = candidate(spare, value);
      if (load && p.align_wrap)
        moving = load(moving);
      update_segment_last(rs_stage, moving, mload, inject);
      return stored_last;
    }
    if (!p.align_wrap)
      return staged(l, rs_stage, name, spare, value);
    const auto main = l.state_like(name, value);
    auto moving = candidate(spare, value);
    auto inject_value = held.value_or(zero);
    if (!held) {
      // Held in the field's own form (a global address keeps its stored width).
      const auto captured = name == "r.data"        ? l.both(moving, below)
                            : name == "r.data_user" ? l.both(moving, groups_of(below))
                                                    : moving;
      inject_value = align_word(name, captured, align_save, align_index, purge_index);
    }
    if (load)
      moving = load(moving);
    l.b.update(main, l.b.select(inject, inject_value, l.b.select(mload, moving, main)));
    return main;
  };
  rexclusive = passthrough ? entry("r.response_exclusive", "r.spare_exclusive",
                                   exclusive_success(l, rresp, rfault, recv.at("lock")), zero)
                           : zero;
  stored_result = entry("r.response", "r.spare_response", rcode);
  stored_data =
      entry("r.data", "r.spare_data",
            l.b.select(read_payload(data_ok), rdata, l.b.constant(p.data_bits, 0)), std::nullopt,
            [&](ValueId moving) {
              // The aligned first beat keeps its lanes below the start address for the held answer.
              return l.b.select(aligned_first,
                                l.both(moving, l.b.unary(Op::BitNot, below, p.data_bits)), moving);
            });
  if (rgroups)
    stored_groups =
        entry("r.data_user", "r.spare_data_user", *rgroups, std::nullopt, [&](ValueId moving) {
          return l.b.select(aligned_first,
                            l.both(moving, groups_of(l.b.unary(Op::BitNot, below, p.data_bits))),
                            moving);
        });
  if (rgranules)
    stored_granules = entry("r.granules", "r.spare_granules", *rgranules);
  stored_first = entry("r.response_first", "r.spare_first", first, zero);
  // An aligned read's last target beat is not its packet's last word: the held answer is.
  stored_last = entry("r.response_last", "r.spare_last", rlast, one,
                      [&](ValueId moving) { return l.both(moving, l.inv(aligned_tail)); });
  stored_addr = entry("r.response_address", "r.spare_address", l.global(current));
  // The entry of each staged beat names its response fields.
  if (several) {
    rout = entry("r.response_index", "r.spare_index", rsel);
    front = select_fields(rout);
  }
  // Every beat of a packet carries the target's RUSER of its first beat.
  if (const auto user = target_user("ruser", r_fire)) {
    const auto user_head = l.state("r.user_head", p.response_user_bits);
    l.b.update(user_head, l.b.select(l.both(rpush, first), *user, user_head));
    stored_user = entry("r.response_user", "r.spare_user", l.b.select(first, *user, user_head));
  }
  complete = l.both(rpush, rlast);
  pop = l.bind("r.pop", l.both(rpop, stored_last));
  if (report_only)
    pop = l.either(pop, l.both(complete, silent));
}

void EngineLowering::read_update() {
  align_valid();
  auto advance_pointer = [&](ValueId pointer) {
    return l.b.select(l.eq(pointer, depth - 1),
                      l.b.constant(l.b.ir.values.at(pointer.index).width, 0), l.inc(pointer));
  };
  for (unsigned k = 0; k < depth; ++k) {
    if (atomic_native) {
      const auto read_write = l.both(take_r, several ? l.eq(ralloc, k) : l.eq(qtail, k));
      const auto atomic_write = l.both(head_atomic_r, several ? l.eq(ralloc, k) : one);
      for (const auto &name : descriptor)
        l.b.update(rs[k].at(name), l.b.select(atomic_write, w_as_r.at(name),
                                              l.b.select(read_write, r.at(name), rs[k].at(name))));
      l.b.update(rejects[k], l.b.select(atomic_write, head_atomic_reject,
                                        l.b.select(read_write, rreject, rejects[k])));
      l.b.update(misses[k],
                 l.b.select(atomic_write, head_missed,
                            l.b.select(read_write, l.either(rmiss, r.at("error")), misses[k])));
    } else {
      const auto write = l.both(take_r, l.eq(qtail, k));
      for (const auto &name : descriptor)
        l.b.update(rs[k].at(name), l.b.select(write, r.at(name), rs[k].at(name)));
      l.b.update(rejects[k], l.b.select(write, rreject, rejects[k]));
      l.b.update(misses[k], l.b.select(write, l.either(rmiss, r.at("error")), misses[k]));
    }
  }
  if (several && atomic_native) {
    l.b.update(qissue, l.b.select(take_r, ralloc, qissue));
    for (unsigned i = 0; i < depth; ++i)
      for (unsigned j = i + 1; j < depth; ++j) {
        const auto write_i = l.both(l.either(take_r, head_atomic_r), l.eq(ralloc, i));
        const auto write_j = l.both(l.either(take_r, head_atomic_r), l.eq(ralloc, j));
        l.b.update(age[i][j], l.b.select(write_j, one, l.b.select(write_i, zero, age[i][j])));
      }
  } else {
    l.b.update(qtail, l.b.select(take_r, advance_pointer(qtail), qtail));
    l.b.update(qissue, l.b.select(issued, advance_pointer(qissue), qissue));
  }
  const auto bump = [&](ValueId reg, ValueId up, ValueId down) {
    l.b.update(reg, l.b.select(l.both(up, l.inv(down)), l.inc(reg),
                               l.b.select(l.both(down, l.inv(up)), l.dec(reg), reg)));
  };
  bump(count, l.bind("sva/r.admit", atomic_native ? l.either(take_r, head_atomic_r) : take_r),
       l.bind("sva/r.release", pop));
  bump(pending, take_r, issued);
  if (several) {
    // An entry frees as its last staged beat leaves, or as a silent burst completes.
    const auto popped = l.both(rpop, stored_last);
    const auto silent_done = report_only ? l.both(complete, silent) : zero;
    for (unsigned k = 0; k < depth; ++k) {
      const auto read_write = l.both(take_r, atomic_native ? l.eq(ralloc, k) : l.eq(qtail, k));
      const auto atomic_write = atomic_native ? l.both(head_atomic_r, l.eq(ralloc, k)) : zero;
      const auto write = atomic_native ? l.either(read_write, atomic_write) : read_write;
      const auto freed =
          l.either(l.both(popped, l.eq(rout, k)), l.both(silent_done, l.eq(rsel, k)));
      l.b.update(rvalid[k], l.b.select(write, one, l.b.select(freed, zero, rvalid[k])));
      auto now_issued = l.both(issued, l.eq(qissue, k));
      if (atomic_native)
        now_issued =
            l.either(now_issued, l.both(aw_fire, l.both(wb, l.both(l.b.slice(aw.at("atomic"), 0, 1),
                                                                   l.eq(aw_atomic_r_slot, k)))));
      l.b.update(rissued[k],
                 atomic_native ? l.b.select(atomic_write, head_atomic_reject,
                                            l.b.select(read_write, zero,
                                                       l.b.select(now_issued, one, rissued[k])))
                               : l.b.select(write, zero, l.b.select(now_issued, one, rissued[k])));
      l.b.update(rdone[k], l.b.select(write, zero,
                                      l.b.select(l.both(complete, l.eq(rsel, k)), one, rdone[k])));
    }
    l.b.update(rcur, l.b.select(rpush, rsel, rcur));
  } else {
    l.b.update(qhead, l.b.select(pop, advance_pointer(qhead), qhead));
    l.b.update(qrecv, l.b.select(complete, advance_pointer(qrecv), qrecv));
    bump(received, complete, pop);
    if (atomic_native)
      l.b.update(r_atomic_issued, l.b.select(head_atomic_r, head_atomic_reject,
                                             l.b.select(aw_fire, one, r_atomic_issued)));
  }
  if (atomic_native)
    update_atomic_pairs(l.both(rpop, stored_last), report_only ? l.both(complete, silent) : zero);
  l.b.update(
      rk, l.b.select(rpush, l.b.select(rlast, l.b.constant(p.packet_len_bits, 0), l.inc(rk)), rk));
  l.b.update(ra, l.b.select(rpush, advance(l, current, recv, sizes), ra));
  auto coded = stored_result, coded_data = stored_data;
  auto face_first = stored_first, face_address = stored_addr;
  local_error_face(front, coded, coded_data, face_first, face_address);
  auto face_groups = stored_groups;
  if (face_groups && p.failure_classes)
    face_groups = l.b.select(local_error_on, l.num(l.width(*face_groups), 0), *face_groups);
  auto face_granules = stored_granules;
  if (face_granules && p.failure_classes)
    face_granules = l.b.select(local_error_on, l.num(l.width(*face_granules), 0), *face_granules);
  // exclusive_okay of each beat: a network exclusive read beat without
  // error, or the target's own EXOKAY.
  if (network)
    rexclusive = l.both(front.at("lock"), l.eq(coded, 0));
  response_face("rrsp", front, segment ? response_offered : rf, face_address, coded, face_first,
                stored_last, coded_data, rexclusive, stored_user, face_groups, std::nullopt,
                face_granules);
  if (segment)
    l.b.output("nl_hint_cut", l.both(response_offered, response_cut), "hint", "cut");
  if (p.response_run_bits)
    l.b.output("nl_hint_wrap_end",
               burst_run_end(l, front, face_address, p.data_bits, p.response_run_bits), "hint",
               "wrap_end");
}

// Interleave mode: the oldest entry of a set (index 0 when the set is empty).
ValueId EngineLowering::oldest_of(const std::vector<ValueId> &set) {
  const auto older = [&](unsigned j, unsigned k) { return j < k ? age[j][k] : l.inv(age[k][j]); };
  std::vector<ValueId> first;
  for (unsigned k = 0; k < depth; ++k) {
    auto any_older = zero;
    for (unsigned j = 0; j < depth; ++j)
      if (j != k)
        any_older = l.either(any_older, l.both(set[j], older(j, k)));
    first.push_back(l.both(set[k], l.inv(any_older)));
  }
  return first_of(l, first, std::max(1U, index_bits));
}

// Interleave mode: the joined stage's registers that the B and R sides read before it is built:
// it holds a word (r.full), a B (r.out_write), and the word's last flag (r.response_last, one for
// a B).
void EngineLowering::join_states() {
  if (p.response_direct) {
    // No stage: the merge's word is the response word (join_responses gives it its last flag).
    jfull = jwrite = zero;
    local_error_on = zero;
    return;
  }
  local_error_states();
  jfull = l.state("r.full", 1);
  jwrite = p.separate ? zero : l.state("r.out_write", 1);
  jlast = l.state("r.response_last", 1);
}

// The address of beat `index` of the read descriptor d: its start for FIXED, start plus beat
// times the beat size for INCR, the same inside the wrap container for WRAP (as advance()
// steps it beat by beat).
ValueId EngineLowering::beat_address(const Fields &d, ValueId index) {
  const auto start = d.at("address");
  const auto bits = l.b.ir.values.at(start.index).width;
  const auto zero_word = l.b.constant(bits, 0);
  const auto offset = l.shl(l.fit(index, bits), d.at("size"), sizes - 1);
  const auto next = l.b.binary(Op::Subtract, start, l.b.binary(Op::Subtract, zero_word, offset));
  auto span = l.b.unary(Op::ZeroExtend, d.at("length"), bits);
  span = l.b.binary(Op::Subtract, span, l.b.constant(bits, (std::uint64_t{1} << bits) - 1));
  auto scaled = span;
  for (unsigned i = 1; i < sizes; ++i) {
    span = l.b.binary(Op::Subtract, span, l.b.binary(Op::Subtract, zero_word, span));
    scaled = l.b.select(l.eq(d.at("size"), i), span, scaled);
  }
  const auto mask = l.dec(scaled);
  const auto wrapped =
      l.b.binary(Op::BitOr, l.b.binary(Op::BitAnd, start, l.b.unary(Op::BitNot, mask, bits)),
                 l.b.binary(Op::BitAnd, next, mask));
  return l.global(
      l.b.select(l.eq(d.at("burst"), 0), start, l.b.select(l.eq(d.at("burst"), 2), wrapped, next)));
}

// Interleave mode, read side: an R beat names its read by RID (the oldest read of that target ID
// not yet received), whatever read the previous beat belonged to; each read entry counts its own
// beats. A rejected read streams its local beats, from its first to its last, once every older
// read is received (also in the cycle it is passed over). Beats enter the R pipe.
void EngineLowering::read_receive_joined() {
  ValueId receiving{}, target_ready = one, beat_now{}, r_owed = zero;
  const auto rid = target_id_bits ? id_from_port(in("axi", "rid", target_id_bits)) : zero;
  std::optional<ValueId> received_id_match;
  if (several) {
    std::vector<ValueId> waiting, from_target, owed_target, matching, rejecting;
    for (unsigned k = 0; k < depth; ++k) {
      const auto open = l.both(rvalid[k], l.inv(rdone[k]));
      const auto passed = l.both(skip, l.eq(qissue, k));
      rejecting.push_back(timeout ? l.either(rejects[k], failed) : rejects[k]);
      auto ready_wait = l.either(rissued[k], passed);
      if (atomic_native && timeout)
        ready_wait = l.either(ready_wait, l.both(r_atomic_r[k], failed));
      waiting.push_back(l.both(open, ready_wait));
      from_target.push_back(l.both(l.both(open, rissued[k]), l.inv(rejecting.back())));
      if (atomic_native && timeout)
        owed_target.push_back(l.both(from_target.back(), l.inv(atomic_w_unaccepted(k))));
      matching.push_back(
          target_id_bits
              ? l.both(from_target.back(), l.b.binary(Op::Equal, descriptor_id(rs[k], 1), rid))
              : from_target.back());
      rbeat.push_back(l.state("r.slot" + std::to_string(k) + ".beat", p.packet_len_bits));
    }
    const auto oldest = oldest_of(waiting);
    // A local stream in progress keeps the entry it started.
    const auto streaming = l.both(l.inv(l.eq(pick(l, rbeat, rcur), 0)), pick(l, rejecting, rcur));
    rlocal = l.bind("r.local",
                    l.either(streaming, l.both(any_of(l, waiting), pick(l, rejecting, oldest))));
    const auto any_match = any_of(l, matching);
    const auto by_id = l.b.select(any_match, oldest_of(matching), oldest_of(from_target));
    // An interleaved network beat selects its entry by this match on every beat.
    if (!p.id_route && target_id_bits > flow_bits)
      received_id_match = any_match;
    rsel = l.bind("r.select", l.b.select(streaming, rcur, l.b.select(rlocal, oldest, by_id)));
    recv = select_fields(rsel);
    recv_miss = pick(l, misses, rsel);
    recv_rejecting = rlocal;
    receiving = l.either(streaming, any_of(l, waiting));
    target_ready = any_of(l, from_target);
    r_owed = atomic_native && timeout ? any_of(l, owed_target) : target_ready;
    beat_now = pick(l, rbeat, rsel);
  } else {
    const auto single_receiving =
        l.both(l.inv(l.b.binary(Op::Equal, count, received)), l.either(l.eq(pending, 0), skip));
    receiving = atomic_native
                    ? l.both(single_receiving, l.either(l.inv(r_atomic_r[0]),
                                                        l.either(r_atomic_issued, recv_rejecting)))
                    : single_receiving;
    beat_now = rk;
  }
  purging = zero;
  if (p.align_wrap)
    purging = l.state("r.align_purge", 1);
  // Behind a merge with several reads, its stored beats hold the R stage in the same way.
  const auto held_back = p.merged && several && !p.response_direct
                             ? l.b.input("nl_hint_read_stored", 1, "hint", "read_stored")
                             : purging;
  auto read_room = active(l.both(receiving, l.inv(l.either(rspare, held_back))));
  auto rready = l.both(read_room, l.both(target_ready, l.inv(recv_rejecting)));
  out("axi", "rready", timeout ? l.either(rready, active(failed)) : rready);
  const auto rvalid_input = in("axi", "rvalid", 1);
  auto r_fire = l.both(rready, rvalid_input);
  // With several bursts a silent beat waits until no R waits in the pipe or the joined stage.
  const auto local_room =
      several && report_only
          ? l.both(read_room, l.inv(l.both(silent, l.either(rspare, l.both(jfull, l.inv(jwrite))))))
          : read_room;
  rpush = l.bind("r.push", l.either(r_fire, l.both(local_room, recv_rejecting)));
  local_error_now = local_error_word();
  rlast = l.bind("r.last",
                 l.either(local_error_now, l.b.binary(Op::Equal, beat_now, recv.at("length"))));
  auto rlast_bad = l.inv(l.b.binary(Op::Equal, in("axi", "rlast", 1), rlast));
  auto rid_bad = zero;
  if (target_id_bits)
    rid_bad = l.inv(received_id_match ? *received_id_match
                                      : l.b.binary(Op::Equal, rid, descriptor_id(recv, 1)));
  watchdog(rready, rvalid_input, receiving, several ? r_owed : target_ready);
  const auto rresp = in("axi", "rresp", p.rresp_bits);
  const auto rfault = l.either(recv_rejecting, l.either(rid_bad, rlast_bad));
  auto rcode =
      l.bind("r.result",
             passthrough ? result(l, rresp, rfault, recv.at("lock"), p.result_bits, pri_desc(recv),
                                  p.axi5_ports.prefetch, p.axi5_ports.shareable_cache, false)
                         : result(l, rresp, rfault, std::nullopt, p.result_bits, pri_desc(recv),
                                  p.axi5_ports.prefetch, p.axi5_ports.shareable_cache, false));
  if (windowed)
    rcode = l.b.select(recv_miss, l.b.constant(p.result_bits, 1), rcode);
  const auto data_ok = read_data_ok(rresp, rfault);
  const auto rdata = in("axi", "rdata", p.data_bits);
  std::optional<ValueId> rgranules;
  if (target_mte) {
    const auto gbits = tag_granules_width(p.data_bits / 8, true);
    const auto rtag = in("axi", "rtag", gbits);
    if (p.memory_tags)
      rgranules = l.b.select(
          read_payload(p.failure_classes ? piece_count::read_result_ok(l, rcode, p.extended_read_ok)
                                         : data_ok),
          rtag, l.num(gbits, 0));
  }
  echo_inputs();
  const auto rgroups = read_groups(p.failure_classes && p.carry_groups
                                       ? piece_count::read_result_ok(l, rcode, p.extended_read_ok)
                                       : data_ok);
  const auto first = l.eq(beat_now, 0);
  commit_exclusive_reader(r_fire, first, rresp, rfault);
  current = several ? beat_address(recv, beat_now) : l.b.select(first, recv.at("address"), ra);
  auto kept = report_only ? l.both(rpush, l.inv(silent)) : rpush;
  const auto entry_of = [&](unsigned k) { return several ? l.eq(rsel, k) : one; };
  const auto code = rcode;
  Fields live{{"result", code},
              {"data", l.b.select(read_payload(p.failure_classes ? piece_count::read_result_ok(
                                                                       l, code, p.extended_read_ok)
                                                                 : data_ok),
                                  rdata, l.b.constant(p.data_bits, 0))},
              {"first", first},
              {"last", rlast},
              {"address", l.global(current)}};
  if (rgroups)
    live["data_user"] = *rgroups;
  if (rgranules)
    live["granules"] = *rgranules;
  if (several)
    live["index"] = rsel;
  if (p.failure_classes)
    live["local_error"] = local_error_now;
  if (passthrough)
    live["exclusive"] = exclusive_success(l, rresp, rfault, recv.at("lock"));
  else if (network)
    live["exclusive"] = l.both(recv.at("lock"), l.eq(code, 0));
  // Every beat of a read carries the target's RUSER of its first beat.
  if (const auto user = target_user("ruser", r_fire)) {
    std::vector<ValueId> user_heads;
    for (unsigned k = 0; k < (several ? depth : 1); ++k)
      user_heads.push_back(
          l.state(several ? "r.slot" + std::to_string(k) + ".user_head" : "r.user_head",
                  p.response_user_bits));
    const auto head_user = several ? pick(l, user_heads, rsel) : user_heads.front();
    for (unsigned k = 0; k < user_heads.size(); ++k)
      l.b.update(user_heads[k],
                 l.b.select(l.both(l.both(rpush, first), entry_of(k)), *user, user_heads[k]));
    live["user"] = l.b.select(first, *user, head_user);
  }
  if (p.align_wrap) {
    const auto aligned = timeout && p.timeout_error_on_expiry
                             ? completion_alignment()
                             : l.both(aligning(recv), l.inv(recv_rejecting));
    const auto aligned_first = l.both(rpush, l.both(first, aligned));
    const auto aligned_tail = l.both(rpush, l.both(rlast, aligned));
    const unsigned lanes = p.data_bits / 8;
    const unsigned lw = static_cast<unsigned>(std::bit_width(lanes)) - 1;
    const auto below =
        strobe_lanes(l.b,
                     l.b.unary(Op::BitNot,
                               l.shl(l.b.unary(Op::BitNot, l.num(lanes, 0), lanes),
                                     l.b.slice(recv.at("start_address"), 0, lw), lanes - 1),
                               lanes),
                     lanes);
    const auto raw_data = live.at("data");
    live["data"] =
        l.b.select(l.both(first, aligned),
                   l.both(raw_data, l.b.unary(Op::BitNot, below, p.data_bits)), raw_data);
    const auto group_mask = [&](ValueId mask) {
      return groups::gather(l, mask, lanes, p.data_user_bits_per_byte);
    };
    const auto raw_groups = rgroups.value_or(zero);
    if (rgroups)
      live["data_user"] = l.b.select(
          l.both(first, aligned),
          l.both(raw_groups, group_mask(l.b.unary(Op::BitNot, below, p.data_bits))), raw_groups);
    live["last"] = l.both(live.at("last"), l.inv(aligned));
    const auto inject = l.both(purging, l.inv(rspare));
    l.b.update(purging, l.b.select(inject, zero, l.b.select(aligned_tail, one, purging)));
    const auto index = several ? rsel : zero;
    const auto purge_index = l.latch("r.align_index", index, aligned_tail);
    align_save = aligned_first;
    align_into = index;
    Fields offered;
    for (const auto &[name, value] : live) {
      if (name == "first" || name == "last" || name == "local_error") {
        offered[name] = l.b.select(inject, name == "last" ? one : zero, value);
        continue;
      }
      const auto captured = name == "data"        ? l.both(raw_data, below)
                            : name == "data_user" ? l.both(raw_groups, group_mask(below))
                                                  : value;
      const auto held = align_word(name, captured, aligned_first, index, purge_index);
      offered[name] = l.b.select(inject, held, value);
      if (name == "address")
        offered[name] = l.global(offered[name]);
    }
    roffer = {rspare, l.either(kept, inject), offered};
  } else {
    roffer = {rspare, kept, live};
  }
  complete = l.both(rpush, rlast);
}

void EngineLowering::bypass_write_response() {
  // Keep the registered ready and the two B entries of the staged join on the write path.
  // A direct outlet passes a B through its existing one-entry pipe.
  const auto &o = boffer;
  const auto valid = p.response_direct ? l.either(o.full, o.through(l)) : bf;
  bdone = l.both(active(valid), in("wrsp", "ready", 1));
  const auto hold = p.response_direct ? Stage{} : stage(l, bf, o.full, o.push, bdone);
  const auto load = p.response_direct ? l.both(o.push, l.inv(bdone)) : zero;
  Fields fields = several ? Fields{} : aw;
  for (const auto &[name, value] : o.live) {
    const auto stem = "w.rsp." + name;
    if (p.response_direct) {
      const auto saved = l.latch("w.rsp_spare." + name, value, load);
      fields[name] = l.b.select(o.full, saved, value);
    } else {
      fields[name] = staged(l, hold, stem, "w.rsp_spare." + name, value);
    }
  }
  // A waiting answer enters the pipe although it is not offered yet.
  if (p.response_direct)
    l.b.update(o.full, l.both(o.wait ? l.either(o.full, o.push) : valid, l.inv(bdone)));
  const auto get = [&](const std::string &name) -> std::optional<ValueId> {
    const auto found = fields.find(name);
    return found == fields.end() ? std::nullopt : std::optional{found->second};
  };
  const auto address = several ? l.global(fields.at("address")) : aw.at("address");
  response_face("wrsp", fields, valid, address, fields.at("result"), one, one,
                l.b.constant(p.data_bits, 0), get("response_exclusive").value_or(zero), get("user"),
                b_groups(get("trace")), get("tag_match"));
  if (!several) {
    bdone = l.either(bdone, bsilent_done);
    l.b.update(wb, l.b.select(head, one, l.b.select(bdone, zero, wb)));
  }
}

EngineLowering::ResponseJoin EngineLowering::choose_response(const Fields &word, ValueId read_valid,
                                                             ValueId write_valid) {
  ResponseJoin join{p.response_direct || p.interleave_beats > 1, one, {}, {}, std::nullopt};
  if (p.separate)
    return join;
  using enum beat_stage::ResponsePhase;
  join.mid = l.state("r.join_mid", 1);
  auto starts = l.inv(join.mid);
  if (several) {
    join.index = l.state("r.join_index", std::max(1U, index_bits));
    starts = l.either(starts, l.inv(l.b.binary(Op::Equal, word.at("index"), *join.index)));
  }
  join.phase = l.state("r.merge_phase", 3);
  const auto available = l.inv(l.both(l.eq(join.phase, ReadBoundary), l.both(write_valid, starts)));
  join.read = l.pick(beat_stage::read_owned(l.b, join.phase), one,
                     l.pick(l.eq(join.phase, WriteResponse), zero, l.both(read_valid, available)));
  return join;
}

void EngineLowering::advance_response(const ResponseJoin &join, ValueId last, ValueId write_valid,
                                      ValueId taken, ValueId room) {
  using enum beat_stage::ResponsePhase;
  const auto block_end = p.interleave_beats > 1 ? l.eq(block_count, p.interleave_beats - 1) : zero;
  const auto num = [&](beat_stage::ResponsePhase p) { return l.num(3, p); };
  const auto boundary = l.pick(taken, num(ReadBoundary), num(Available));
  const auto reading =
      join.hold
          ? l.pick(taken, l.pick(l.either(last, block_end), num(ReadBoundary), num(ReadTransfer)),
                   num(ReadPacket))
          : boundary;
  const auto writing = l.pick(write_valid, l.pick(room, num(Available), num(WriteResponse)),
                              l.pick(l.eq(join.phase, WriteResponse), join.phase, num(Available)));
  l.b.update(join.phase, l.pick(join.read, reading, writing));
}

void EngineLowering::join_responses() {
  struct Pipe {
    ValueId valid{};
    Fields word;
    std::vector<std::pair<ValueId, ValueId>> regs; // register, live value
  };
  // Two R data entries in place of the spare and the joined stage's data: a beat fills the entry
  // after the joined stage's R beat, or the head entry, and an R beat leaving turns the head. A
  // beat enters only while the spare is free, so the entry it fills never holds a staged beat.
  const bool ring = p.early_data && !p.response_direct;
  auto piped = [&](const std::string &stem, const Offer &o) {
    Pipe q{l.either(o.full, o.through(l)), {}, {}};
    for (const auto &[name, v] : o.live) {
      if (ring && stem == "r.spare_" && (name == "data" || name == "data_user")) {
        q.word[name] = v;
        continue;
      }
      const auto reg = l.state_like(stem + name, v);
      q.word[name] =
          name == "address" ? l.global(l.b.select(o.full, reg, v)) : l.b.select(o.full, reg, v);
      q.regs.emplace_back(reg, v);
    }
    return q;
  };
  const auto rq = piped("r.spare_", roffer);
  const auto bq = p.separate ? Pipe{zero, {}, {}} : piped("w.rsp_spare.", boffer);
  const bool direct = p.response_direct;
  const auto join = choose_response(rq.word, rq.valid, bq.valid);
  const auto read = l.bind("r.join_read", l.both(rq.valid, join.read));
  const auto shown = p.separate  ? read
                     : join.hold ? l.either(read, l.both(l.inv(join.read), bq.valid))
                                 : l.either(read, bq.valid);
  std::optional<beat_stage::ResponseSegment> window;
  if (!direct)
    window.emplace(l, l.state("r.segment_phase", 2));
  std::optional<ValueId> cur_index;
  if (several && !direct)
    cur_index = l.state("r.response_index", std::max(1U, index_bits));
  auto other = l.inv(read);
  if (cur_index)
    other = l.either(other, l.inv(l.b.binary(Op::Equal, rq.word.at("index"), *cur_index)));
  if (direct) {
    if (p.separate) {
      jlast = l.bind("r.response_last", rq.word.at("last"));
    } else {
      jwrite = l.inv(read);
      jlast = l.bind("r.response_last", l.either(jwrite, rq.word.at("last")));
    }
  }
  const bool blocks = p.interleave_beats > 1;
  const auto inside = inside_block();
  // With wide words a refused head still enters at once, but it does not count as the held word's
  // successor until the next cycle, so the offer does not wait on the request's decode.
  const auto successor = ring && boffer.settled && !p.separate
                             ? l.either(rq.valid, l.either(boffer.full, *boffer.settled))
                             : shown;
  const auto cut = direct ? zero : window->cut(jlast, successor, other, inside);
  const auto offered = direct ? shown : window->offered(jfull, jlast, successor, inside);
  const auto ready = p.separate
                         ? in("rrsp", "ready", 1)
                         : l.b.select(jwrite, in("wrsp", "ready", 1), in("rrsp", "ready", 1));
  if (direct && p.failure_classes)
    local_error_on = l.both(read, rq.word.at("local_error"));
  const auto leave = l.bind("r.join_leave", l.both(l.both(active(offered), ready), l.inv(zero)));
  const auto room = direct ? leave : l.either(l.inv(jfull), leave);
  const auto take = l.both(active(shown), room);
  const auto r_taken = l.bind("r.join_take", l.both(take, read));
  const auto b_taken = p.separate ? zero : l.bind("w.join_take", l.both(take, l.inv(read)));
  const auto update_pipe = [&](const Pipe &q, const Offer &o, ValueId taken) {
    const auto load = l.both(l.both(o.push, l.inv(o.full)), l.inv(taken));
    for (const auto &[reg, v] : q.regs)
      l.b.update(reg, l.b.select(load, v, reg));
    l.b.update(o.full, l.both(l.either(o.full, o.push), l.inv(taken)));
  };
  update_pipe(rq, roffer, r_taken);
  if (!p.separate) {
    update_pipe(bq, boffer, b_taken);
    advance_response(join, rq.word.at("last"), bq.valid, r_taken, room);
  }
  if (!direct) {
    l.b.update(jfull, l.b.select(take, one, l.b.select(leave, zero, jfull)));
    if (!p.separate)
      l.b.update(jwrite, l.b.select(take, l.inv(read), jwrite));
    window->advance(leave, successor, jfull, inside);
  }
  if (blocks)
    count_block_word(take, l.either(l.inv(read), rq.word.at("last")));
  if (!p.separate)
    l.b.update(join.mid, l.b.select(r_taken, l.inv(rq.word.at("last")), join.mid));
  if (join.index)
    l.b.update(*join.index, l.b.select(r_taken, rq.word.at("index"), *join.index));
  const auto stage_of = [&](const std::string &name, ValueId value, ValueId enable) {
    return direct ? value : l.latch(name, value, enable);
  };
  const auto both_ways = [&](const std::string &name, const std::string &field,
                             std::optional<ValueId> b_value) {
    const auto value = rq.word.at(field);
    return stage_of(name, p.separate ? value : l.b.select(read, value, b_value.value_or(value)),
                    take);
  };
  const auto b_field = [&](const std::string &field) -> std::optional<ValueId> {
    return bq.word.contains(field) ? std::optional{bq.word.at(field)} : std::nullopt;
  };
  const auto code = both_ways("r.response", "result", b_field("result"));
  const auto address =
      stage_of("r.response_address",
               l.global(p.separate ? rq.word.at("address")
                                   : l.b.select(read, rq.word.at("address"),
                                                bq.word.contains("address") ? bq.word.at("address")
                                                                            : aw.at("address"))),
               take);
  const auto first = stage_of("r.response_first", l.both(read, rq.word.at("first")), take);
  if (!direct)
    l.b.update(jlast, l.b.select(take, l.either(l.inv(read), rq.word.at("last")), jlast));
  if (!direct && p.failure_classes)
    l.b.update(local_error_on,
               l.b.select(take, l.both(read, rq.word.at("local_error")), local_error_on));
  // The head bit is kept once per 64 data bits so that no copy drives a whole wide word.
  std::vector<ValueId> data_heads;
  const auto ring_entry = [&](const std::string &name, ValueId value) {
    const auto main_read = p.separate ? jfull : l.both(jfull, l.inv(jwrite));
    const unsigned width = l.width(value), lanes = (width + 63) / 64;
    if (data_heads.empty()) {
      l.b.output("nl_hint_read_held", main_read, "hint", "read_held");
      for (unsigned i = 0; i < std::max(lanes, 1U); ++i) {
        const auto head = l.state(i ? "r.data_head" + std::to_string(i) : "r.data_head", 1);
        l.b.update(head, l.b.select(l.both(leave, main_read), l.inv(head), head));
        data_heads.push_back(head);
      }
    }
    // While the spare is free the entry named by into holds no staged beat, so it may load the
    // arriving data every cycle; only a pushed beat makes it count.
    const auto open = l.inv(roffer.full);
    const auto first_entry = l.state_like(name + "0", value);
    const auto second_entry = l.state_like(name + "1", value);
    std::optional<ValueId> first_next, second_next, out;
    for (unsigned i = 0; i < lanes; ++i) {
      const unsigned at = i * 64, bits = std::min(64U, width - at);
      const auto head = data_heads.at(std::min<std::size_t>(i, data_heads.size() - 1));
      const auto into = l.b.select(main_read, l.inv(head), head);
      const auto in = l.b.slice(value, at, bits);
      const auto old0 = l.b.slice(first_entry, at, bits), old1 = l.b.slice(second_entry, at, bits);
      const auto next0 = l.b.select(l.both(open, l.inv(into)), in, old0);
      const auto next1 = l.b.select(l.both(open, into), in, old1);
      const auto lane = l.b.select(head, old1, old0);
      first_next = first_next ? l.b.concat(next0, *first_next) : next0;
      second_next = second_next ? l.b.concat(next1, *second_next) : next1;
      out = out ? l.b.concat(lane, *out) : lane;
    }
    l.b.update(first_entry, *first_next);
    l.b.update(second_entry, *second_next);
    return *out;
  };
  const auto data = ring ? ring_entry("r.data", rq.word.at("data"))
                         : stage_of("r.data", rq.word.at("data"), r_taken);
  std::optional<ValueId> data_groups;
  if (rq.word.contains("data_user"))
    data_groups = ring ? ring_entry("r.data_user", rq.word.at("data_user"))
                       : stage_of("r.data_user", rq.word.at("data_user"), r_taken);
  std::optional<ValueId> r_granules;
  if (rq.word.contains("granules"))
    r_granules = stage_of("r.granules", rq.word.at("granules"), r_taken);
  ValueId exclusive = zero;
  if (rq.word.contains("exclusive"))
    exclusive = both_ways("r.response_exclusive", "exclusive", b_field("response_exclusive"));
  std::optional<ValueId> user;
  if (rq.word.contains("user"))
    user = both_ways("r.response_user", "user", b_field("user"));
  std::optional<ValueId> btrace;
  if (bq.word.contains("trace"))
    btrace = stage_of("w.rsp.trace", bq.word.at("trace"), b_taken);
  std::optional<ValueId> b_tag_match;
  if (bq.word.contains("tag_match"))
    b_tag_match = stage_of("w.rsp.tag_match", bq.word.at("tag_match"), b_taken);
  Fields front_fields;
  if (cur_index) {
    l.b.update(*cur_index, l.b.select(r_taken, rq.word.at("index"), *cur_index));
    rout = *cur_index;
    front_fields = select_fields(rout);
  } else if (several) {
    rout = rq.word.at("index");
    front_fields = select_fields(rout);
  } else {
    front_fields = select_fields(qhead);
  }
  // A wide stage keeps the key and length of the read it holds, so its face and a local error
  // word do not wait on the read entry lookup.
  if (ring && cur_index) {
    const auto entering = select_fields(rq.word.at("index"));
    for (const auto *name : {"id", "source", "tag", "length"})
      if (front_fields.contains(name))
        front_fields[name] = l.latch(std::string("r.held_") + name, entering.at(name), r_taken);
  }
  front = front_fields;
  Fields wfields = aw;
  if (several) {
    wfields.clear();
    for (const auto &name : {"size", "source", "id", "tag", "level"})
      if (bq.word.contains(name))
        wfields[name] = stage_of(std::string("w.rsp.") + name, bq.word.at(name), b_taken);
    if (atomic_native) {
      b_out_atomic_ret = stage_of("w.rsp.atomic_ret", bq.word.at("atomic_ret"), b_taken);
      b_out_r_slot = stage_of("w.rsp.atomic_r_slot", bq.word.at("atomic_r_slot"), b_taken);
    }
  }
  auto face_code = code, face_data = data, face_first = first, face_address = address;
  local_error_face(front, face_code, face_data, face_first, face_address);
  if (data_groups && p.failure_classes)
    data_groups = l.b.select(local_error_on, l.num(l.width(*data_groups), 0), *data_groups);
  if (r_granules && p.failure_classes)
    r_granules = l.b.select(local_error_on, l.num(l.width(*r_granules), 0), *r_granules);
  response_face("rrsp", front, l.both(offered, l.inv(jwrite)), face_address, face_code, face_first,
                jlast, face_data, exclusive, user, data_groups, std::nullopt, r_granules);
  if (!p.separate)
    response_face("wrsp", wfields, l.both(offered, jwrite), address, code, one, one,
                  l.b.constant(p.data_bits, 0), exclusive, user, b_groups(btrace), b_tag_match);
  l.b.output("nl_hint_cut", l.both(offered, cut), "hint", "cut");
  if (p.response_run_bits)
    l.b.output("nl_hint_wrap_end",
               burst_run_end(l, front, face_address, p.data_bits, p.response_run_bits), "hint",
               "wrap_end");
  rpop = l.both(leave, l.inv(jwrite));
  pop = l.bind("r.pop", l.both(rpop, jlast));
  if (report_only)
    pop = l.either(pop, l.both(complete, silent));
  if (!p.separate) {
    bdone = l.both(leave, jwrite);
    if (!several) {
      bdone = l.either(bdone, bsilent_done);
      l.b.update(wb, l.b.select(head, one, l.b.select(bdone, zero, wb)));
    }
  }
}

// Interleave mode: the read queue, the entries and their beat counts.
void EngineLowering::read_update_joined() {
  align_valid();
  auto advance_pointer = [&](ValueId pointer) {
    return l.b.select(l.eq(pointer, depth - 1),
                      l.b.constant(l.b.ir.values.at(pointer.index).width, 0), l.inc(pointer));
  };
  const auto read_into = [&](unsigned k) {
    return l.both(take_r, several ? l.eq(ralloc, k) : l.eq(qtail, k));
  };
  const auto atomic_into = [&](unsigned k) {
    return atomic_native ? l.both(head_atomic_r, several ? l.eq(ralloc, k) : one) : zero;
  };
  const auto taken_into = [&](unsigned k) {
    return atomic_native ? l.either(read_into(k), atomic_into(k)) : read_into(k);
  };
  for (unsigned k = 0; k < depth; ++k) {
    if (atomic_native) {
      const auto rw = read_into(k), aw_in = atomic_into(k);
      for (const auto &name : descriptor)
        l.b.update(rs[k].at(name),
                   l.b.select(aw_in, w_as_r.at(name), l.b.select(rw, r.at(name), rs[k].at(name))));
      l.b.update(rejects[k],
                 l.b.select(aw_in, head_atomic_reject, l.b.select(rw, rreject, rejects[k])));
      l.b.update(misses[k], l.b.select(aw_in, head_missed,
                                       l.b.select(rw, l.either(rmiss, r.at("error")), misses[k])));
    } else {
      const auto write = taken_into(k);
      for (const auto &name : descriptor)
        l.b.update(rs[k].at(name), l.b.select(write, r.at(name), rs[k].at(name)));
      l.b.update(rejects[k], l.b.select(write, rreject, rejects[k]));
      l.b.update(misses[k], l.b.select(write, l.either(rmiss, r.at("error")), misses[k]));
    }
  }
  if (several) {
    // The read taken now waits for its AR in the entry it took, younger than every other.
    l.b.update(qissue, l.b.select(take_r, ralloc, qissue));
    for (unsigned i = 0; i < depth; ++i)
      for (unsigned j = i + 1; j < depth; ++j)
        l.b.update(age[i][j],
                   l.b.select(taken_into(j), one, l.b.select(taken_into(i), zero, age[i][j])));
  } else {
    l.b.update(qtail, l.b.select(take_r, advance_pointer(qtail), qtail));
    l.b.update(qissue, l.b.select(issued, advance_pointer(qissue), qissue));
  }
  const auto bump = [&](ValueId reg, ValueId up, ValueId down) {
    l.b.update(reg, l.b.select(l.both(up, l.inv(down)), l.inc(reg),
                               l.b.select(l.both(down, l.inv(up)), l.dec(reg), reg)));
  };
  bump(count, l.bind("sva/r.admit", atomic_native ? l.either(take_r, head_atomic_r) : take_r),
       l.bind("sva/r.release", pop));
  bump(pending, take_r, issued);
  if (several) {
    // An entry frees as its last word leaves the joined stage, or as a silent burst completes.
    const auto popped = l.both(rpop, jlast);
    const auto silent_done = report_only ? l.both(complete, silent) : zero;
    for (unsigned k = 0; k < depth; ++k) {
      const auto write = taken_into(k);
      const auto here = l.eq(rsel, k);
      const auto freed = l.either(l.both(popped, l.eq(rout, k)), l.both(silent_done, here));
      l.b.update(rvalid[k], l.b.select(write, one, l.b.select(freed, zero, rvalid[k])));
      auto now_issued = l.both(issued, l.eq(qissue, k));
      if (atomic_native)
        now_issued =
            l.either(now_issued, l.both(aw_fire, l.both(wb, l.both(l.b.slice(aw.at("atomic"), 0, 1),
                                                                   l.eq(aw_atomic_r_slot, k)))));
      l.b.update(rissued[k],
                 atomic_native ? l.b.select(atomic_into(k), head_atomic_reject,
                                            l.b.select(read_into(k), zero,
                                                       l.b.select(now_issued, one, rissued[k])))
                               : l.b.select(write, zero, l.b.select(now_issued, one, rissued[k])));
      l.b.update(rdone[k],
                 l.b.select(write, zero, l.b.select(l.both(complete, here), one, rdone[k])));
      l.b.update(rbeat[k],
                 l.b.select(write, l.b.constant(p.packet_len_bits, 0),
                            l.b.select(l.both(rpush, here),
                                       l.b.select(rlast, l.b.constant(p.packet_len_bits, 0),
                                                  l.inc(rbeat[k])),
                                       rbeat[k])));
    }
    l.b.update(rcur, l.b.select(rpush, rsel, rcur));
  } else {
    l.b.update(qhead, l.b.select(pop, advance_pointer(qhead), qhead));
    l.b.update(qrecv, l.b.select(complete, advance_pointer(qrecv), qrecv));
    bump(received, complete, pop);
    l.b.update(
        rk,
        l.b.select(rpush, l.b.select(rlast, l.b.constant(p.packet_len_bits, 0), l.inc(rk)), rk));
    l.b.update(ra, l.b.select(rpush, advance(l, current, recv, sizes), ra));
    if (atomic_native)
      l.b.update(r_atomic_issued, l.b.select(head_atomic_r, head_atomic_reject,
                                             l.b.select(aw_fire, one, r_atomic_issued)));
  }
  if (atomic_native)
    update_atomic_pairs(l.both(rpop, jlast), report_only ? l.both(complete, silent) : zero);
}

void EngineLowering::build() {
  if (p.separate) {
    // The read face exists before the write side reads its offer.
    r = request("rreq");
    write_turn = l.state("pool.write_turn", 1);
    pool_w = l.bind("pool.write_ok",
                    l.below(l.plus(l.fit(pool, pool_bits + 1),
                                   l.fit(l.both(l.inv(write_turn), r.at("valid")), pool_bits + 1)),
                            l.b.constant(pool_bits + 1, depth)));
  }
  write_accept();
  write_reject();
  write_data();
  write_respond();
  read_accept();
  read_issue();
  if (ilv) {
    read_receive_joined();
    join_responses();
    read_update_joined();
  } else {
    read_receive();
    read_update();
  }
  count_pool();
}

void EngineLowering::count_pool() {
  const auto pool_in =
      p.admitted ? l.plus(l.fit(l.bind("sva/pool.admit0",
                                       l.b.input("nl_hint_write_admit", 1, "hint", "write_admit")),
                                pool_bits),
                          l.fit(l.bind("sva/pool.admit1",
                                       l.b.input("nl_hint_read_admit", 1, "hint", "read_admit")),
                                pool_bits))
                 : l.plus(l.fit(l.bind("sva/pool.admit0", admit), pool_bits),
                          l.fit(l.bind("sva/pool.admit1", take_r), pool_bits));
  auto popped = pop, answered = bdone;
  if (atomic_native) {
    const auto r_pop_evt = l.both(rpop, ilv ? jlast : stored_last);
    const auto r_sil_evt = report_only ? l.both(complete, silent) : zero;
    const bool uses_read_tail = (several && p.merged) || (!several && p.merged && segment);
    auto r_plain = uses_read_tail ? l.both(l.b.input("nl_hint_read_tail", 1, "hint", "read_tail"),
                                           l.inv(r_any_atomic_pop))
                                  : l.both(r_pop_evt, l.inv(r_any_atomic_pop));
    if (report_only)
      r_plain = l.either(r_plain, l.both(r_sil_evt, l.inv(r_any_atomic_sil)));
    const auto r_rel = l.either(r_plain, pair_r_rel);
    const auto w_rel = l.either(l.both(bdone, l.inv(b_out_atomic_ret)), pair_b_rel);
    if (several) {
      l.b.update(read_release, r_rel);
      l.b.update(write_release, w_rel);
      popped = read_release;
      answered = write_release;
    } else {
      popped = r_rel;
      answered = w_rel;
    }
    auto pool_out = l.plus(l.fit(answered, pool_bits), l.fit(popped, pool_bits));
    if (several && report_only)
      pool_out = l.plus(pool_out, l.fit(l.both(wsilent, l.inv(w_silent_atomic_ret)), pool_bits));
    l.b.update(pool, l.minus(l.plus(pool, pool_in), pool_out));
    return;
  }
  if (several) {
    // Behind a target merge a read's entry returns after the merge's last word of it left (the
    // hint input read_tail), as a wider target's last response word leaves in narrower words.
    const auto read_done = p.merged ? l.b.input("nl_hint_read_tail", 1, "hint", "read_tail") : pop;
    l.b.update(read_release, l.bind("sva/pool.complete1", read_done));
    l.b.update(write_release, l.bind("sva/pool.complete0", bdone));
    popped = read_release;
    answered = write_release;
  } else if (p.merged && segment) {
    // One burst behind a merge: the entry returns as the merge's last word of the read leaves (a
    // WRAP's saved start word answers after the last target word left the stage).
    popped = l.b.input("nl_hint_read_tail", 1, "hint", "read_tail");
    if (report_only)
      popped = l.either(popped, l.both(complete, silent));
  }
  auto pool_out = l.plus(l.fit(l.bind("sva/pool.release0", answered), pool_bits),
                         l.fit(l.bind("sva/pool.release1", popped), pool_bits));
  if (several && report_only)
    pool_out = l.plus(pool_out, l.fit(l.bind("sva/pool.release2", wsilent), pool_bits));
  l.b.update(pool, l.minus(l.plus(pool, pool_in), pool_out));
}

Result<NodeHardware> EngineLowering::finish() { return l.finish("nocloom_axi4_outlet_" + p.name); }

Result<NodeHardware> lower_engine(const Axi4OutletProfile &p, unsigned address_bits,
                                  unsigned sizes) {
  EngineLowering engine(p, address_bits, sizes);
  engine.build();
  return engine.finish();
}
} // namespace

// Flows: 1..32, mappings of them, and their number in the ID bits.
static bool valid_flows(const Axi4OutletProfile &p) {
  return p.flows && p.flows <= 32 && (p.flows == 1 || !p.mappings.empty() || !p.stripes.empty()) &&
         axi4_outlet_id_bits(p) >= static_cast<unsigned>(std::bit_width(p.flows - 1)) &&
         std::ranges::none_of(p.mappings,
                              [&](const AddressMapping &m) { return m.flow >= p.flows; }) &&
         std::ranges::none_of(p.stripes, [&](const mapping_decode::StripeMemberMapping &s) {
           return s.flow >= p.flows;
         });
}
Result<NodeHardware> lower_axi4_outlet(const Axi4OutletProfile &p) {
  if (!valid_name(p.name) ||
      (p.data_bits != 32 && p.data_bits != 64 && p.data_bits != 128 && p.data_bits != 256 &&
       p.data_bits != 512 && p.data_bits != 1024) ||
      p.id_bits > 16 || p.packet_len_bits < 4 || p.packet_len_bits > 10 ||
      p.axi_len_bits.value_or(p.packet_len_bits) < 4 ||
      p.axi_len_bits.value_or(p.packet_len_bits) > 8 || p.source_bits > max_source_bits ||
      p.address_bits < 2 || p.address_bits > 48 ||
      (p.transport_address_bits && (p.transport_address_bits < std::max(32U, p.address_bits) ||
                                    p.transport_address_bits > 48)) ||
      (p.result_bits != 2 && p.result_bits != 3) || (p.bresp_bits != 2 && p.bresp_bits != 3) ||
      (p.rresp_bits != 2 && p.rresp_bits != 3) || p.axi5_ports.mmu_sid > 32 ||
      p.axi5_ports.mmu_ssid > 20 || (p.axi5_ports.mmu_atst && p.axi5_ports.mmu_flow) ||
      p.axi5_attributes.mmu_valid > 1 || p.axi5_attributes.mmu_secsid > 1 ||
      p.axi5_attributes.mmu_sid > 32 || p.axi5_attributes.mmu_ssid == 1 ||
      p.axi5_attributes.mmu_ssid > 21 ||
      (p.axi5_attributes.mmu_flow != 0 && p.axi5_attributes.mmu_flow != 2) ||
      (p.axi5_attributes.cmo_type != 0 && p.axi5_attributes.cmo_type != 2) ||
      (p.axi5_attributes.stash_nid != 0 && p.axi5_attributes.stash_nid != 12) ||
      (p.axi5_attributes.stash_lpid != 0 && p.axi5_attributes.stash_lpid != 6) ||
      (p.axi5_attributes.cmo != 0 && (p.axi5_attributes.cmo < 2 || p.axi5_attributes.cmo > 4)) ||
      p.axi5_attributes.snoop > 5)
    return Result<NodeHardware>::failure(
        {{"NCL_AXI4_OUTLET_PROFILE",
          "axi4_outlet",
          "Expected a valid name, 32/64/128/256/512/1024 data bits, 0..16 ID bits, "
          "4..10 packet length bits, 4..8 AxLEN bits and 0..9 source bits",
          {},
          {}}});
  if (!valid_flows(p))
    return Result<NodeHardware>::failure(
        {{"NCL_AXI4_OUTLET_PROFILE",
          "axi4_outlet.flows",
          "Expected 1..32 flows, each a mapping's, whose number fits the ID port",
          {},
          {}}});
  const auto address_bits =
      p.transport_address_bits ? p.transport_address_bits : std::max(32U, p.address_bits);
  if (((p.mappings.empty() && p.stripes.empty()) && p.address_bits < address_bits) ||
      !mapping_decode::valid(p.mappings, p.stripes, address_bits, p.address_bits,
                             p.data_bits / 8) ||
      !mapping_decode::holds(p.arrival, p.mappings, p.stripes, address_bits))
    return Result<NodeHardware>::failure(error(
        "NCL_AXI4_OUTLET_WINDOW", "mappings",
        "Outlet mappings must be disjoint whole 4 KiB pages or sub-pages of at least one word in "
        "base order inside the transport address space whose local addresses all fit a narrowed "
        "port"));
  const unsigned timeout = p.timeout_cycles;
  if ((timeout && !valid_timeout_cycles(timeout)) || (!timeout && p.timeout_error_on_expiry))
    return Result<NodeHardware>::failure(
        error("NCL_AXI4_OUTLET_PROFILE", "timeout_cycles", "Timeout cycles must be 16 to 1048576"));
  const auto mode = p.exclusive_target.mode;
  const bool sources_known =
      !p.id_sources.empty() && p.source_bits && std::ranges::none_of(p.id_sources, [&](unsigned s) {
        return 2 * s + 1 >= (1U << p.source_bits);
      });
  if ((mode != ExclusiveAccess::None && (!p.exclusive || p.read_only || p.write_only)) ||
      (mode == ExclusiveAccess::Network &&
       (p.exclusive_target.monitors == 0 || p.exclusive_target.monitors > 16 ||
        !std::has_single_bit(p.exclusive_target.granule) || p.exclusive_target.granule > 128)) ||
      (mode == ExclusiveAccess::Target && !sources_known))
    return Result<NodeHardware>::failure(error(
        "NCL_AXI4_OUTLET_PROFILE", "exclusive_target",
        "Exclusive support needs the Weft exclusive fields and a read-write target; a network "
        "monitor needs 1..16 reservations and a power-of-two granule of 1..128 bytes; target "
        "mode needs the indices of the reaching sources"));
  if (p.pair_tag_bits > 6 || (p.pair_tag_bits && !p.atomic))
    return Result<NodeHardware>::failure(
        error("NCL_AXI4_OUTLET_PROFILE", "pair_tag_bits",
              "Pair tag width requires atomic transport support and at most 6 bits"));
  if (p.atomic_target == AtomicAccess::Target &&
      (!p.axi5_ports.atomic || p.read_only || p.write_only || (p.atomic && p.separate) ||
       p.id_route || p.pooled_id_bits || (p.source_bits && !sources_known)))
    return Result<NodeHardware>::failure(
        error("NCL_AXI4_OUTLET_PROFILE", "atomic_target",
              "Native atomic targets require AWATOP, read-write access, shared paths, unpooled "
              "unfolded target IDs and known source indices"));
  if (p.atomic_target == AtomicAccess::Network &&
      (p.read_only || p.write_only || (p.atomic && p.separate)))
    return Result<NodeHardware>::failure(
        error("NCL_AXI4_OUTLET_PROFILE", "atomic_target",
              "Network atomic engine requires read-write access and shared paths"));
  if (!valid_axi_target_capacity(p.max_outstanding) || (p.max_outstanding != 1 && !sources_known))
    return Result<NodeHardware>::failure(
        error("NCL_AXI4_OUTLET_PROFILE", "max_outstanding",
              "Multiple outstanding bursts need 2..16, 32, 64 or 128 in flight and the indices of "
              "the reaching sources within the source field"));
  if (p.capacity_split) {
    const auto &split = *p.capacity_split;
    if (p.read_only || p.write_only || p.max_outstanding <= 1 || split.reads == 0 ||
        split.writes == 0 ||
        std::uint64_t{split.reads} + std::uint64_t{split.writes} != p.max_outstanding)
      return Result<NodeHardware>::failure(
          error("NCL_AXI4_CAPACITY", "capacity_split",
                "capacity_split requires a read-write outlet with max_outstanding above 1 and "
                "positive read and write counts summing to max_outstanding"));
  }
  // AxSIZE values the outlet steps by: 0..3 for 32/64-bit outlets, then up to
  // the bus width (AxSIZE 7, 128 bytes, at 1024 bits).
  const unsigned sizes = p.data_bits <= 64 ? 4 : std::bit_width(p.data_bits / 8);
  const bool compact =
      p.compact_rows || p.max_outstanding > max_target_packet_contexts || p.capacity_split;
  if (p.align_wrap && compact)
    return Result<NodeHardware>::failure(
        error("NCL_AXI4_CAPACITY_COMBINATION", "align_wrap",
              "WRAP read alignment replay storage is not supported on compact target capacities"));
  if (compact && p.axi3 && p.pooled_id_bits)
    return Result<NodeHardware>::failure(
        error("NCL_AXI4_CAPACITY_COMBINATION", "pooled_id_bits",
              "Pooled target IDs are not supported on AXI3 targets"));
  if (p.atomic && p.atomic_target == AtomicAccess::Network) {
    auto inner = p;
    inner.atomic = false;
    inner.pair_tag_bits = 0;
    inner.atomic_target = AtomicAccess::None;
    inner.admitted = false;
    // Reserve the top inner tag bit (1 = engine internal read, 0 = ordinary traffic) so an
    // AtomicStore internal read never aliases an ordinary read with the same source and ID.
    inner.tag_bits = p.tag_bits + 1;
    auto lowered = compact ? lower_axi4_compact_outlet(inner, address_bits, sizes)
                           : lower_engine(inner, address_bits, sizes);
    if (!lowered)
      return lowered;
    if (!compact && inner.pooled_id_bits) {
      lowered = lower_axi4_target_id_pool(lowered.value(), inner);
      if (!lowered)
        return lowered;
    }
    return lower_atomic_engine(lowered.value(), p);
  }
  if (compact)
    return lower_axi4_compact_outlet(p, address_bits, sizes);
  auto lowered = lower_engine(p, address_bits, sizes);
  if (!lowered || !p.pooled_id_bits)
    return lowered;
  return lower_axi4_target_id_pool(lowered.value(), p);
}

unsigned axi4_outlet_id_bits(const Axi4OutletProfile &p) {
  if (p.port_id_bits)
    return *p.port_id_bits;
  const auto sources = static_cast<unsigned>(p.id_sources.size());
  const bool extended = p.max_outstanding > 1 ||
                        p.exclusive_target.mode == ExclusiveAccess::Target ||
                        p.atomic_target == AtomicAccess::Target;
  return p.id_bits +
         (extended && sources > 1 ? static_cast<unsigned>(std::bit_width(sources - 1)) : 0U) +
         static_cast<unsigned>(std::bit_width(p.flows - 1));
}
std::pair<unsigned, unsigned> axi4_outlet_outstanding_bits(const Axi4OutletProfile &p) {
  if (p.compact_rows || p.max_outstanding > max_target_packet_contexts || p.capacity_split) {
    if (p.atomic && p.atomic_target == AtomicAccess::Network) {
      auto inner = p;
      inner.atomic = false;
      inner.pair_tag_bits = 0;
      inner.atomic_target = AtomicAccess::None;
      inner.admitted = false;
      inner.tag_bits = p.tag_bits + 1;
      auto bits = axi4_compact_outlet_outstanding_bits(inner);
      bits.first += atomic_engine_payload_bits(p);
      return bits;
    }
    return axi4_compact_outlet_outstanding_bits(p);
  }
  const bool owned =
      p.exclusive_target.mode == ExclusiveAccess::Target && !p.exclusive_target.id_flags.empty();
  const unsigned address = p.arrival.keep             ? p.arrival.keep
                           : p.transport_address_bits ? p.transport_address_bits
                                                      : std::max(32U, p.address_bits);
  // Write: the main entry's descriptor and the W entry's data and strobes; one burst keeps its B
  // result, several the two staged responses (code, size, source[, id], address) and per slot the
  // source, [id,] address, size and local code.
  const bool has_mte = p.mte != Axi5Tagging::None;
  const unsigned w_granules =
      has_mte && p.memory_tags ? tag_granules_width(p.data_bits / 8, false) : 0U;
  const unsigned r_granules =
      has_mte && p.memory_tags ? tag_granules_width(p.data_bits / 8, true) : 0U;
  const unsigned atomic_bits =
      p.atomic && p.atomic_target == AtomicAccess::Target ? atomic_code_bits : 0U;
  const unsigned descriptor =
      address * (p.start_address ? 2 : 1) + p.packet_len_bits + 12 + p.id_bits + p.source_bits +
      (p.user.empty() && !(owned && p.max_outstanding > 1) ? 0 : p.user_bits) +
      axi5_target_fields(p).bits() - axi5_target_fields(p).cmo + p.level_bits +
      (!p.ahb5_domain_sources.empty() && !p.axi5_attributes.domain ? 2U : 0U) +
      (p.max_outstanding > 1 ? 0 : axi4_outlet_id_bits(p)) + (has_mte && p.memory_tags ? 2U : 0U) +
      atomic_bits;
  const bool two_part = p.two_part_b && !p.read_only;
  const bool persist = p.axi5_ports.write_cmo && p.axi5_ports.persist_cmo && !p.read_only;
  const bool mte_std = p.mte == Axi5Tagging::Standard || (two_part && !persist);
  const unsigned tag_match_stage = two_part && mte_std && p.tag_match ? 2U : 0U;
  const unsigned staging =
      p.result_bits + 3 + p.source_bits + p.id_bits + address + tag_match_stage;
  const unsigned flow_bits = static_cast<unsigned>(std::bit_width(p.flows - 1));
  const bool slot_untranslated =
      p.translation_target && p.axi5_ports.mmu_valid && p.axi5_attributes.mmu_valid && flow_bits;
  const bool slot_pri = p.result_bits == 3 && (p.bresp_bits == 3 || p.rresp_bits == 3) &&
                        p.axi5_ports.mmu_flow && p.axi5_attributes.mmu_flow;
  // The response user field of a target with BUSER and RUSER: staged with B and each R beat,
  // and the head of a read packet.
  const unsigned user = p.response_user_port_bits ? p.response_user_bits : 0U;
  const unsigned write_slot =
      p.source_bits + p.id_bits + address + 3 + p.result_bits +
      (p.exclusive_target.mode == ExclusiveAccess::Network ? p.packet_len_bits + 2 : 0U) +
      (owned ? p.user_bits : 0U) + (slot_untranslated ? 1U : 0U) + (slot_pri ? 1U : 0U) +
      (two_part ? 2U + user : 0U);
  // The byte groups of the W entry beat and of each staged or held R beat.
  const unsigned groups = p.carry_groups ? p.data_bits / 8 * p.data_user_bits_per_byte : 0U;
  // BTRACE of a staged B: the response register(s), or the B pipe and the joined stage, and a
  // parked B.
  const bool joined = p.interleave && p.max_outstanding > 1;
  const bool separate_b = p.separate && joined && !p.response_direct;
  unsigned btrace = 0;
  if (p.carry_groups && p.byte_groups.trace && p.data_ports.trace) {
    btrace = p.interleave            ? (p.max_outstanding > 1 && !p.response_direct ? 2U : 1U)
             : p.max_outstanding < 2 ? 1U
                                     : 2U;
    if (p.max_outstanding > 1 && (p.merger_hints || p.interleave))
      btrace += 1;
    if (two_part)
      btrace += p.max_outstanding;
  }
  // An AXI3 target with several bursts keeps the W entry beat's WID; behind the response merger
  // the parked B keeps its ID, result and user field (and BCOMP/BTAGMATCH/BPERSIST with two-part
  // B).
  const unsigned parked_two_part = two_part ? 1U + (mte_std ? 2U : 0U) + (persist ? 1U : 0U) : 0U;
  const unsigned parked = p.merger_hints || joined
                              ? axi4_outlet_id_bits(p) + p.bresp_bits + user + parked_two_part
                              : 0U;
  // Interleave mode with several bursts: the B pipe holds one staged response, and the joined
  // stage keeps a B's size, source, ID, level and optional tag_match (its result, address and
  // user ride with the read side's).
  const unsigned b_staged = p.response_direct ? staging
                            : joined && !separate_b
                                ? staging + 3 + p.source_bits + p.id_bits + tag_match_stage
                                : 2 * staging;
  const unsigned b_users = p.interleave && !separate_b ? 1 : 2;
  const unsigned single_two_part = two_part ? 2U + p.result_bits + user + tag_match_stage : 0U;
  const unsigned write =
      btrace +
      (p.max_outstanding < 2 ? descriptor + p.data_bits + groups + w_granules + p.data_bits / 8 +
                                   p.result_bits + user + single_two_part
                             : descriptor + p.data_bits + groups + w_granules + p.data_bits / 8 +
                                   b_staged + p.max_outstanding * write_slot + b_users * user +
                                   (p.axi3 ? axi4_outlet_id_bits(p) : 0U) + parked +
                                   (owned ? p.source_bits + p.id_bits + 1 : 0U)) +
      atomic_engine_payload_bits(p);
  // Read: per queue entry the descriptor, then the beat address and the staged beats (result,
  // data, address): two, or one behind a merge. In interleave mode with several bursts each entry
  // keeps its first beat's user and no beat address (the R pipe and the joined stage hold two).
  // Each descriptor owns a held answer. A pending injection names its descriptor.
  const unsigned index = static_cast<unsigned>(std::bit_width(p.max_outstanding - 1));
  const unsigned several = p.max_outstanding > 1 ? std::max(1U, index) : 0U;
  const unsigned align =
      !p.align_wrap
          ? 0U
          : p.max_outstanding *
                    (p.data_bits + groups + r_granules + p.result_bits + address + several + user +
                     (joined && p.exclusive_target.mode != ExclusiveAccess::None ? 1 : 0)) +
                1 + std::max(1U, index) +
                (joined || p.response_direct ? 0 : p.data_bits / 8 + 3 + several);
  const unsigned beats = (p.response_direct || (p.merged && !p.interleave) ? 1 : 2) *
                         (p.result_bits + p.data_bits + groups + r_granules + address + user);
  const auto axi5 = axi5_target_fields(p);
  const unsigned read_descriptor = descriptor - axi5.snoop - axi5.cmo_type - axi5.stash_nid -
                                   axi5.stash_lpid + axi5.cmo - atomic_bits;
  const unsigned read = (joined ? p.max_outstanding * (read_descriptor + user) + beats
                                : p.max_outstanding * read_descriptor + address + beats + user) +
                        align;
  // With early data loads the single pending AR keeps cache, protection and the full start.
  const unsigned ar_only = 7 + (p.start_address ? address : 0);
  return {write, p.early_data && p.max_outstanding > 1 && !p.align_wrap
                     ? read - (p.max_outstanding - 1) * ar_only
                     : read};
}
} // namespace nocloom::detail
