#include "axi4_compact_outlet.hpp"
#include "attribute_map.hpp"
#include "axi4_width_plan.hpp"
#include "beat_stage.hpp"
#include "burst_faces.hpp"
#include "byte_groups.hpp"
#include "decode_packet.hpp"
#include "exclusive_id.hpp"
#include "exclusive_monitor.hpp"
#include "logic.hpp"
#include "mapping_decode.hpp"
#include "message.hpp"
#include "shareable.hpp"
#include "slot_trees.hpp"
#include "strobe_lanes.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <iterator>
#include <numeric>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace nocloom::detail {
namespace {
using logic::Fields;
using logic::Logic;

// Legacy 3-bit row states emitted on verification probe bindings (`r.row#.state`, `w.row#.state`).
constexpr unsigned kRowFree = 0;
constexpr unsigned kRowNative = 1;
constexpr unsigned kRowLocalMiss = 2;
constexpr unsigned kRowLocalErr = 3;
constexpr unsigned kRowLocalActive = 4;
constexpr unsigned kRowOrdered = 5;
constexpr unsigned kRowWriteWait = 6;

// Compact 2-bit order-queue tags: reads encode {Nat, InH, LocWait, LocAct}; writes encode
// bit0 = is_local (0=Native, 1=Local) and bit1 = is_key_head.
constexpr unsigned kOrdNat = 0;
constexpr unsigned kOrdInH = 1;
constexpr unsigned kOrdLocWait = 2;
constexpr unsigned kOrdLocAct = 3;

// Whether the target matching key sequence above flow bits can be recovered directly from
// {source, id} without storing extra key bits in each row.
bool direct_key_layout(const Axi4OutletProfile &p) {
  const bool owned =
      p.exclusive_target.mode == ExclusiveAccess::Target && !p.exclusive_target.id_flags.empty();
  if (p.id_route || owned)
    return false;
  return std::ranges::all_of(p.id_key.sources,
                             [](const TargetIdKey::Source &s) { return s.ranges.empty(); });
}

unsigned extra_key_bits(const Axi4OutletProfile &p) {
  const unsigned tid = axi4_outlet_id_bits(p);
  const unsigned flow = static_cast<unsigned>(std::bit_width(p.flows - 1));
  if (tid <= flow || direct_key_layout(p))
    return 0U;
  return tid - flow;
}

bool keeps_burst_shape(const Axi4OutletProfile &p) {
  return p.read_cursor_bits > 0 || p.fused_merge || p.response_run_bits > 0;
}

// Per-key active native read progress (`r.key#.{in_prog,left,cursor}`) keeps row left/cursor
// immutable, drops `row.first`, and shrinks `row.shape` (3b) to `row.burst` (2b) whenever the
// key space is small enough that eliminating per-row progress write-back muxes pays back the
// per-key register file (non-interleaving 1 key, fused cross-width <= 32 keys, or wide >= 512b
// targets with <= 16 keys). On narrower non-fused targets, keeping progress in the rows avoids
// fixed per-key state and removes the 2^P key mux from the native R critical path.
bool uses_keyed_progress(const Axi4OutletProfile &p, unsigned r_cap, unsigned target_id_bits) {
  if (p.write_only)
    return false;
  if (!p.interleave)
    return true;
  const bool fits4 = p.data_bits >= 512 && target_id_bits <= 4 && (1U << target_id_bits) <= r_cap;
  const bool fits5 = p.fused_merge && target_id_bits <= 5 && (1U << target_id_bits) <= r_cap;
  return fits4 || fits5;
}

// Whether `row.id` can be recovered directly as a bit slice of the order-queue matching key.
bool elides_row_id(const Axi4OutletProfile &p, unsigned target_id_bits, unsigned flow_bits,
                   unsigned q_bits) {
  const bool network = p.exclusive_target.mode == ExclusiveAccess::Network;
  const bool passthrough = p.exclusive_target.mode == ExclusiveAccess::Target;
  const bool owned = passthrough && !p.exclusive_target.id_flags.empty();
  if (!target_id_bits || !p.id_bits || !direct_key_layout(p) || q_bits || owned || network)
    return false;
  const unsigned seq_w = target_id_bits - flow_bits;
  const unsigned idx_w = p.id_key.index_bits;
  const unsigned id_w = p.id_key.id_bits.value_or(std::min(p.id_bits, seq_w));
  return id_w == p.id_bits && idx_w + id_w <= seq_w;
}

// RESP to internal result code, matching Axi4OutletProfile rules.
ValueId map_resp_result(Logic &l, ValueId response, ValueId fault,
                        std::optional<ValueId> lock = std::nullopt, unsigned result_bits = 2) {
  const auto fallback = l.num(result_bits, result_target_error);
  if (!lock)
    return l.pick(fault, l.num(result_bits, 2),
                  l.pick(l.eq(response, 3), l.num(result_bits, 1),
                         l.pick(l.eq(response, 0), l.num(result_bits, 0), fallback)));
  const auto success = l.either(l.eq(response, 0), l.both(*lock, l.eq(response, 1)));
  return l.pick(fault, l.num(result_bits, 2),
                l.pick(l.eq(response, 3), l.num(result_bits, 1),
                       l.pick(success, l.num(result_bits, 0), fallback)));
}

ValueId exclusive_success(Logic &l, ValueId response, ValueId fault, ValueId lock) {
  return l.both(lock, l.both(l.eq(response, 1), l.inv(fault)));
}

ValueId encode_burst_shape(Logic &l, ValueId burst, ValueId length) {
  const auto wrap = l.pick(
      l.eq(length, 1), l.num(3, 2),
      l.pick(l.eq(length, 3), l.num(3, 3), l.pick(l.eq(length, 7), l.num(3, 4), l.num(3, 5))));
  return l.pick(l.eq(burst, 0), l.num(3, 0), l.pick(l.eq(burst, 2), wrap, l.num(3, 1)));
}

ValueId shape_to_burst(Logic &l, ValueId shape) {
  return l.pick(l.eq(shape, 0), l.num(2, 0), l.pick(l.eq(shape, 1), l.num(2, 1), l.num(2, 2)));
}

ValueId shape_to_wrap_len(Logic &l, ValueId shape) {
  return l.pick(
      l.eq(shape, 2), l.num(4, 1),
      l.pick(l.eq(shape, 3), l.num(4, 3), l.pick(l.eq(shape, 4), l.num(4, 7), l.num(4, 15))));
}

ValueId advance_cursor_burst(Logic &l, ValueId cursor, ValueId size, ValueId burst,
                             ValueId wrap_len, unsigned sizes) {
  const unsigned bits = l.width(cursor);
  const unsigned w = std::max(bits, sizes);
  const auto stride_w = l.pow2(size, w, sizes - 1);
  const auto low_mask_w = l.dec(stride_w);
  const auto stride = l.fit(stride_w, bits);
  const auto low_mask = l.fit(low_mask_w, bits);
  const auto aligned = l.both(cursor, l.b.unary(Op::BitNot, low_mask, bits));
  const auto next = l.plus(aligned, stride);
  const auto len_ext = l.fit(wrap_len, w);
  const auto shifted = l.shl(len_ext, size, sizes - 1);
  const auto mask = l.fit(l.either(shifted, low_mask_w), bits);
  const auto wrapped =
      l.either(l.both(cursor, l.b.unary(Op::BitNot, mask, bits)), l.both(next, mask));
  return l.pick(l.eq(burst, 0), cursor, l.pick(l.eq(burst, 1), next, wrapped));
}

ValueId advance_cursor(Logic &l, ValueId cursor, ValueId size, ValueId shape, unsigned sizes) {
  return advance_cursor_burst(l, cursor, size, shape_to_burst(l, shape),
                              shape_to_wrap_len(l, shape), sizes);
}

// Target width-conversion burst plan via shared `axi4_width_plan` (multi-word narrow WRAP reads
// whose start is unaligned to the target word remain mode 0 native passthrough).
Axi4WidthPlan compute_fused_plan(Logic &l, const Fields &f, bool write, unsigned bytes, unsigned t,
                                 unsigned lb) {
  const auto raw_a = f.at(f.contains("start_address") ? "start_address" : "address");
  const unsigned ab = std::max(l.width(raw_a), lb + t + 2);
  auto plan = axi4_width_plan(l, f, write, bytes, t, lb, ab, l.num(ab, bytes), !write);
  if (l.global_addresses.contains(raw_a.index))
    plan.start = l.global(plan.start);
  return plan;
}

// Byte mask for packed INCR words held in H[deq] (prefix from start_low when in_start_word,
// suffix from cursor beat offset + remaining source beats via shared `axi4_incr_read_upper_lanes`).
ValueId read_word_byte_mask(Logic &l, ValueId size, ValueId shape, ValueId merge,
                            ValueId in_start_word, ValueId start_low, ValueId cursor,
                            ValueId sub_left, unsigned bytes, unsigned t, unsigned lb) {
  const auto one = l.bit(1);
  const auto all_ones = l.b.unary(Op::BitNot, l.num(bytes, 0), bytes);
  const auto upper =
      axi4_incr_read_upper_lanes(l, size, l.b.slice(cursor, 0, t), sub_left, one, bytes, t, lb);
  ValueId mask = l.num(1, 0);
  for (unsigned byte = 0; byte < bytes; ++byte) {
    const auto lane = l.num(t, byte);
    const auto from = l.either(l.inv(in_start_word), l.inv(l.below(lane, start_low)));
    const auto keep = l.both(from, l.b.slice(upper, byte, 1));
    mask = byte ? l.b.concat(keep, mask) : keep;
  }
  return l.pick(l.both(merge, l.eq(shape, 1)), mask, all_ones);
}

struct CompactRow {
  ValueId occupied{}, is_read{}, is_miss{}, first{}, merge{}, dataless{};
  ValueId id{}, source{}, tag{};
  ValueId size{}, left{}, shape{}, cursor{};
  ValueId lock{}, user_head{};
  // Write-only optional fields (in split pool, or when shared pool needs dedicated bits).
  ValueId w_armed{}, w_nat{}, w_bad{}, w_code{}, w_excl_fail{}, w_addr{}, w_size{}, w_length{},
      w_burst{};
};

struct OrderEntry {
  ValueId row{}, tag{}, key{};
};

struct RSlot {
  ValueId data{}, data_user{}, user{}, code{}, excl{};
  ValueId row{}, ahead{}, id{}, source{}, tag{}, flow{}, key{};
  ValueId size{}, shape{}, cursor{}, tail{}, first{};
  ValueId merge{}, in_start_word{}, start_low{}, sub_left{};
};

struct CompactOutletLowering {
  CompactOutletLowering(const Axi4OutletProfile &p, unsigned address_bits, unsigned sizes);

  Logic l;
  const Axi4OutletProfile &p;
  const unsigned address_bits, sizes;
  const bool shared_pool;
  const unsigned total_cap, r_cap, w_cap;
  const unsigned r_index_bits, w_index_bits;
  const unsigned r_count_bits, w_count_bits, pool_bits;
  const unsigned r_ahead_bits, w_ahead_bits, shared_ahead_bits;
  const unsigned sources;
  const bool const_src;
  const unsigned stored_source_bits;
  const bool network, passthrough, owned, indexed;
  const unsigned target_id_bits, flow_bits, q_bits, timeout;
  const unsigned phys_id_bits;
  const bool pooled;
  const unsigned r_pool_slots, w_pool_slots;
  const unsigned r_pool_idx_bits, w_pool_idx_bits;
  const bool has_shape, has_ruser, has_buser, has_btrace;
  const bool has_read_op, has_read_cmo, has_read_snoop, has_ar_domain;
  const unsigned cursor_bits, w_addr_bits;
  const bool ilv, direct, report_only, write_timer, windowed;
  const bool share_resp;
  const unsigned axi_len_bits;
  const ValueId zero, one;
  const ValueId const_r_src, const_w_src;
  const ValueId failed, silent;
  BurstProfile profile;

  ValueId in(const std::string &face, const std::string &field, unsigned width) {
    return l.in(face, field, width);
  }
  void out(const std::string &face, const std::string &field, ValueId value) {
    l.out(face, field, value);
  }
  ValueId active(ValueId value) { return l.both(l.reset, value); }
  ValueId frozen(const std::string &name, ValueId value) {
    return l.pick(failed, l.latch(name, value, l.inv(failed)), value);
  }
  Fields request(const std::string &face) {
    return l.arrive(l.face(face, burst_request_fields(p.data_bits, profile, p.source_bits)));
  }

  static std::uint64_t fold_slices(std::uint64_t route, unsigned width) {
    const auto mask = (std::uint64_t{1} << width) - 1;
    std::uint64_t folded = 0;
    for (; route; route >>= width)
      folded ^= route & mask;
    return folded;
  }
  ValueId fold_pair(ValueId a, ValueId c, unsigned) { return l.b.binary(Op::BitXor, a, c); }
  ValueId fold_id(ValueId source, std::optional<ValueId> id, unsigned direction, unsigned width);
  std::optional<ValueId> route_class_index(ValueId source, std::optional<ValueId> id,
                                           unsigned direction);
  std::optional<ValueId> id_key(ValueId source, std::optional<ValueId> id, unsigned direction,
                                unsigned width);
  ValueId owner_flags(ValueId user);
  ValueId field_flow(ValueId address);
  ValueId decode_flow(ValueId address);
  ValueId target_id(ValueId source, std::optional<ValueId> id, unsigned direction, ValueId address,
                    std::optional<std::pair<ValueId, ValueId>> owner);
  ValueId recover_key(ValueId source, std::optional<ValueId> id, ValueId flow, ValueId key_seq,
                      unsigned direction);
  ValueId id_to_port(ValueId id);
  ValueId id_from_port(ValueId port);
  ValueId miss(ValueId address);
  ValueId unknown_source(ValueId source, unsigned direction);
  ValueId localized(ValueId address);
  ValueId same_initiator(ValueId source, std::optional<ValueId> id, const Fields &other);
  ValueId owner_order(ValueId src_a, std::optional<ValueId> id_a, ValueId lock_a,
                      const Fields &arriving);
  ValueId expand_address(ValueId low, unsigned width);
  std::optional<ValueId> b_groups(std::optional<ValueId> trace);
  ValueId ruser_in();
  std::optional<ValueId> ruser_port;
  std::optional<ValueId> read_groups(ValueId ok, std::optional<ValueId> dataless = std::nullopt);
  ValueId read_cmo_opcode(ValueId code);
  void write_group_outputs(std::optional<ValueId> held, ValueId strobes);
  void response_face(const std::string &face, ValueId valid, ValueId address, ValueId code,
                     ValueId first, ValueId last, ValueId data, ValueId size,
                     std::optional<ValueId> id, std::optional<ValueId> source,
                     std::optional<ValueId> tag, ValueId exclusive_okay,
                     std::optional<ValueId> user, std::optional<ValueId> data_groups,
                     ValueId count_override, ValueId error_flag);
  void build();
  Result<NodeHardware> finish() { return l.finish("nocloom_axi4_outlet_" + p.name); }
};

CompactOutletLowering::CompactOutletLowering(const Axi4OutletProfile &p, unsigned address_bits,
                                             unsigned sizes)
    : p(p), address_bits(address_bits), sizes(sizes), shared_pool(!p.capacity_split.has_value()),
      total_cap(p.max_outstanding), r_cap(shared_pool ? total_cap : p.capacity_split->reads),
      w_cap(shared_pool ? total_cap : p.capacity_split->writes),
      r_index_bits(std::max(1U, static_cast<unsigned>(std::bit_width(r_cap - 1)))),
      w_index_bits(std::max(1U, static_cast<unsigned>(std::bit_width(w_cap - 1)))),
      r_count_bits(static_cast<unsigned>(std::bit_width(r_cap))),
      w_count_bits(static_cast<unsigned>(std::bit_width(w_cap))),
      pool_bits(static_cast<unsigned>(std::bit_width(total_cap))),
      r_ahead_bits(r_cap <= 1 ? 1U : static_cast<unsigned>(std::bit_width(r_cap - 1))),
      w_ahead_bits(w_cap <= 1 ? 1U : static_cast<unsigned>(std::bit_width(w_cap - 1))),
      shared_ahead_bits(std::max(r_ahead_bits, w_ahead_bits)),
      sources(
          static_cast<unsigned>(p.id_route ? p.id_route->sources.size() : p.id_key.sources.size())),
      const_src(p.constant_source && p.source_bits > 0 && p.id_sources.size() == 1),
      stored_source_bits(const_src ? 0U : p.source_bits),
      network(p.exclusive_target.mode == ExclusiveAccess::Network),
      passthrough(p.exclusive_target.mode == ExclusiveAccess::Target),
      owned(passthrough && !p.exclusive_target.id_flags.empty()), indexed(true),
      target_id_bits(axi4_outlet_id_bits(p)),
      flow_bits(static_cast<unsigned>(std::bit_width(p.flows - 1))), q_bits(extra_key_bits(p)),
      timeout(p.timeout_cycles), phys_id_bits(p.pooled_id_bits ? p.pooled_id_bits : target_id_bits),
      pooled(p.pooled_id_bits > 0 && target_id_bits > 0),
      r_pool_slots(pooled ? axi4_target_id_slots(p.pooled_id_bits, r_cap) : 0U),
      w_pool_slots(pooled ? axi4_target_id_slots(p.pooled_id_bits, w_cap) : 0U),
      r_pool_idx_bits(r_pool_slots > 1 ? static_cast<unsigned>(std::bit_width(r_pool_slots - 1))
                                       : 1U),
      w_pool_idx_bits(w_pool_slots > 1 ? static_cast<unsigned>(std::bit_width(w_pool_slots - 1))
                                       : 1U),
      has_shape(keeps_burst_shape(p)),
      has_ruser(p.response_user_bits > 0 && p.response_user_port_bits > 0),
      has_buser(p.response_user_bits > 0 && p.response_user_port_bits > 0),
      has_btrace(p.carry_groups && p.byte_groups.trace && p.data_ports.trace),
      has_read_op(
          !p.write_only && p.axi5_attributes.cmo > 0 &&
          (p.axi5_ports.read_cmo || p.axi5_ports.deallocation || p.axi5_ports.shareable_cache)),
      has_read_cmo(!p.write_only && p.axi5_ports.read_cmo && p.axi5_attributes.cmo > 0),
      has_read_snoop(!p.write_only && p.axi5_ports.read_snoop),
      has_ar_domain(!p.write_only && p.axi5_ports.domain),
      cursor_bits(p.fused_merge
                      ? std::max(p.read_cursor_bits,
                                 static_cast<unsigned>(std::bit_width(p.data_bits / 8) - 1))
                      : p.read_cursor_bits),
      w_addr_bits(p.write_address_bits), ilv(p.interleave),
      direct(p.interleave && p.response_direct), report_only(timeout && !p.timeout_error_on_expiry),
      write_timer(timeout && !p.read_only), windowed(!p.mappings.empty() || !p.stripes.empty()),
      share_resp(ilv && !p.separate), axi_len_bits(p.axi_len_bits.value_or(p.packet_len_bits)),
      zero(l.bind("c.zero", l.bit(0))), one(l.bind("c.one", l.bit(1))),
      const_r_src(const_src ? l.num(p.source_bits, 2 * p.id_sources[0] + 1) : zero),
      const_w_src(const_src ? l.num(p.source_bits, 2 * p.id_sources[0]) : zero),
      failed(timeout ? l.state("timeout.failed", 1) : zero), silent(report_only ? failed : zero),
      profile{p.id_bits, p.packet_len_bits, p.start_address, address_bits} {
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

ValueId CompactOutletLowering::fold_id(ValueId source, std::optional<ValueId> id,
                                       unsigned direction, unsigned width) {
  auto constant = l.num(width, 0);
  for (unsigned k = sources; k-- > 0;) {
    const auto &entry = p.id_route->sources[k];
    const std::uint64_t written = entry.direction && direction == 0 ? 1 : 0;
    const auto value = [&](unsigned f) {
      return l.num(width, fold_slices(entry.flows[f], width) ^ written);
    };
    auto flow = value(0);
    if (id && !entry.ranges.empty()) {
      std::vector<ValueId> values;
      for (unsigned f = 0; f < entry.flows.size(); ++f)
        values.push_back(value(f));
      flow = class_value(l.b, *id, entry.ranges, values);
    }
    constant = !p.source_bits
                   ? flow
                   : l.pick(l.eq(source, 2 * p.id_sources[k] + direction), flow, constant);
  }
  if (!id)
    return constant;
  const auto below = p.id_route->direction_bits;
  const auto placed = below ? l.b.concat(*id, l.num(below, 0)) : *id;
  auto folded = constant;
  for (unsigned at = 0; at < p.id_bits + below; at += width)
    folded = fold_pair(folded,
                       l.fit(l.b.slice(placed, at, std::min(width, p.id_bits + below - at)), width),
                       width);
  return folded;
}

std::optional<ValueId> CompactOutletLowering::route_class_index(ValueId source,
                                                                std::optional<ValueId> id,
                                                                unsigned direction) {
  const auto flow_index_bits = p.id_key.index_bits;
  if (!flow_index_bits)
    return std::nullopt;
  std::optional<ValueId> index;
  for (unsigned k = 0; k < sources; ++k) {
    const auto &entry = p.id_key.sources[k];
    const auto value = [&](unsigned f) { return l.num(flow_index_bits, entry.flows[f]); };
    auto flow = value(0);
    if (id && !entry.ranges.empty()) {
      std::vector<ValueId> values;
      for (unsigned f = 0; f < entry.flows.size(); ++f)
        values.push_back(value(f));
      flow = class_value(l.b, *id, entry.ranges, values);
    }
    if (p.source_bits)
      flow = l.pick(l.eq(source, 2 * p.id_sources[k] + direction), flow, l.num(flow_index_bits, 0));
    index = index ? l.either(*index, flow) : flow;
  }
  return index;
}

std::optional<ValueId> CompactOutletLowering::id_key(ValueId source, std::optional<ValueId> id,
                                                     unsigned direction, unsigned width) {
  const auto id_w = p.id_key.id_bits.value_or(std::min(p.id_bits, width));
  const auto index = route_class_index(source, id, direction);
  if (!id_w)
    return index;
  const auto low = l.fit(*id, id_w);
  return index ? l.b.concat(low, *index) : low;
}

ValueId CompactOutletLowering::owner_flags(ValueId user) {
  const auto &flags = p.exclusive_target.id_flags;
  return std::accumulate(
      flags.begin() + 1, flags.end(), l.b.slice(user, flags.front(), 1),
      [&](ValueId low, unsigned flag) { return l.b.concat(l.b.slice(user, flag, 1), low); });
}

ValueId CompactOutletLowering::field_flow(ValueId address) {
  if (!p.stripes.empty())
    return mapping_decode::flow(l, address, address_bits, p.mappings, p.stripes, flow_bits);
  const auto fallback = p.mappings.back().flow;
  auto flow = l.num(flow_bits, fallback);
  for (const auto &mapping : p.mappings)
    if (mapping.flow != fallback)
      flow = l.pick(l.within(address, mapping.base, mapping.base + mapping.size),
                    l.num(flow_bits, mapping.flow), flow);
  return flow;
}

ValueId CompactOutletLowering::decode_flow(ValueId address) {
  if (!flow_bits)
    return zero;
  const auto width = target_id_bits - flow_bits;
  return p.id_route || !width
             ? mapping_decode::flow(l, address, address_bits, p.mappings, p.stripes, flow_bits)
             : field_flow(address);
}

ValueId CompactOutletLowering::target_id(ValueId source, std::optional<ValueId> id,
                                         unsigned direction, ValueId address,
                                         std::optional<std::pair<ValueId, ValueId>> owner) {
  if (!target_id_bits)
    return zero;
  const auto width = target_id_bits - flow_bits;
  std::optional<ValueId> sequence;
  if (width) {
    if (p.id_route) {
      auto folded = fold_id(source, id, direction, width);
      if (!p.id_route->target_paths.empty()) {
        auto number = l.num(width, fold_slices(p.id_route->target_paths.front(), width));
        const auto flow = flow_bits ? mapping_decode::flow(l, address, address_bits, p.mappings,
                                                           p.stripes, flow_bits)
                                    : zero;
        for (unsigned g = 1; g < p.id_route->target_paths.size(); ++g)
          number = l.pick(l.eq(flow, g),
                          l.num(width, fold_slices(p.id_route->target_paths[g], width)), number);
        folded = fold_pair(folded, number, width);
      }
      sequence = folded;
    } else {
      const auto key = id_key(source, id, direction, width);
      sequence = key ? l.fit(*key, width) : l.num(width, 0);
    }
    if (owner) {
      if (!p.exclusive_ids.sources.empty() && !p.exclusive_ids.shared) {
        const auto key =
            exclusive_sequence(l, p.exclusive_ids, source, id, owner->second, direction, width);
        sequence = l.pick(owner->first, key, *sequence);
      } else {
        const auto low_first = l.fit(owner_flags(owner->second), width);
        auto flags = l.b.slice(low_first, 0, 1);
        for (unsigned k = 1; k < width; ++k)
          flags = l.b.concat(flags, l.b.slice(low_first, k, 1));
        sequence = l.pick(owner->first, flags, *sequence);
      }
    }
  }
  if (!flow_bits)
    return sequence.value_or(zero);
  const auto flow = decode_flow(address);
  return sequence ? l.b.concat(flow, *sequence) : flow;
}

ValueId CompactOutletLowering::recover_key(ValueId source, std::optional<ValueId> id, ValueId flow,
                                           ValueId key_seq, unsigned direction) {
  if (!target_id_bits)
    return zero;
  const auto width = target_id_bits - flow_bits;
  std::optional<ValueId> sequence;
  if (width) {
    if (q_bits) {
      sequence = key_seq;
    } else {
      const auto key = id_key(source, id, direction, width);
      sequence = key ? l.fit(*key, width) : l.num(width, 0);
    }
  }
  if (!flow_bits)
    return sequence.value_or(zero);
  return sequence ? l.b.concat(flow, *sequence) : flow;
}

ValueId CompactOutletLowering::id_to_port(ValueId id) {
  const auto sequence = target_id_bits - flow_bits;
  if (!flow_bits || !sequence)
    return id;
  return l.b.concat(l.b.slice(id, 0, sequence), l.b.slice(id, sequence, flow_bits));
}

ValueId CompactOutletLowering::id_from_port(ValueId port) {
  const auto sequence = target_id_bits - flow_bits;
  if (!flow_bits || !sequence)
    return port;
  return l.b.concat(l.b.slice(port, 0, flow_bits), l.b.slice(port, flow_bits, sequence));
}

ValueId CompactOutletLowering::miss(ValueId address) {
  if (!windowed)
    return zero;
  const std::uint64_t space = std::uint64_t{1} << address_bits;
  return l.inv(p.stripes.empty() && p.mappings.front().size == space
                   ? one
                   : mapping_decode::any(l, address, address_bits, p.mappings, p.stripes));
}

ValueId CompactOutletLowering::unknown_source(ValueId source, unsigned direction) {
  const auto known = std::accumulate(
      p.id_sources.begin(), p.id_sources.end(), zero,
      [&](ValueId any, unsigned si) { return l.either(any, l.eq(source, 2 * si + direction)); });
  return l.inv(known);
}

ValueId CompactOutletLowering::localized(ValueId address) {
  return !windowed ? address
                   : mapping_decode::local(l, address, address_bits, p.mappings, p.stripes);
}

ValueId CompactOutletLowering::owner_order(ValueId src_a, std::optional<ValueId> id_a,
                                           ValueId lock_a, const Fields &arriving) {
  auto same = l.either(lock_a, arriving.at("lock"));
  if (stored_source_bits)
    same = l.both(same, l.same(src_a, arriving.at("source")));
  if (p.id_bits)
    same = l.both(same, l.same(*id_a, arriving.at("id")));
  return same;
}

// Whether a read and a write have one initiator and one AxID. The low bit of a
// source number is the direction.
ValueId CompactOutletLowering::same_initiator(ValueId source, std::optional<ValueId> id,
                                              const Fields &other) {
  auto same = one;
  if (stored_source_bits > 1)
    same = l.same(l.b.slice(source, 1, stored_source_bits - 1),
                  l.b.slice(other.at("source"), 1, stored_source_bits - 1));
  if (p.id_bits)
    same = l.both(same, l.same(*id, other.at("id")));
  return same;
}

ValueId CompactOutletLowering::expand_address(ValueId low, unsigned width) {
  if (width == 0)
    return l.num(address_bits, 0);
  if (p.arrival.keep && width == p.arrival.keep && width < address_bits)
    return l.global(l.b.concat(l.num(address_bits - width, p.arrival.base >> width), low));
  return l.fit(low, address_bits);
}

std::optional<ValueId> CompactOutletLowering::b_groups(std::optional<ValueId> trace) {
  if (!trace)
    return std::nullopt;
  const auto &g = p.byte_groups;
  return groups::flags(l, *trace, p.data_bits / 8, g.bits(), g.trace_bit());
}

ValueId CompactOutletLowering::ruser_in() {
  if (!ruser_port)
    ruser_port = in("axi", "ruser", p.response_user_port_bits + p.data_ports.user);
  return *ruser_port;
}

std::optional<ValueId> CompactOutletLowering::read_groups(ValueId ok,
                                                          std::optional<ValueId> dataless) {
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
  // A CMO completion has no data sidebands, while RTRACE still marks the transfer.
  if (dataless && (user || poison)) {
    const auto keep_data = l.inv(*dataless);
    if (user)
      user = l.pick(keep_data, *user, l.num(l.width(*user), 0));
    if (poison)
      poison = l.pick(keep_data, *poison, l.num(l.width(*poison), 0));
  }
  const auto &g = p.byte_groups;
  const auto composed = groups::compose(
      l, g, bytes, g.user ? user : std::nullopt, g.poison ? poison : std::nullopt,
      g.trace ? trace : std::nullopt, l.b.unary(Op::BitNot, l.num(bytes, 0), bytes));
  return l.pick(ok, composed, l.num(bytes * g.bits(), 0));
}

ValueId CompactOutletLowering::read_cmo_opcode(ValueId code) {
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

void CompactOutletLowering::write_group_outputs(std::optional<ValueId> held, ValueId strobes) {
  const unsigned bytes = p.data_bits / 8;
  const auto &g = p.byte_groups;
  std::optional<ValueId> grp;
  if (held)
    grp = l.both(*held, groups::gather(l, strobe_lanes(l.b, strobes, bytes), bytes, g.bits()));
  if (p.data_ports.user)
    out("axi", "wuser",
        grp && g.user ? groups::part(l, *grp, bytes, g.bits(), 0, g.user)
                      : l.num(p.data_ports.user, 0));
  if (p.data_ports.poison)
    out("axi", "wpoison",
        grp && g.poison ? groups::granules(l, *grp, bytes, g.bits(), g.poison_bit())
                        : l.num((bytes + 7) / 8, 0));
  if (p.data_ports.trace)
    out("axi", "wtrace",
        grp && g.trace ? groups::any_bit(l, *grp, bytes, g.bits(), g.trace_bit()) : zero);
}

void CompactOutletLowering::response_face(const std::string &face, ValueId valid, ValueId address,
                                          ValueId code, ValueId first, ValueId last, ValueId data,
                                          ValueId size, std::optional<ValueId> id,
                                          std::optional<ValueId> source, std::optional<ValueId> tag,
                                          ValueId exclusive_okay, std::optional<ValueId> user,
                                          std::optional<ValueId> data_groups,
                                          ValueId count_override, ValueId error_flag) {
  out(face, "valid", active(valid));
  out(face, "address", address);
  out(face, "result", code);
  if (p.exclusive)
    out(face, "exclusive_okay", exclusive_okay);
  if (p.tag_match)
    out(face, "tag_match", l.num(2, tag_match_none));
  if (p.response_user_bits)
    out(face, "user", user.value_or(l.num(p.response_user_bits, 0)));
  const unsigned cbits = burst_count_bits(p.data_bits);
  if (face == "wrsp") {
    out(face, "count", l.num(cbits, 4));
  } else {
    const auto beat_bytes = l.pow2(size, cbits, sizes - 1);
    const auto beat_count =
        cursor_bits ? l.minus(beat_bytes, l.both(l.fit(address, cbits), l.dec(beat_bytes)))
                    : beat_bytes;
    out(face, "count", l.pick(count_override, l.num(cbits, 4), beat_count));
  }
  out(face, "error", error_flag);
  out(face, "first", first);
  out(face, "last", last);
  out(face, "data", data);
  if (p.data_user_bits_per_byte)
    out(face, "data_user",
        data_groups.value_or(l.num(p.data_bits / 8 * p.data_user_bits_per_byte, 0)));
  if (p.memory_tags)
    out(face, "granules", l.num(tag_granules_width(p.data_bits / 8, true), 0));
  if (p.tag_bits)
    out(face, "tag", tag.value());
  if (p.id_bits)
    out(face, "id", id.value());
  if (p.source_bits)
    out(face, "source", source.value());
}

void CompactOutletLowering::build() {
  using namespace slot_trees;
  // ---------------- 1. Inputs & Optional Fused Write Gatherer ----------------
  const Fields w_in = request("wreq");
  const Fields r = request("rreq");
  const unsigned bytes = p.data_bits / 8;
  const unsigned t_word = std::bit_width(bytes) - 1;
  const bool use_w_merge = p.fused_merge && !p.read_only;
  const bool merge_net_orig = use_w_merge && network;

  // Fused write-side beat gatherer (shares w.data/w.strobes as its gathering word; only shifted
  // multi-word narrow WRAP writes keep a hold word; zero states when !use_w_merge).
  const auto wdata_reg = !p.read_only ? l.state("w.data", p.data_bits) : l.num(p.data_bits, 0);
  const auto wstrb_reg = !p.read_only ? l.state("w.strobes", bytes) : l.num(bytes, 0);
  std::optional<ValueId> wgroups_reg;
  if (!p.read_only && p.carry_groups)
    wgroups_reg = l.state("w.data_user", bytes * p.data_user_bits_per_byte);

  Fields w = w_in;
  ValueId w_merge_emits = one, w_merge_pass = one;
  ValueId w_orig_addr = w_in.at("address");
  struct WriteMergeRegs {
    ValueId active_pkt{}, mode{}, length{}, size{}, start{}, kind{}, start_word{}, shift{};
    ValueId fresh_word{}, hold_data{}, hold_be{}, sent{}, acc_error{};
    ValueId hold_groups{}, level{}, orig_addr{};
    ValueId keep_word{}, emit_word{}, to_hold{}, emit_hold{};
    ValueId word_data{}, word_be{}, hold_now_data{}, hold_now_be{};
    ValueId word_groups{}, hold_now_groups{};
    Axi4WidthPlan plan{};
    ValueId shift_now{}, start_word_in{};
  } wm{};
  if (use_w_merge) {
    const auto w_start_in = w_in.at(p.start_address ? "start_address" : "address");
    const bool w_is_global = l.global_addresses.contains(w_start_in.index);
    const unsigned in_ab = l.width(w_start_in);
    const unsigned keep_ab = l.narrows(in_ab) ? l.block.keep : in_ab;
    const unsigned sw_bits = keep_ab - t_word;
    wm.plan = compute_fused_plan(l, w_in, true, bytes, t_word, p.packet_len_bits);
    const auto start_off = l.b.slice(w_start_in, 0, t_word);
    wm.shift_now = l.both(l.eq(wm.plan.mode, 2), l.inv(l.eq(start_off, 0)));
    wm.start_word_in = l.b.slice(w_start_in, t_word, sw_bits);

    wm.active_pkt = l.state("w.merge.active", 1);
    wm.mode = l.state("w.merge.mode", 2);
    wm.length = l.state("w.merge.length", p.packet_len_bits);
    wm.size = l.state("w.merge.size", 3);
    wm.start = l.address_state("w.merge.start", in_ab);
    wm.kind = l.state("w.merge.kind", 2);
    wm.start_word = l.state("w.merge.start_word", sw_bits);
    wm.shift = l.state("w.merge.shift", 1);
    wm.fresh_word = l.state("w.merge.fresh_word", 1);
    wm.hold_data = l.state("w.merge.hold_data", p.data_bits);
    wm.hold_be = l.state("w.merge.hold_be", bytes);
    wm.sent = l.state("w.merge.sent", 1);
    wm.acc_error = l.state("w.merge.error", 1);
    if (p.carry_groups) {
      const unsigned gbits = bytes * p.data_user_bits_per_byte;
      wm.hold_groups = l.state("w.merge.hold_data_user", gbits);
    }
    if (p.level_bits)
      wm.level = l.state("w.merge.level", p.level_bits);
    if (w_addr_bits)
      wm.orig_addr = l.state("w.merge.orig_addr", w_addr_bits);

    const auto in_first = w_in.at("first");
    const auto in_last_w = w_in.at("last");
    const auto beat_mode = l.pick(in_first, wm.plan.mode, wm.mode);
    const auto beat_shift = l.pick(in_first, wm.shift_now, wm.shift);
    const auto beat_start_word = l.pick(in_first, wm.start_word_in, wm.start_word);
    w_merge_pass = l.eq(beat_mode, 0);
    const auto beat_word_hi = l.b.slice(w_in.at("address"), t_word, sw_bits);
    const auto beat_word_full =
        l.b.concat(l.b.slice(w_in.at("address"), t_word, in_ab - t_word), l.num(t_word, 0));
    const auto data_mask = strobe_lanes(l.b, w_in.at("be"), bytes);
    auto merge_into = [&](ValueId data, ValueId be, bool fresh) {
      const auto kept = fresh ? l.num(p.data_bits, 0) : data;
      return std::pair{l.either(l.both(kept, l.b.unary(Op::BitNot, data_mask, p.data_bits)),
                                l.both(w_in.at("data"), data_mask)),
                       l.either(fresh ? l.num(bytes, 0) : be, w_in.at("be"))};
    };
    const auto small_wrap = l.both(l.eq(beat_mode, 1), l.eq(w_in.at("burst"), 2));
    const auto word_done = l.either(in_last_w, l.both(l.inv(small_wrap), w_in.at("ends")));
    const auto in_start = l.both(beat_shift, l.same(beat_word_hi, beat_start_word));
    const auto cur_fresh = l.either(in_first, wm.fresh_word);
    const auto [fresh_data, fresh_be] = merge_into(wdata_reg, wstrb_reg, true);
    const auto [merged_data, merged_be] = merge_into(wdata_reg, wstrb_reg, false);
    const auto [held_data, held_be] = merge_into(wm.hold_data, wm.hold_be, false);
    wm.word_data = l.pick(cur_fresh, fresh_data, merged_data);
    wm.word_be = l.pick(cur_fresh, fresh_be, merged_be);
    wm.hold_now_data = l.pick(in_first, fresh_data, held_data);
    wm.hold_now_be = l.pick(in_first, fresh_be, held_be);

    wm.emit_hold = l.both(in_start, in_last_w);
    wm.to_hold = l.both(in_start, l.inv(in_last_w));
    wm.emit_word = l.both(l.inv(in_start), word_done);
    wm.keep_word = l.every(std::array{l.inv(w_merge_pass), l.inv(in_start), l.inv(word_done)});
    w_merge_emits = l.either(w_merge_pass, l.either(wm.emit_hold, wm.emit_word));

    const auto beat_length = l.pick(in_first, wm.plan.length, wm.length);
    const auto beat_size = l.pick(in_first, wm.plan.size, wm.size);
    const auto beat_start = l.pick(in_first, wm.plan.start, wm.start);
    const auto beat_kind = l.pick(in_first, wm.plan.kind, wm.kind);
    const auto low_sz =
        l.per_size(beat_size, t_word, [&](unsigned n) { return l.num(in_ab, (1ULL << n) - 1); });
    const auto beat_start_floored = l.both(beat_start, l.b.unary(Op::BitNot, low_sz, in_ab));

    w["valid"] = active(l.both(w_in.at("valid"), w_merge_emits));
    w["data"] =
        l.pick(w_merge_pass, w_in.at("data"), l.pick(wm.emit_hold, wm.hold_now_data, wm.word_data));
    w["be"] = l.pick(w_merge_pass, w_in.at("be"), l.pick(wm.emit_hold, wm.hold_now_be, wm.word_be));
    w["address"] = l.pick(w_merge_pass, w_in.at("address"),
                          l.pick(l.eq(beat_size, t_word), beat_word_full, beat_start_floored));
    if (w_is_global)
      w["address"] = l.global(w["address"]);
    w["first"] = l.pick(w_merge_pass, in_first, l.inv(l.pick(in_first, zero, wm.sent)));
    w["error"] = l.either(l.pick(in_first, zero, wm.acc_error), w_in.at("error"));
    w["length"] = l.pick(w_merge_pass, w_in.at("length"), beat_length);
    w["size"] = l.pick(w_merge_pass, w_in.at("size"), beat_size);
    if (p.start_address) {
      w["start_address"] = l.pick(w_merge_pass, w_in.at("start_address"), beat_start);
      if (w_is_global)
        w["start_address"] = l.global(w["start_address"]);
    }
    w["burst"] = l.pick(w_merge_pass, w_in.at("burst"),
                        l.pick(l.eq(beat_kind, 2), l.num(2, 2), l.num(2, 1)));
    w["count"] = l.pick(w_merge_pass, w_in.at("count"),
                        l.pow2(beat_size, burst_count_bits(p.data_bits), t_word));
    if (p.carry_groups) {
      const auto gpb = p.data_user_bits_per_byte;
      auto merge_g = [&](std::optional<ValueId> held_g) {
        const auto kept = held_g ? groups::spread(l, *held_g, bytes, gpb) : l.num(p.data_bits, 0);
        return groups::gather(
            l,
            l.either(l.both(kept, l.b.unary(Op::BitNot, data_mask, p.data_bits)),
                     l.both(groups::spread(l, w_in.at("data_user"), bytes, gpb), data_mask)),
            bytes, gpb);
      };
      const auto fresh_g = merge_g(std::nullopt);
      wm.word_groups = l.pick(cur_fresh, fresh_g, merge_g(*wgroups_reg));
      wm.hold_now_groups = l.pick(in_first, fresh_g, merge_g(wm.hold_groups));
      w["data_user"] = l.pick(w_merge_pass, w_in.at("data_user"),
                              l.pick(wm.emit_hold, wm.hold_now_groups, wm.word_groups));
    }
    if (p.level_bits)
      w["level"] = l.pick(in_first, w_in.at("level"), wm.level);
    if (w_addr_bits) {
      w_orig_addr =
          l.pick(w_merge_pass, w_in.at("address"),
                 l.pick(in_first, w_in.at("address"), expand_address(wm.orig_addr, w_addr_bits)));
      if (w_is_global)
        w_orig_addr = l.global(w_orig_addr);
    }
  }
  const auto target_awready = in("axi", "awready", 1);
  const auto target_wready = in("axi", "wready", 1);
  const auto target_bvalid = in("axi", "bvalid", 1);
  const auto target_bresp = in("axi", "bresp", p.bresp_bits);
  const auto target_bid_raw = target_id_bits ? in("axi", "bid", phys_id_bits) : zero;
  const auto target_arready = in("axi", "arready", 1);
  const auto target_rvalid = in("axi", "rvalid", 1);
  const auto target_rdata = in("axi", "rdata", p.data_bits);
  const auto target_rresp = in("axi", "rresp", p.rresp_bits);
  const auto target_rlast = in("axi", "rlast", 1);
  const auto target_rid_raw = target_id_bits ? in("axi", "rid", phys_id_bits) : zero;
  const auto wrsp_ready = in("wrsp", "ready", 1);
  const auto rrsp_ready = in("rrsp", "ready", 1);
  std::optional<ValueId> btrace_port;
  if (p.data_ports.trace)
    btrace_port = in("axi", "btrace", 1);
  if (p.echo.unique) {
    in("axi", "bidunq", 1);
    in("axi", "ridunq", 1);
  }
  if (p.echo.write_loop)
    in("axi", "bloop", p.echo.write_loop);
  if (p.echo.read_loop)
    in("axi", "rloop", p.echo.read_loop);

  const auto hint_w_admit =
      p.admitted ? l.b.input("nl_hint_write_admit", 1, "hint", "write_admit") : zero;
  const auto hint_r_admit =
      p.admitted ? l.b.input("nl_hint_read_admit", 1, "hint", "read_admit") : zero;
  const auto hint_w_picked =
      p.merger_hints ? l.b.input("nl_hint_write_picked", 1, "hint", "write_picked") : one;
  const auto hint_r_picked =
      p.merger_hints ? l.b.input("nl_hint_read_picked", 1, "hint", "read_picked") : one;

  // ---------------- 2. Declare states ----------------
  // Pool counters, registered full/nearly-full flags (K-invariant READY boundary), and delayed
  // 1-cycle credit release.
  const auto pool_count = shared_pool ? l.state("pool.count", pool_bits) : zero;
  const auto pool_full = shared_pool ? l.state("pool.full", 1) : zero;
  const auto pool_nearly_full =
      shared_pool && total_cap >= 2 ? l.state("pool.nearly_full", 1) : zero;
  const auto pool_r_count = shared_pool ? zero : l.state("pool.read_count", r_count_bits);
  const auto pool_w_count = shared_pool ? zero : l.state("pool.write_count", w_count_bits);
  const auto pool_r_full = shared_pool ? zero : l.state("pool.read_full", 1);
  const auto pool_w_full = shared_pool ? zero : l.state("pool.write_full", 1);
  const auto write_turn = shared_pool && p.separate ? l.state("pool.write_turn", 1) : zero;
  const auto read_release = l.state("pool.read_release", 1);
  const auto read_release_row = l.state("pool.read_release_row", r_index_bits);
  const auto write_release = l.state("pool.write_release", 1);
  const auto write_release_row = l.state("pool.write_release_row", w_index_bits);
  const auto write_release_has_row = l.state("pool.write_release_has_row", 1);
  const auto r_live_count = l.state("r.live_count", r_count_bits);
  const auto w_ord_cnt = l.state("w.ord_cnt", w_count_bits);
  if (shared_pool) {
    l.bind("pool.empty", l.same(l.minus(pool_count, l.fit(read_release, pool_bits)),
                                l.fit(write_release, pool_bits)));
  } else {
    l.bind("pool.empty", l.both(l.same(pool_r_count, l.fit(read_release, r_count_bits)),
                                l.same(pool_w_count, l.fit(write_release, w_count_bits))));
  }

  // Per-key active native read progress (see predicate above).
  const bool use_keyed_progress = uses_keyed_progress(p, r_cap, target_id_bits);
  const unsigned r_num_prog_keys = use_keyed_progress ? (ilv ? (1U << target_id_bits) : 1U) : 0U;
  std::vector<ValueId> key_in_prog(r_num_prog_keys), key_left(r_num_prog_keys),
      key_cursor(r_num_prog_keys);
  for (unsigned j = 0; j < r_num_prog_keys; ++j) {
    const auto at = "r.key" + std::to_string(j) + ".";
    key_in_prog[j] = l.state(at + "in_prog", 1);
    key_left[j] = l.state(at + "left", p.packet_len_bits);
    if (cursor_bits)
      key_cursor[j] = l.state(at + "cursor", cursor_bits);
  }

  // Per-key armed-write presence bitmap (`w.key#.has`) replaces the K-wide write-key comparator
  // array whenever the key space is strictly smaller than `w_cap` and <= 16 keys.
  const bool use_w_key_bitmap = (target_id_bits <= 4) && ((1U << target_id_bits) < w_cap);
  const unsigned w_num_has_keys = use_w_key_bitmap ? (1U << target_id_bits) : 0U;
  std::vector<ValueId> w_key_has(w_num_has_keys);
  for (unsigned j = 0; j < w_num_has_keys; ++j)
    w_key_has[j] = l.state("w.key" + std::to_string(j) + ".has", 1);

  // Compacting global arrival-order queue(s): shared pool uses a single dual-ended array
  // `r.ord[0..K-1]` where reads grow upward from 0 and armed writes grow downward from K-1;
  // split pool uses separate `r.ord[0..R-1]` and `w.ord[0..W-1]`.
  const bool id_in_key = elides_row_id(p, target_id_bits, flow_bits, q_bits);
  const bool r_ord_has_key =
      target_id_bits > 0 && (!p.write_only || shared_pool || id_in_key || flow_bits > 0);
  std::vector<OrderEntry> r_ord(r_cap), w_ord(shared_pool ? 0U : w_cap);
  for (unsigned i = 0; i < r_cap; ++i) {
    const auto at = "r.ord" + std::to_string(i) + ".";
    r_ord[i].row = l.state(at + "row", r_index_bits);
    r_ord[i].tag = l.state(at + "tag", 2);
    if (r_ord_has_key)
      r_ord[i].key = l.state(at + "key", target_id_bits);
  }
  for (unsigned i = 0; i < w_ord.size(); ++i) {
    const auto at = "w.ord" + std::to_string(i) + ".";
    w_ord[i].row = l.state(at + "row", w_index_bits);
    w_ord[i].tag = l.state(at + "tag", 2);
    if (target_id_bits)
      w_ord[i].key = l.state(at + "key", target_id_bits);
  }
  const auto w_ord_at = [&](unsigned q) -> const OrderEntry & {
    return shared_pool ? r_ord[total_cap - 1U - q] : w_ord[q];
  };

  // Row table(s). Shared pool puts K rows under r.row#.*; split pool puts R under r.row#.* and W
  // under w.row#.*. When `id_in_key` holds, `row.id` is recovered directly from the order-queue
  // key; `flow` and `key_seq` are always recovered from the order-queue key.
  const bool need_sep_w_code = !shared_pool || network || p.result_bits > 2;
  const bool row_burst_only = has_shape && use_keyed_progress;
  const bool store_is_miss = windowed && (timeout != 0 || p.write_only || !const_src);
  const unsigned key_seq_w = target_id_bits - flow_bits;
  const unsigned key_idx_w = p.id_key.index_bits;
  std::vector<CompactRow> r_rows(r_cap);
  for (unsigned k = 0; k < r_cap; ++k) {
    const auto at = "r.row" + std::to_string(k) + ".";
    auto &row = r_rows[k];
    row.occupied = l.state(at + "occupied", 1);
    row.is_read = (shared_pool && (owned || network)) ? l.state(at + "is_read", 1) : one;
    if (store_is_miss)
      row.is_miss = l.state(at + "is_miss", 1);
    if (!use_keyed_progress)
      row.first = l.state(at + "first", 1);
    if (p.fused_merge)
      row.merge = l.state(at + "merge", 1);
    if (has_read_cmo)
      row.dataless = l.state(at + "dataless", 1);
    if (p.id_bits && !id_in_key)
      row.id = l.state(at + "id", p.id_bits);
    if (stored_source_bits)
      row.source = l.state(at + "source", stored_source_bits);
    if (p.tag_bits)
      row.tag = l.state(at + "tag", p.tag_bits);
    row.size = l.state(at + "size", 3);
    row.left = l.state(at + "left", p.packet_len_bits);
    if (has_shape)
      row.shape = row_burst_only ? l.state(at + "burst", 2) : l.state(at + "shape", 3);
    if (cursor_bits)
      row.cursor = l.state(at + "cursor", cursor_bits);
    if (passthrough || network)
      row.lock = l.state(at + "lock", 1);
    if (has_ruser && !p.write_only)
      row.user_head = l.state(at + "user_head", p.response_user_bits);
    if (shared_pool) {
      if (owned)
        row.w_armed = l.state(at + "w_armed", 1);
      if (network)
        row.w_nat = l.state(at + "w_nat", 1);
      if (need_sep_w_code) {
        row.w_bad = l.state(at + "bad", 1);
        row.w_code = l.state(at + "code", p.result_bits);
      }
      if (w_addr_bits)
        row.w_addr = l.state(at + "w_addr", w_addr_bits);
      if (network) {
        row.w_excl_fail = use_keyed_progress ? l.state(at + "exclusive_fail", 1) : row.first;
        row.w_size = row.size;
        row.w_length = row.left;
        row.w_burst = has_shape ? (row_burst_only ? row.shape : l.b.slice(row.shape, 0, 2))
                                : l.state(at + "w_burst", 2);
      }
    }
  }
  std::vector<CompactRow> w_rows(shared_pool ? 0U : w_cap);
  for (unsigned k = 0; k < w_rows.size(); ++k) {
    const auto at = "w.row" + std::to_string(k) + ".";
    auto &row = w_rows[k];
    row.occupied = l.state(at + "occupied", 1);
    row.is_read = zero;
    if (owned)
      row.w_armed = l.state(at + "w_armed", 1);
    if (network)
      row.w_nat = l.state(at + "w_nat", 1);
    row.w_bad = l.state(at + "bad", 1);
    row.w_code = l.state(at + "code", p.result_bits);
    if (p.id_bits && !id_in_key)
      row.id = l.state(at + "id", p.id_bits);
    if (stored_source_bits)
      row.source = l.state(at + "source", stored_source_bits);
    if (p.tag_bits)
      row.tag = l.state(at + "tag", p.tag_bits);
    if (passthrough || network)
      row.lock = l.state(at + "lock", 1);
    if (network) {
      row.w_excl_fail = l.state(at + "exclusive_fail", 1);
      row.w_size = l.state(at + "size", 3);
      row.w_length = l.state(at + "length", p.packet_len_bits);
      row.w_burst = l.state(at + "burst", 2);
    }
    if (w_addr_bits)
      row.w_addr = l.state(at + "address", w_addr_bits);
  }
  auto &w_table = shared_pool ? r_rows : w_rows;

  // Write front-end & B hold states.
  const auto wb = l.state("w.busy", 1);
  const auto wp = l.state("w.aw_pending", 1);
  const auto wd = l.state("w.done", 1);
  const auto wf = l.state("w.full", 1);
  const auto w_reject = l.state("w.reject", 1);
  const auto w_bad = l.state("w.bad", 1);
  const auto w_rem = l.state("w.remaining", p.packet_len_bits);
  const auto head_in = l.state("w.head_beat_in", 1);
  const auto head_pending = l.state("w.head_pending", 1);
  const auto wlast = l.state("w.beat_last", 1);
  const auto wdrop = l.state("w.beat_drop", 1);
  const auto aw_row = l.state("w.aw_row", w_index_bits);
  const auto w_admit_row = l.state("w.admit_row", w_index_bits);
  const auto w_miss = windowed ? l.state("w.miss", 1) : zero;
  const auto w_excl = (network || p.exclusive_ids.shared) ? l.state("w.exclusive_fail", 1) : zero;
  const auto w_tail_pending = l.state("w.tail_pending", 1);
  const auto w_tail_pos = l.state("w.tail_pos", w_index_bits);
  const auto owner_gone = owned ? l.state("w.compact_owner_gone", 1) : zero;
  const auto gone_source =
      owned && stored_source_bits ? l.state("w.gone.source", stored_source_bits) : const_w_src;
  const auto gone_id = owned && p.id_bits ? l.state("w.gone.id", p.id_bits) : zero;
  const auto gone_lock = owned ? l.state("w.gone.lock", 1) : zero;

  // AW head descriptor registers (port-ready values + write-row metadata).
  const auto aw_addr = !p.read_only ? l.state("w.aw.addr", p.address_bits) : zero;
  const auto aw_len = !p.read_only ? l.state("w.aw.len", axi_len_bits) : zero;
  const auto aw_size = !p.read_only || network ? l.state("w.aw.size", 3) : zero;
  const auto aw_burst = !p.read_only || network ? l.state("w.aw.burst", 2) : zero;
  const auto aw_cache = !p.read_only ? l.state("w.aw.cache", 4) : zero;
  const auto aw_prot = !p.read_only ? l.state("w.aw.prot", 3) : zero;
  const auto aw_region = !p.read_only && p.region_port ? l.state("w.aw.region", 4) : zero;
  const auto aw_qos = !p.read_only && !p.axqos_levels.empty() ? l.state("w.aw.qos", 4) : zero;
  const auto aw_user = !p.read_only && !p.user.empty()
                           ? l.state("w.aw.user", static_cast<unsigned>(p.user.size()))
                           : zero;
  const auto aw_lock = passthrough || network ? l.state("w.aw.lock", 1) : zero;
  const auto aw_id_reg = p.id_bits ? l.state("w.aw.id", p.id_bits) : zero;
  const auto aw_src_reg =
      stored_source_bits ? l.state("w.aw.source", stored_source_bits) : const_w_src;
  const auto aw_tag_reg = p.tag_bits ? l.state("w.aw.tag", p.tag_bits) : zero;
  const auto aw_flow_reg = flow_bits ? l.state("w.aw.flow", flow_bits) : zero;
  const auto aw_key_seq_reg = q_bits ? l.state("w.aw.key", q_bits) : zero;
  const auto aw_w_addr = w_addr_bits ? l.state("w.aw.w_addr", w_addr_bits) : zero;
  const auto aw_net_len = network ? l.state("w.aw.length", p.packet_len_bits) : zero;
  const auto aw_net_size = merge_net_orig ? l.state("w.aw.orig_size", 3) : aw_size;
  const auto aw_net_burst = merge_net_orig ? l.state("w.aw.orig_burst", 2) : aw_burst;
  const auto held_aw = write_timer ? l.state("timeout.awvalid", 1) : zero;
  const auto held_w = write_timer ? l.state("timeout.wvalid", 1) : zero;

  // Parked B and single B hold register.
  const auto b_parked = !p.read_only ? l.state("w.b_parked", 1) : zero;
  const auto b_parked_id = !p.read_only && target_id_bits ? l.state("w.b_parked_id", target_id_bits)
                                                          : l.num(std::max(1U, target_id_bits), 0);
  const auto b_parked_phys = !p.read_only && pooled ? l.state("w.b_parked_phys", phys_id_bits)
                                                    : l.num(std::max(1U, phys_id_bits), 0);
  const auto b_parked_resp =
      !p.read_only ? l.state("w.b_parked_resp", p.bresp_bits) : l.num(p.bresp_bits, 0);
  const auto b_parked_user = !p.read_only && has_buser
                                 ? l.state("w.b_parked_user", p.response_user_bits)
                                 : (has_buser ? l.num(p.response_user_bits, 0) : zero);
  const auto b_parked_trace = !p.read_only && has_btrace ? l.state("w.b_parked_trace", 1) : zero;
  const auto b_loc_valid = l.state("w.b_loc.valid", 1);
  const auto b_loc_row = l.state("w.b_loc.row", w_index_bits);
  const auto b_loc_pos = l.state("w.b_loc.pos", w_index_bits);
  const auto b_loc_key = target_id_bits ? l.state("w.b_loc.key", target_id_bits) : zero;
  const auto b_loc_is_nat = timeout ? l.state("w.b_loc.is_nat", 1) : zero;
  // Set by a local answer, cleared by a target B: the next matching B goes before the next local.
  const auto b_turn = !p.read_only ? l.state("w.b_turn", 1) : zero;

  const auto bhold_valid = l.state("w.bhold.valid", 1);
  const auto bhold_row = l.state("w.bhold.row", w_index_bits);
  const auto bhold_has_row = l.state("w.bhold.has_row", 1);
  const auto bhold_code = l.state("w.bhold.code", p.result_bits);
  const auto bhold_id = p.id_bits ? l.state("w.bhold.id", p.id_bits) : zero;
  const auto bhold_source =
      stored_source_bits ? l.state("w.bhold.source", stored_source_bits) : const_w_src;
  const auto bhold_tag = p.tag_bits ? l.state("w.bhold.tag", p.tag_bits) : zero;
  const auto bhold_flow = flow_bits ? l.state("w.bhold.flow", flow_bits) : zero;
  const auto bhold_excl = passthrough || network ? l.state("w.bhold.excl", 1) : zero;
  const auto bhold_user = has_buser ? l.state("w.bhold.user", p.response_user_bits) : zero;
  const auto bhold_trace = has_btrace ? l.state("w.bhold.trace", 1) : zero;
  const auto bhold_addr = w_addr_bits ? l.state("w.bhold.addr", w_addr_bits) : zero;

  // Fused W-side ID pool (if pooled and not read-only).
  std::vector<ValueId> w_pool_cnt, w_pool_key;
  const auto w_pool_held = pooled && !p.read_only ? l.state("w.id_pool_held", 1) : zero;
  const auto w_pool_idx =
      pooled && !p.read_only ? l.state("w.id_pool_index", w_pool_idx_bits) : zero;
  if (pooled && !p.read_only) {
    for (unsigned s = 0; s < w_pool_slots; ++s) {
      const auto name = "w.id_pool" + std::to_string(s);
      w_pool_cnt.push_back(l.state(name + ".count", w_count_bits));
      w_pool_key.push_back(l.state(name + ".key", target_id_bits));
    }
  }

  // AR head, R buffer H[0..1], local_active, and fused R-side ID pool.
  const auto ar_pending = !p.write_only ? l.state("r.ar_pending", 1) : zero;
  const auto ar_blocked = !p.write_only ? l.state("r.ar_blocked", 1) : zero;
  const auto ar_ord_pos =
      !p.write_only ? l.state("r.ar_ord_pos", r_index_bits) : l.num(r_index_bits, 0);
  const auto ar_addr = !p.write_only ? l.state("r.ar.addr", p.address_bits) : zero;
  const auto ar_len = !p.write_only ? l.state("r.ar.len", axi_len_bits) : zero;
  const auto ar_size = !p.write_only ? l.state("r.ar.size", 3) : zero;
  const auto ar_burst = !p.write_only ? l.state("r.ar.burst", 2) : zero;
  const auto ar_cache = !p.write_only ? l.state("r.ar.cache", 4) : zero;
  const auto ar_prot = !p.write_only ? l.state("r.ar.prot", 3) : zero;
  const auto ar_lock = !p.write_only && passthrough ? l.state("r.ar.lock", 1) : zero;
  const auto ar_id = !p.write_only && target_id_bits ? l.state("r.ar.id", target_id_bits)
                                                     : l.num(std::max(1U, target_id_bits), 0);
  const auto ar_region = !p.write_only && p.region_port ? l.state("r.ar.region", 4) : zero;
  const auto ar_qos = !p.write_only && !p.axqos_levels.empty() ? l.state("r.ar.qos", 4) : zero;
  const auto ar_user = !p.write_only && !p.user.empty()
                           ? l.state("r.ar.user", static_cast<unsigned>(p.user.size()))
                           : zero;
  const auto ar_snoop = has_read_snoop ? l.state("r.ar.snoop", 4) : zero;
  const auto ar_domain = has_ar_domain ? l.state("r.ar.domain", 2) : zero;
  const auto held_ar = timeout && !p.write_only ? l.state("timeout.arvalid", 1) : zero;

  std::vector<ValueId> r_pool_cnt, r_pool_key;
  const auto r_pool_held = pooled && !p.write_only ? l.state("r.id_pool_held", 1) : zero;
  const auto r_pool_idx =
      pooled && !p.write_only ? l.state("r.id_pool_index", r_pool_idx_bits) : zero;
  if (pooled && !p.write_only) {
    for (unsigned s = 0; s < r_pool_slots; ++s) {
      const auto name = "r.id_pool" + std::to_string(s);
      r_pool_cnt.push_back(l.state(name + ".count", r_count_bits));
      r_pool_key.push_back(l.state(name + ".key", target_id_bits));
    }
  }

  const auto buf_used = !p.write_only ? l.state("r.buf.used", 2) : zero;
  const auto buf_enq = !p.write_only ? l.state("r.buf.enq", 1) : zero;
  const auto buf_deq = !p.write_only ? l.state("r.buf.deq", 1) : zero;
  const auto buf_tail_p0 = !p.write_only ? l.state("r.buf.tail_pending0", 1) : zero;
  const auto buf_tail_p1 = !p.write_only ? l.state("r.buf.tail_pending1", 1) : zero;
  const auto r_owed = !p.write_only ? l.state("r.owed", r_count_bits) : zero;
  const auto r_lock_active = !p.write_only && !ilv ? l.state("r.lock_active", 1) : zero;
  const auto r_lock_pos = !p.write_only && !ilv ? l.state("r.lock_pos", r_index_bits) : zero;

  const unsigned r_ah_w = r_index_bits;
  std::array<RSlot, 2> h{};
  if (!p.write_only) {
    for (unsigned s = 0; s < 2; ++s) {
      const auto at = "r.buf" + std::to_string(s) + ".";
      h[s].data = l.state(at + "data", p.data_bits);
      if (p.carry_groups)
        h[s].data_user = l.state(at + "data_user", p.data_bits / 8 * p.data_user_bits_per_byte);
      if (has_ruser)
        h[s].user = l.state(at + "user", p.response_user_bits);
      h[s].code = l.state(at + "code", p.result_bits);
      if (passthrough || network)
        h[s].excl = l.state(at + "excl", 1);
      h[s].row = l.state(at + "row", r_index_bits);
      h[s].ahead = l.state(at + "ahead", r_ah_w);
      if (p.id_bits)
        h[s].id = l.state(at + "id", p.id_bits);
      if (stored_source_bits)
        h[s].source = l.state(at + "source", stored_source_bits);
      if (p.tag_bits)
        h[s].tag = l.state(at + "tag", p.tag_bits);
      if (flow_bits)
        h[s].flow = l.state(at + "flow", flow_bits);
      if (q_bits)
        h[s].key = l.state(at + "key", q_bits);
      h[s].size = l.state(at + "size", 3);
      if (p.fused_merge || p.response_run_bits > 0)
        h[s].shape = l.state(at + "shape", 3);
      if (cursor_bits)
        h[s].cursor = l.state(at + "cursor", cursor_bits);
      h[s].tail = l.state(at + "tail", 1);
      h[s].first = l.state(at + "first", 1);
      if (p.fused_merge) {
        h[s].merge = l.state(at + "merge", 1);
        h[s].in_start_word = l.state(at + "in_start_word", 1);
        h[s].start_low = l.state(at + "start_low", t_word);
        h[s].sub_left = l.state(at + "sub_left", p.packet_len_bits);
      }
    }
  }

  // Fixed local_active service register (`local_ahead` stores the order-queue position in 0..3 and
  // only ever decrements, so at most 2 bits suffice).
  const unsigned local_ah_w = std::min(2U, r_ah_w);
  const auto local_valid = l.state("r.local.valid", 1);
  const auto local_load_req = !p.write_only ? l.state("r.local.load_req", 1) : zero;
  const auto local_turn = !p.write_only ? l.state("r.local.turn", 1) : zero;
  const auto local_row = l.state("r.local.row", r_index_bits);
  const auto local_ahead = l.state("r.local.ahead", local_ah_w);
  const auto local_first = l.state("r.local.first", 1);
  const auto local_left = l.state("r.local.left", p.packet_len_bits);
  const auto local_size = l.state("r.local.size", 3);
  const auto local_code = l.state("r.local.code", p.result_bits);
  const auto local_miss_desc = p.failure_classes ? l.state("r.local.miss_desc", 1) : zero;
  const auto local_id = p.id_bits ? l.state("r.local.id", p.id_bits) : zero;
  const auto local_source =
      stored_source_bits ? l.state("r.local.source", stored_source_bits) : const_r_src;
  const auto local_tag = p.tag_bits ? l.state("r.local.tag", p.tag_bits) : zero;
  const auto local_flow = flow_bits ? l.state("r.local.flow", flow_bits) : zero;
  const auto local_cursor = cursor_bits ? l.state("r.local.cursor", cursor_bits) : zero;
  const auto local_shape = has_shape ? l.state("r.local.shape", 3) : zero;

  // Output arbitration and stall-lock registers.
  const auto out_stalled = l.state("r.out_stalled", 1);
  const auto out_stall_owner = l.state("r.out_stall_owner", share_resp ? 2 : 1);
  const auto out_stall_cut = ilv && !direct ? l.state("r.out_stall_cut", 1) : zero;
  const auto out_b_turn = share_resp ? l.state("r.out_b_turn", 1) : zero;
  const auto seg_mid = ilv && !direct ? l.state("r.seg_mid", 1) : zero;
  const auto burst_held = (!ilv || direct) && !p.write_only ? l.state("r.burst_held", 1) : zero;
  std::optional<beat_stage::ResponseSegment> seg_window;
  if (ilv && !direct)
    seg_window.emplace(l, l.state("r.segment_phase", 2));
  const bool has_blocks = ilv && !direct && p.interleave_beats > 1;
  const auto block_count =
      has_blocks
          ? l.state("r.join_block", static_cast<unsigned>(std::bit_width(p.interleave_beats - 1)))
          : zero;

  // ---------------- 3. Derived slot keys & free-row dual allocator ----------------
  const auto slot_key = [&](const RSlot &s) -> ValueId {
    return recover_key(stored_source_bits ? s.source : const_r_src,
                       p.id_bits ? std::optional{s.id} : std::nullopt, flow_bits ? s.flow : zero,
                       q_bits ? s.key : zero, 1);
  };

  std::vector<ValueId> r_free_flags(r_cap), w_free_flags(w_cap);
  for (unsigned k = 0; k < r_cap; ++k)
    r_free_flags[k] = l.inv(r_rows[k].occupied);
  for (unsigned k = 0; k < w_cap; ++k)
    w_free_flags[k] = l.inv(w_table[k].occupied);

  std::vector<ValueId> alloc_r_mask, alloc_w_mask;
  ValueId r_has_free_row{}, w_has_free_row{};
  if (shared_pool && p.separate) {
    const auto dual = dual_free_masks(l, r_free_flags);
    alloc_r_mask = dual.first_mask;
    alloc_w_mask = dual.last_mask;
    r_has_free_row = w_has_free_row = dual.any;
  } else if (shared_pool) {
    alloc_r_mask = first_mask_two_level(l, r_free_flags);
    alloc_w_mask = alloc_r_mask;
    r_has_free_row = w_has_free_row = p.admitted ? l.any(r_free_flags) : one;
  } else {
    alloc_r_mask = first_mask_two_level(l, r_free_flags);
    alloc_w_mask = first_mask_two_level(l, w_free_flags);
    r_has_free_row = p.admitted ? l.any(r_free_flags) : one;
    w_has_free_row = p.admitted ? l.any(w_free_flags) : one;
  }
  const auto r_alloc_idx = one_hot_index(l, alloc_r_mask, r_index_bits);
  const auto w_alloc_idx =
      (shared_pool && !p.separate) ? r_alloc_idx : one_hot_index(l, alloc_w_mask, w_index_bits);

  // ---------------- 4. Registered pool eligibility ----------------
  const auto collecting = l.bind("w.collecting", l.both(wb, l.inv(wd)));
  const auto w_wants =
      p.admitted ? zero : l.both(w.at("valid"), l.both(l.inv(collecting), l.inv(head_in)));
  const auto r_wants = p.admitted ? zero : r.at("valid");
  ValueId pool_w_ok{}, pool_r_ok{};
  if (shared_pool) {
    const auto has_one = l.inv(pool_full);
    const auto has_two = total_cap >= 2 ? l.inv(pool_nearly_full) : zero;
    if (p.admitted) {
      pool_w_ok = has_one;
      pool_r_ok = has_one;
    } else if (p.separate) {
      pool_w_ok = l.either(has_two, l.both(has_one, l.either(write_turn, l.inv(r_wants))));
      pool_r_ok = l.either(has_two, l.both(has_one, l.either(l.inv(write_turn), l.inv(w_wants))));
    } else {
      pool_w_ok = has_one;
      pool_r_ok = p.one_head ? has_one : l.either(has_two, l.both(has_one, l.inv(w_wants)));
    }
  } else {
    pool_w_ok = l.inv(pool_w_full);
    pool_r_ok = l.inv(pool_r_full);
  }
  pool_w_ok = l.bind("pool.write_ok", pool_w_ok);
  pool_r_ok = l.bind("pool.read_ok", pool_r_ok);

  // ---------------- 5. Request keys & exclusive monitor ----------------
  const auto w_req_flow = flow_bits ? decode_flow(w.at("address")) : zero;
  const auto w_req_key =
      target_id(p.source_bits ? w.at("source") : zero,
                p.id_bits ? std::optional{w.at("id")} : std::nullopt, 0, w.at("address"),
                owned ? std::optional{std::pair{w.at("lock"), w.at("user")}} : std::nullopt);
  const auto r_req_key =
      target_id(p.source_bits ? r.at("source") : zero,
                p.id_bits ? std::optional{r.at("id")} : std::nullopt, 1, r.at("address"),
                owned ? std::optional{std::pair{r.at("lock"), r.at("user")}} : std::nullopt);
  const auto aw_key = recover_key(
      p.source_bits ? aw_src_reg : zero, p.id_bits ? std::optional{aw_id_reg} : std::nullopt,
      flow_bits ? aw_flow_reg : zero, q_bits ? aw_key_seq_reg : zero, 0);

  std::optional<ExclusiveMonitor> monitor;
  if (network)
    monitor.emplace(l, "exclusive",
                    monitor_profile(p.exclusive_target, address_bits, p.source_bits, p.id_bits));

  // ---------------- 6. Write AW / W / B-pool / B-match ----------------
  // Fused W-side ID pool lookup for AW.
  ValueId aw_pool_offer = one, aw_phys_id = aw_key, aw_pool_chosen = zero;
  std::vector<ValueId> w_pool_free(w_pool_slots), w_pool_match(w_pool_slots);
  if (pooled && !p.read_only) {
    std::vector<ValueId> indices(w_pool_slots);
    for (unsigned s = 0; s < w_pool_slots; ++s) {
      indices[s] = l.num(w_pool_idx_bits, s);
      w_pool_free[s] = l.eq(w_pool_cnt[s], 0);
      w_pool_match[s] = l.both(l.inv(w_pool_free[s]), l.same(aw_key, w_pool_key[s]));
    }
    const auto avail = l.either(l.any(w_pool_match), l.any(w_pool_free));
    aw_pool_chosen = l.first_hit(w_pool_match, indices,
                                 l.first_hit(w_pool_free, indices, l.num(w_pool_idx_bits, 0)));
    aw_phys_id = l.fit(l.pick(w_pool_held, w_pool_idx, aw_pool_chosen), phys_id_bits);
    aw_pool_offer = l.either(w_pool_held, avail);
  }

  const auto aw_valid_active = !p.read_only ? l.both(wp, aw_pool_offer) : zero;
  const auto aw_fire =
      !p.read_only ? l.both(active(l.both(aw_valid_active, l.inv(failed))), target_awready) : zero;
  const auto aw_ready_eff = !p.read_only ? active(l.both(target_awready, aw_pool_offer)) : one;
  const auto aw_owed =
      l.either(l.inv(wp), write_timer ? l.either(aw_ready_eff, failed) : aw_ready_eff);

  const auto dropping = write_timer ? l.either(wdrop, failed) : wdrop;
  const auto wvalid_active = !p.read_only ? active(l.both(wf, l.inv(dropping))) : zero;
  const auto w_fire = !p.read_only ? l.both(wvalid_active, target_wready) : zero;
  const auto w_beat = l.bind("w.beat", l.either(w_fire, l.both(active(wf), dropping)));
  const auto w_room = l.pick(wf, l.either(p.read_only ? zero : target_wready, dropping), one);

  // Classify armed writes from the write end of the compacting order queue.
  const auto w_tail_pos_dec = decode_one_hot_factored(l, w_tail_pos, w_cap, w_tail_pending);
  const auto w_ord_valid = thermometer_below(l, w_ord_cnt, w_cap);
  std::vector<ValueId> w_ord_rows(w_cap), w_ord_keys(w_cap, zero);
  std::vector<ValueId> w_ord_is_loc(w_cap), w_ord_is_head(w_cap), w_ord_is_nat_bits(w_cap);
  std::vector<ValueId> w_eligible_local(w_cap), w_eligible_native(w_cap), w_owed_vec(w_cap);
  for (unsigned q = 0; q < w_cap; ++q) {
    const auto &ent = w_ord_at(q);
    w_ord_rows[q] = ent.row;
    if (target_id_bits)
      w_ord_keys[q] = ent.key;
    const auto is_loc = l.b.slice(ent.tag, 0, 1);
    const auto is_head = l.b.slice(ent.tag, 1, 1);
    const auto is_nat = l.inv(is_loc);
    w_ord_is_loc[q] = is_loc;
    w_ord_is_head[q] = is_head;
    w_ord_is_nat_bits[q] = is_nat;
    const auto loc_eff = timeout ? l.either(is_loc, failed) : is_loc;
    w_eligible_local[q] = l.every(std::array{w_ord_valid[q], is_head, loc_eff});
    w_eligible_native[q] = l.every(
        std::array{w_ord_valid[q], is_head, is_nat, l.inv(failed), l.inv(w_tail_pos_dec[q])});
    w_owed_vec[q] = w_eligible_native[q];
  }

  // Incoming physical B -> logical B key (with fused W-side ID pool if pooled).
  ValueId b_pool_owned = one, b_in_key = target_id_bits ? id_from_port(target_bid_raw) : zero;
  if (pooled && !p.read_only) {
    std::vector<ValueId> b_owner(w_pool_slots);
    for (unsigned s = 0; s < w_pool_slots; ++s)
      b_owner[s] = l.both(l.inv(w_pool_free[s]), l.eq(target_bid_raw, s));
    b_pool_owned = l.any(b_owner);
    b_in_key = l.first_hit(b_owner, w_pool_key, l.num(target_id_bits, 0));
  }
  const auto b_cand_key = !p.read_only ? l.pick(b_parked, b_parked_id, b_in_key)
                                       : l.num(std::max(1U, target_id_bits), 0);
  const auto b_cand_phys = !p.read_only && pooled ? l.pick(b_parked, b_parked_phys, target_bid_raw)
                                                  : l.num(std::max(1U, phys_id_bits), 0);
  const auto b_cand_resp =
      !p.read_only ? l.pick(b_parked, b_parked_resp, target_bresp) : l.num(p.bresp_bits, 0);
  std::optional<ValueId> b_port_user;
  if (has_buser)
    b_port_user = l.fit(in("axi", "buser", p.response_user_port_bits), p.response_user_bits);
  const auto b_cand_user = !p.read_only && has_buser
                               ? l.pick(b_parked, b_parked_user, *b_port_user)
                               : (has_buser ? l.num(p.response_user_bits, 0) : zero);
  const auto b_cand_trace =
      !p.read_only && has_btrace ? l.pick(b_parked, b_parked_trace, *btrace_port) : zero;

  const auto any_local_b = l.any(w_eligible_local);
  const auto b_local_pos_mask = first_mask_two_level(l, w_eligible_local);
  const auto b_local_pos_idx = one_hot_index(l, b_local_pos_mask, w_index_bits);
  const auto b_local_row_idx = select_one_hot(l, w_ord_rows, b_local_pos_mask);
  const auto b_local_key_comb =
      target_id_bits ? select_one_hot(l, w_ord_keys, b_local_pos_mask) : zero;
  const auto b_local_is_nat_comb =
      timeout ? select_one_hot(l, w_ord_is_nat_bits, b_local_pos_mask) : zero;

  // Exclusive target owner_wait (AW stage + armed writes + owner_gone; NEVER WRITE_WAIT rows).
  ValueId w_owner_wait = zero;
  if (owned) {
    w_owner_wait =
        l.both(wb, owner_order(aw_src_reg, p.id_bits ? std::optional{aw_id_reg} : std::nullopt,
                               aw_lock, w));
    for (unsigned k = 0; k < w_cap; ++k)
      w_owner_wait = l.either(
          w_owner_wait, l.both(w_table[k].w_armed,
                               owner_order(stored_source_bits ? w_table[k].source : const_w_src,
                                           p.id_bits ? std::optional{w_table[k].id} : std::nullopt,
                                           w_table[k].lock, w)));
    w_owner_wait =
        l.either(w_owner_wait,
                 l.both(owner_gone,
                        owner_order(gone_source, p.id_bits ? std::optional{gone_id} : std::nullopt,
                                    gone_lock, w)));
  }

  // Write admission, head, W load, single-beat refuse, and push.
  // When !p.admitted, exact pool conservation guarantees pool_w_ok => w_has_free_row.
  const auto w_pool_head =
      l.both(p.admitted ? l.either(head_in, w_has_free_row) : l.either(head_in, pool_w_ok),
             l.inv(w_owner_wait));
  const auto w_moving = l.both(l.both(wb, wd), aw_owed);
  const auto w_head_ok = l.both(w_pool_head, l.pick(wb, w_moving, one));
  const auto w_beat_room = l.both(l.both(w_room, l.inv(head_in)), w_pool_head);
  const auto wr_ready =
      active(l.pick(collecting, w_room, l.both(w_head_ok, l.either(head_in, w_room))));
  // After expiry nothing loads the W register, so a W beat still offered at the target
  // keeps its payload while later beats drain.
  const auto w_in_ready =
      use_w_merge ? active(l.pick(w_merge_emits, wr_ready, l.pick(wm.keep_word, w_room, one)))
                  : wr_ready;
  out("wreq", "ready", w_in_ready);
  const auto take_w = l.bind("w.accept", l.both(w.at("valid"), wr_ready));
  ValueId wm_keep_load = zero;
  if (use_w_merge) {
    const auto wm_load = l.both(w_in.at("valid"), w_in_ready);
    const auto wm_head = l.both(wm_load, w_in.at("first"));
    wm_keep_load = write_timer ? l.both(l.both(wm_load, wm.keep_word), l.inv(failed))
                               : l.both(wm_load, wm.keep_word);
    l.b.update(wm.active_pkt, l.pick(wm_load, l.inv(w_in.at("last")), wm.active_pkt));
    l.b.update(wm.mode, l.pick(wm_head, wm.plan.mode, wm.mode));
    l.b.update(wm.length, l.pick(wm_head, wm.plan.length, wm.length));
    l.b.update(wm.size, l.pick(wm_head, wm.plan.size, wm.size));
    l.b.update(wm.start, l.pick(wm_head, wm.plan.start, wm.start));
    l.b.update(wm.kind, l.pick(wm_head, wm.plan.kind, wm.kind));
    l.b.update(wm.start_word, l.pick(wm_head, wm.start_word_in, wm.start_word));
    l.b.update(wm.shift, l.pick(wm_head, wm.shift_now, wm.shift));
    l.b.update(wm.sent,
               l.pick(l.both(wm_load, w_merge_emits), one, l.pick(wm_head, zero, wm.sent)));
    l.b.update(wm.fresh_word,
               l.pick(wm_load,
                      l.pick(wm.keep_word, zero,
                             l.pick(l.either(w_merge_emits, w_in.at("first")), one, wm.fresh_word)),
                      wm.fresh_word));
    l.b.update(wm.hold_data,
               l.pick(l.both(wm_load, wm.to_hold), wm.hold_now_data,
                      l.pick(l.both(wm_load, wm.emit_hold), l.num(p.data_bits, 0), wm.hold_data)));
    l.b.update(wm.hold_be,
               l.pick(l.both(wm_load, wm.to_hold), wm.hold_now_be,
                      l.pick(l.both(wm_load, wm.emit_hold), l.num(bytes, 0), wm.hold_be)));
    l.b.update(wm.acc_error, l.pick(wm_load,
                                    l.pick(w_merge_emits, zero,
                                           l.either(l.pick(w_in.at("first"), zero, wm.acc_error),
                                                    w_in.at("error"))),
                                    wm.acc_error));
    if (p.carry_groups) {
      const unsigned gbits = bytes * p.data_user_bits_per_byte;
      l.b.update(wm.hold_groups,
                 l.pick(l.both(wm_load, wm.to_hold), wm.hold_now_groups,
                        l.pick(l.both(wm_load, wm.emit_hold), l.num(gbits, 0), wm.hold_groups)));
    }
    if (p.level_bits)
      l.b.update(wm.level, l.pick(wm_head, w_in.at("level"), wm.level));
    if (w_addr_bits)
      l.b.update(wm.orig_addr,
                 l.pick(wm_head, l.fit(w_in.at("address"), w_addr_bits), wm.orig_addr));
  }
  const auto w_head_word = active(l.both(w.at("valid"), l.inv(collecting)));
  const auto w_head = l.bind("w.head", l.both(w_head_word, w_head_ok));
  const auto w_admit =
      l.both(l.both(w_head_word, l.inv(head_in)), l.either(w_head_ok, w_beat_room));
  const auto w_load =
      l.bind("w.load", l.either(l.both(take_w, collecting), l.both(w_head_word, w_beat_room)));
  const auto w_head_beat = l.both(w_head, l.either(head_in, w_room));
  const auto main_beat = l.both(take_w, collecting);
  const auto w_one_beat = l.eq(w.at("length"), 0);
  const auto w_counted = l.eq(w_rem, 1);
  const auto in_last = l.bind(
      "w.input_last", l.pick(collecting, l.pick(head_pending, w_one_beat, w_counted), w_one_beat));
  const auto w_push = l.bind(
      "w.push", active(l.both(wb, l.both(aw_owed, l.either(wd, l.both(main_beat, in_last))))));

  // Write rejection & exclusive check at head.
  const auto w_req_miss = miss(w.at("address"));
  auto w_head_reject = p.read_only ? one
                       : windowed  ? l.either(w.at("error"), w_req_miss)
                                   : w.at("error");
  if (indexed && !const_src)
    w_head_reject = l.either(w_head_reject, unknown_source(w.at("source"), 0));
  const auto w_head_missed = l.either(w_req_miss, w.at("error"));
  ValueId w_failing = zero;
  if (network) {
    const auto w_mon_addr = merge_net_orig && w_addr_bits ? w_orig_addr : w.at("address");
    const auto w_mon_len = merge_net_orig && w_addr_bits ? w_in.at("length") : w.at("length");
    const auto w_mon_size = merge_net_orig && w_addr_bits ? w_in.at("size") : w.at("size");
    const auto region = monitor->region(localized(w_mon_addr), w_mon_len, w_mon_size);
    const auto verdict = l.both(
        w.at("lock"), l.both(l.inv(monitor->holds(monitor->key(w), region)), l.inv(w_head_reject)));
    // The first beat of a write can enter before its head, and an exclusive
    // read can change the reservation between the two. The beat and the head
    // use one verdict.
    w_failing = l.bind(
        "w.exclusive_failing",
        l.pick(head_in, l.latch("w.exclusive_held", verdict, l.both(w_head_word, w_beat_room)),
               verdict));
  }
  std::optional<ExclusiveReaders> readers;
  std::optional<ExclusiveWrites> exclusive_writes;
  if (p.exclusive_ids.shared) {
    readers.emplace(l, p);
    exclusive_writes.emplace(l, p);
    const auto matches = readers->matches(w, id_to_port(w_req_key));
    // An exclusive read can reach the outlet before an exclusive write that
    // its initiator started first. The table then names the owner of the
    // write while the target can still hold the reservation of another owner.
    // The write fails here while that read holds a row.
    auto reading = zero;
    for (unsigned k = 0; k < r_cap; ++k) {
      const auto &row = r_rows[k];
      const auto live_row =
          l.both(row.occupied, l.inv(l.both(read_release, l.eq(read_release_row, k))));
      reading = l.either(
          reading, l.both(l.both(l.both(row.is_read, live_row), row.lock),
                          same_initiator(stored_source_bits ? row.source : const_r_src,
                                         p.id_bits ? std::optional{row.id} : std::nullopt, w)));
    }
    const auto verdict =
        l.both(w.at("lock"), l.both(l.either(l.inv(matches), reading), l.inv(w_head_reject)));
    // The first beat of a write can enter before its head, and the read can
    // leave its row between the two. The beat and the head use one verdict.
    w_failing = l.pick(
        head_in, l.latch("w.exclusive_held", verdict, l.both(w_head_word, w_beat_room)), verdict);
    w_head_reject = l.either(w_head_reject, w_failing);
  }
  const auto w_seen_reject = w_head_reject;
  const auto w_reject_eff = write_timer ? l.either(w_head_reject, failed) : w_head_reject;

  // Single-beat refused bypass and write-arm older-same-key check: uses the K-invariant per-key
  // presence bitmap when enabled, else shares one key comparator per write order-queue slot.
  std::vector<ValueId> w_cmp_hit;
  ValueId any_w_older_refuse = zero;
  if (use_w_key_bitmap) {
    any_w_older_refuse = target_id_bits ? select_by_index(l, w_key_has, w_req_key) : w_key_has[0];
  } else {
    const auto w_cmp_key = l.pick(wb, aw_key, w_req_key);
    w_cmp_hit.resize(w_cap, zero);
    for (unsigned q = 0; q < w_cap; ++q)
      w_cmp_hit[q] =
          l.both(w_ord_valid[q], target_id_bits ? l.same(w_ord_keys[q], w_cmp_key) : one);
    any_w_older_refuse = l.any(w_cmp_hit);
  }
  const auto refusable = timeout ? l.both(w_head_reject, l.inv(failed)) : w_head_reject;
  const auto w_refused = l.bind(
      "w.refused",
      active(l.every(std::array{take_w, l.inv(wb), in_last, refusable, l.inv(any_w_older_refuse),
                                l.inv(bhold_valid), l.inv(b_loc_valid), l.inv(b_parked)})));

  // B handshake & B hold arbitration.
  const auto b_unoffered = p.merger_hints ? l.both(bhold_valid, l.inv(hint_w_picked)) : zero;
  const auto bready_active =
      !p.read_only ? active(l.both(l.inv(b_parked), l.inv(b_unoffered))) : zero;
  const auto bready_pin =
      !p.read_only ? (timeout ? l.either(bready_active, active(failed)) : bready_active) : zero;
  out("axi", "bready", bready_pin);
  const auto b_arriving = !p.read_only ? l.both(l.both(bready_active, target_bvalid),
                                                l.both(b_pool_owned, l.inv(failed)))
                                       : zero;
  const auto b_has_cand = !p.read_only ? l.either(b_parked, b_arriving) : zero;

  // ---------------- 7. Read AR, R-pool, R-match, H[0..1], local_active ----------------
  // Fused R-side ID pool lookup for AR.
  ValueId ar_pool_offer = one, ar_phys_id = ar_id, ar_pool_chosen = zero;
  std::vector<ValueId> r_pool_free(r_pool_slots), r_pool_match(r_pool_slots);
  if (pooled && !p.write_only) {
    std::vector<ValueId> indices(r_pool_slots);
    for (unsigned s = 0; s < r_pool_slots; ++s) {
      indices[s] = l.num(r_pool_idx_bits, s);
      r_pool_free[s] = l.eq(r_pool_cnt[s], 0);
      r_pool_match[s] = l.both(l.inv(r_pool_free[s]), l.same(ar_id, r_pool_key[s]));
    }
    const auto avail = l.either(l.any(r_pool_match), l.any(r_pool_free));
    ar_pool_chosen = l.first_hit(r_pool_match, indices,
                                 l.first_hit(r_pool_free, indices, l.num(r_pool_idx_bits, 0)));
    ar_phys_id = l.fit(l.pick(r_pool_held, r_pool_idx, ar_pool_chosen), phys_id_bits);
    ar_pool_offer = l.either(r_pool_held, avail);
  }

  const auto ar_can_offer = !p.write_only ? l.both(l.inv(ar_blocked), ar_pool_offer) : zero;
  const auto ar_valid_active = !p.write_only ? l.both(ar_pending, ar_can_offer) : zero;
  const auto ar_fire =
      !p.write_only ? l.both(active(l.both(ar_valid_active, l.inv(failed))), target_arready) : zero;
  const auto ar_room = !p.write_only
                           ? l.pick(ar_pending,
                                    timeout ? l.either(failed, l.both(ar_can_offer, target_arready))
                                            : l.both(ar_can_offer, target_arready),
                                    one)
                           : one;

  // Exclusive target owner_wait for reads.
  ValueId r_owner_wait = zero;
  if (owned) {
    for (unsigned k = 0; k < r_cap; ++k) {
      const auto &row = r_rows[k];
      const auto occ = l.both(row.is_read, row.occupied);
      r_owner_wait = l.either(
          r_owner_wait,
          l.both(occ, owner_order(stored_source_bits ? row.source : const_r_src,
                                  p.id_bits ? std::optional{row.id} : std::nullopt, row.lock, r)));
    }
  }

  if (readers) {
    // The target may test its monitor after AW, so the mark covers the write
    // from the cycle after its head until its answer leaves the order queue.
    auto busy = l.both(l.either(w_admit, head_in), w.at("lock"));
    busy = l.either(busy, exclusive_writes->blocks(id_to_port(r_req_key)));
    for (unsigned k = 0; k < r_cap; ++k) {
      const auto &row = r_rows[k];
      busy = l.either(busy, l.both(l.both(row.is_read, row.occupied), row.lock));
    }
    r_owner_wait = l.either(r_owner_wait, l.both(r.at("lock"), busy));
  }
  const auto r_pool_admit_ok = p.admitted ? r_has_free_row : pool_r_ok;
  const auto rr_ready =
      l.bind("r.ready", active(l.both(l.both(r_pool_admit_ok, ar_room), l.inv(r_owner_wait))));
  out("rreq", "ready", rr_ready);
  const auto take_r = l.bind("r.accept", l.both(r.at("valid"), rr_ready));

  // Read rejection at head.
  const auto r_req_miss = miss(r.at("address"));
  auto r_reject = p.write_only ? one
                  : windowed   ? l.either(r.at("error"), r_req_miss)
                               : r.at("error");
  if (indexed && !const_src)
    r_reject = l.either(r_reject, unknown_source(r.at("source"), 1));
  const auto r_missed = l.either(r_req_miss, r.at("error"));
  const auto r_reject_eff = timeout ? l.either(r_reject, failed) : r_reject;
  const auto take_r_native = l.both(take_r, l.inv(r_reject_eff));
  if (readers)
    readers->start(r, id_to_port(r_req_key), take_r_native);

  // Incoming physical R -> logical RID (with fused R-side ID pool if pooled).
  ValueId r_pool_owned = one, r_in_key = target_id_bits ? id_from_port(target_rid_raw) : zero;
  if (pooled && !p.write_only) {
    std::vector<ValueId> r_owner(r_pool_slots);
    for (unsigned s = 0; s < r_pool_slots; ++s)
      r_owner[s] = l.both(l.inv(r_pool_free[s]), l.eq(target_rid_raw, s));
    r_pool_owned = l.any(r_owner);
    r_in_key = l.first_hit(r_owner, r_pool_key, l.num(target_id_bits, 0));
  }
  const auto valid_owned_r = !p.write_only ? l.both(target_rvalid, r_pool_owned) : zero;
  const auto h0_key = !p.write_only ? slot_key(h[0]) : zero;
  const auto h1_key = !p.write_only ? slot_key(h[1]) : zero;

  // Classify read order-queue positions `0..r_live_count-1` and match native B on the opposite
  // end of `r_ord` (sharing one key comparator per entry in `shared_pool`).
  const auto ar_pos_dec = !p.write_only ? decode_one_hot_factored(l, ar_ord_pos, r_cap, ar_pending)
                                        : std::vector<ValueId>(r_cap, zero);
  const auto r_slot_live = thermometer_below(l, r_live_count, r_cap);
  std::vector<ValueId> r_ord_rows(r_cap), r_ord_keys(r_cap, zero);
  std::vector<ValueId> r_ord_is_nat(r_cap), r_ord_is_lwait(r_cap), r_ord_is_lact(r_cap);
  std::vector<ValueId> r_nat_unrecv(r_cap), r_st_loc(r_cap);
  std::vector<ValueId> r_resp_key_hit(r_cap, one), b_match_pos_vec(w_cap);
  for (unsigned pos = 0; pos < r_cap; ++pos) {
    const auto &ent = r_ord[pos];
    r_ord_rows[pos] = ent.row;
    if (r_ord_has_key)
      r_ord_keys[pos] = ent.key;
    const auto is_nat = l.eq(ent.tag, kOrdNat);
    const auto is_lwait = l.eq(ent.tag, kOrdLocWait);
    const auto is_lact = l.eq(ent.tag, kOrdLocAct);
    r_ord_is_nat[pos] = is_nat;
    r_ord_is_lwait[pos] = is_lwait;
    r_ord_is_lact[pos] = is_lact;
    r_nat_unrecv[pos] =
        l.every(std::array{r_slot_live[pos], is_nat, l.inv(ar_pos_dec[pos]), l.inv(failed)});
    r_st_loc[pos] = l.both(r_slot_live[pos], l.either(is_lwait, is_lact));
    ValueId key_hit = one;
    if (shared_pool) {
      const auto resp_key_p = l.pick(r_slot_live[pos], r_in_key, b_cand_key);
      key_hit = target_id_bits ? l.same(ent.key, resp_key_p) : one;
      const unsigned q = total_cap - 1U - pos;
      b_match_pos_vec[q] = l.both(w_eligible_native[q], key_hit);
    } else {
      key_hit = !p.write_only && target_id_bits ? l.same(ent.key, r_in_key) : one;
    }
    r_resp_key_hit[pos] = key_hit;
  }
  if (!shared_pool) {
    for (unsigned q = 0; q < w_cap; ++q)
      b_match_pos_vec[q] =
          l.both(w_eligible_native[q], target_id_bits ? l.same(w_ord_keys[q], b_cand_key) : one);
  }
  const auto any_b_match = l.bind("w.id_match", l.any(b_match_pos_vec));

  // RREADY (registered occupancy & owed only — zero comb dependency on RVALID/RID/rrsp_ready!).
  const auto have_word = !p.write_only ? l.inv(l.eq(buf_used, 0)) : zero;
  const auto buf_full = !p.write_only ? l.eq(buf_used, 2) : one;
  const auto r_owed_nz = !p.write_only ? l.inv(l.eq(r_owed, 0)) : zero;
  const auto r_unoffered = p.merger_hints ? l.both(have_word, l.inv(hint_r_picked)) : zero;
  const auto rready_active =
      !p.write_only ? active(l.every(std::array{l.inv(buf_full), r_owed_nz, l.inv(local_load_req),
                                                l.inv(r_unoffered), l.inv(failed)}))
                    : zero;
  const auto rready_pin =
      !p.write_only ? (timeout ? l.either(rready_active, active(failed)) : rready_active) : zero;
  out("axi", "rready", rready_pin);

  // Global-arrival-order local/timeout read selection: at most 3 live reads are outside `r_unrecv`
  // (at most 2 tails in H[0..1] plus 1 row in local_active), so the globally oldest unreceived
  // read is always within positions `0..min(3, r_cap-1)` of `r_ord`.
  const unsigned lo_lim = std::min(4U, r_cap);
  std::vector<ValueId> r_unrecv_4(lo_lim), oldest_loc_hits_4(lo_lim), r_nat_hits_4(lo_lim);
  std::vector<ValueId> ord_keys_4(lo_lim, zero);
  for (unsigned pos = 0; pos < lo_lim; ++pos) {
    r_unrecv_4[pos] = l.both(r_slot_live[pos], l.either(r_ord_is_nat[pos], r_ord_is_lwait[pos]));
    ord_keys_4[pos] = r_ord_keys[pos];
  }
  const auto local_pick_pos_4 = first_mask_two_level(l, r_unrecv_4);
  const auto oldest_unrecv_rank = one_hot_index(l, local_pick_pos_4, local_ah_w);
  for (unsigned pos = 0; pos < lo_lim; ++pos) {
    const auto loc_wait_p = timeout
                                ? l.either(r_ord_is_lwait[pos], l.both(r_ord_is_nat[pos], failed))
                                : r_ord_is_lwait[pos];
    oldest_loc_hits_4[pos] = l.both(local_pick_pos_4[pos], loc_wait_p);
    if (timeout)
      r_nat_hits_4[pos] = l.both(local_pick_pos_4[pos], r_ord_is_nat[pos]);
  }
  const auto oldest_is_local = l.any(oldest_loc_hits_4);
  const auto r_desc_is_nat = timeout ? l.any(r_nat_hits_4) : zero;
  ValueId h_blocks_local = zero;
  if (!p.write_only) {
    if (!ilv || !target_id_bits) {
      h_blocks_local = l.either(buf_tail_p0, buf_tail_p1);
    } else {
      const auto oldest_loc_key = select_one_hot(l, ord_keys_4, local_pick_pos_4);
      h_blocks_local = l.either(l.both(buf_tail_p0, l.same(h0_key, oldest_loc_key)),
                                l.both(buf_tail_p1, l.same(h1_key, oldest_loc_key)));
    }
  }
  const auto any_local_r = l.both(oldest_is_local, l.inv(h_blocks_local));

  // Native R selection on the compacting order queue: `first_mask_two_level` directly selects the
  // globally oldest eligible entry with a balanced tree of one-bit selections.
  std::vector<ValueId> native_pick_pos(r_cap, zero);
  ValueId any_native_pick = zero, any_native_key_hit = zero;
  std::vector<ValueId> locked_pos_dec(r_cap, zero);
  if (!p.write_only) {
    std::vector<ValueId> nat_match(r_cap);
    for (unsigned pos = 0; pos < r_cap; ++pos)
      nat_match[pos] = l.both(r_nat_unrecv[pos], r_resp_key_hit[pos]);
    const auto match_mask = first_mask_two_level(l, nat_match);
    const auto any_m = l.any(nat_match);
    if (!ilv) {
      locked_pos_dec = decode_one_hot_factored(l, r_lock_pos, r_cap, r_lock_active);
      if (target_id_bits) {
        const auto fb_mask = first_mask_two_level(l, r_nat_unrecv);
        const auto any_fb = l.any(r_nat_unrecv);
        const auto locked_key_hit = select_one_hot(l, r_resp_key_hit, locked_pos_dec);
        any_native_key_hit = l.pick(r_lock_active, locked_key_hit, any_m);
        any_native_pick = l.either(r_lock_active, any_fb);
        for (unsigned pos = 0; pos < r_cap; ++pos)
          native_pick_pos[pos] = l.pick(r_lock_active, locked_pos_dec[pos],
                                        l.pick(any_m, match_mask[pos], fb_mask[pos]));
      } else {
        any_native_pick = l.either(r_lock_active, any_m);
        any_native_key_hit = any_native_pick;
        for (unsigned pos = 0; pos < r_cap; ++pos)
          native_pick_pos[pos] = l.pick(r_lock_active, locked_pos_dec[pos], match_mask[pos]);
      }
    } else if (pooled) {
      any_native_key_hit = any_m;
      any_native_pick = any_m;
      native_pick_pos = match_mask;
    } else if (target_id_bits) {
      const auto fb_mask = first_mask_two_level(l, r_nat_unrecv);
      const auto any_fb = l.any(r_nat_unrecv);
      any_native_key_hit = any_m;
      any_native_pick = any_fb;
      for (unsigned pos = 0; pos < r_cap; ++pos)
        native_pick_pos[pos] = l.pick(any_m, match_mask[pos], fb_mask[pos]);
    } else {
      any_native_key_hit = any_m;
      any_native_pick = any_m;
      native_pick_pos = match_mask;
    }
  }
  const auto receive =
      !p.write_only ? l.both(l.both(rready_active, valid_owned_r), any_native_pick) : zero;

  // Shared readout: gating `!rready_active` by `any_local_r` keeps local-read selection dead
  // whenever no local read can occur. `r_tree_idx` and `r_desc_key` resolve directly from `r_ord`
  // so `select_by_index(row_pay, r_tree_idx)` and `key_{left,cursor}` run in parallel.
  const auto r_tree_for_local =
      p.write_only ? one : l.either(local_load_req, l.both(any_local_r, l.inv(rready_active)));
  std::vector<ValueId> r_tree_pos_mask(r_cap, zero);
  for (unsigned pos = 0; pos < r_cap; ++pos) {
    if (pos < lo_lim)
      r_tree_pos_mask[pos] = l.pick(r_tree_for_local, local_pick_pos_4[pos], native_pick_pos[pos]);
    else
      r_tree_pos_mask[pos] = l.both(l.inv(r_tree_for_local), native_pick_pos[pos]);
  }
  const auto r_tree_idx = select_one_hot(l, r_ord_rows, r_tree_pos_mask);
  const auto r_tree_pos = one_hot_index(l, r_tree_pos_mask, r_index_bits);
  const auto r_desc_key = r_ord_has_key ? select_one_hot(l, r_ord_keys, r_tree_pos_mask) : zero;

  // Pack all read-side row fields into a single bus per row and read once via `select_by_index`.
  struct PackSlot {
    unsigned offset = 0;
    unsigned width = 0;
  };
  std::vector<ValueId> row_pay(r_cap);
  PackSlot sl_size{}, sl_left{}, sl_single{}, sl_first{}, sl_merge{}, sl_dataless{}, sl_is_miss{},
      sl_id{}, sl_source{}, sl_tag{}, sl_shape{}, sl_cursor{}, sl_lock{}, sl_user_head{};
  for (unsigned k = 0; k < r_cap; ++k) {
    const auto &row = r_rows[k];
    unsigned off = 0;
    ValueId acc = row.size;
    auto push = [&](ValueId v, PackSlot &sl) {
      const unsigned w = l.width(v);
      if (k == 0)
        sl = PackSlot{off, w};
      acc = off == 0 ? v : l.b.concat(v, acc);
      off += w;
    };
    push(row.size, sl_size);
    push(row.left, sl_left);
    if (!p.write_only && !p.fused_merge)
      push(l.eq(row.left, 0), sl_single);
    if (!use_keyed_progress)
      push(row.first, sl_first);
    if (p.fused_merge)
      push(row.merge, sl_merge);
    if (has_read_cmo)
      push(row.dataless, sl_dataless);
    if (store_is_miss)
      push(row.is_miss, sl_is_miss);
    if (p.id_bits && !id_in_key)
      push(row.id, sl_id);
    if (stored_source_bits)
      push(row.source, sl_source);
    if (p.tag_bits)
      push(row.tag, sl_tag);
    if (has_shape)
      push(row.shape, sl_shape);
    if (cursor_bits)
      push(row.cursor, sl_cursor);
    if (passthrough || network)
      push(row.lock, sl_lock);
    if (has_ruser && !p.write_only)
      push(row.user_head, sl_user_head);
    row_pay[k] = acc;
  }
  const auto r_desc_pay = select_by_index(l, row_pay, r_tree_idx);

  auto unpack_field = [&](const PackSlot &sl, ValueId fallback) -> ValueId {
    return sl.width ? l.b.slice(r_desc_pay, sl.offset, sl.width) : fallback;
  };
  const auto r_desc_size = unpack_field(sl_size, zero);
  const auto r_desc_left = unpack_field(sl_left, zero);
  const auto r_desc_first = use_keyed_progress ? one : unpack_field(sl_first, one);
  const auto r_desc_merge = p.fused_merge ? unpack_field(sl_merge, zero) : zero;
  const auto r_desc_dataless = has_read_cmo ? unpack_field(sl_dataless, zero) : zero;
  const auto r_desc_is_miss =
      store_is_miss ? unpack_field(sl_is_miss, zero) : (windowed ? one : zero);
  const auto r_desc_id = p.id_bits ? (id_in_key ? l.b.slice(r_desc_key, key_idx_w, p.id_bits)
                                                : unpack_field(sl_id, zero))
                                   : zero;
  const auto r_desc_source =
      stored_source_bits ? unpack_field(sl_source, const_r_src) : const_r_src;
  const auto r_desc_tag = p.tag_bits ? unpack_field(sl_tag, zero) : zero;
  const auto r_desc_flow = flow_bits ? l.b.slice(r_desc_key, key_seq_w, flow_bits) : zero;
  const auto r_desc_key_seq = q_bits ? l.b.slice(r_desc_key, 0, q_bits) : zero;
  ValueId r_desc_burst = l.num(2, 1), r_desc_wrap_len = l.num(4, 0), r_desc_shape = l.num(3, 1);
  if (row_burst_only) {
    r_desc_burst = unpack_field(sl_shape, l.num(2, 1));
    r_desc_wrap_len = l.fit(r_desc_left, 4);
    r_desc_shape = encode_burst_shape(l, r_desc_burst, r_desc_left);
  } else if (has_shape) {
    r_desc_shape = unpack_field(sl_shape, l.num(3, 1));
    r_desc_burst = shape_to_burst(l, r_desc_shape);
    r_desc_wrap_len = shape_to_wrap_len(l, r_desc_shape);
  }
  const auto r_desc_cursor = cursor_bits ? unpack_field(sl_cursor, zero) : zero;
  const auto r_desc_lock = passthrough || network ? unpack_field(sl_lock, zero) : zero;
  const auto r_desc_user_head =
      has_ruser && !p.write_only ? unpack_field(sl_user_head, zero) : zero;

  // Active native progress: under keyed progress, mutable left/cursor live per key while rows hold
  // static initial values; without keyed progress, mutable progress lives in the row itself.
  // Use `r_in_key` on exact native hits so the 2^P progress table runs in parallel with row
  // readout; fall back to `r_desc_key` only on illegal-RID fallback or timeout takeover.
  const auto prog_key =
      use_keyed_progress && ilv && target_id_bits
          ? (timeout ? l.pick(r_tree_for_local, r_desc_key,
                              pooled ? r_in_key : l.pick(any_native_key_hit, r_in_key, r_desc_key))
                     : (pooled ? r_in_key : l.pick(any_native_key_hit, r_in_key, r_desc_key)))
          : zero;
  ValueId cur_in_prog = zero, cur_left = r_desc_left, cur_cursor = r_desc_cursor,
          cur_first = r_desc_first, k_left_zero = zero;
  if (use_keyed_progress) {
    cur_in_prog =
        ilv && target_id_bits ? select_by_index(l, key_in_prog, prog_key) : key_in_prog[0];
    const auto k_left =
        ilv && target_id_bits ? select_by_index(l, key_left, prog_key) : key_left[0];
    k_left_zero = l.eq(k_left, 0);
    cur_left = l.pick(cur_in_prog, k_left, r_desc_left);
    if (cursor_bits) {
      const auto k_cur =
          ilv && target_id_bits ? select_by_index(l, key_cursor, prog_key) : key_cursor[0];
      cur_cursor = l.pick(cur_in_prog, k_cur, r_desc_cursor);
    }
    cur_first = l.inv(cur_in_prog);
  }
  ValueId exp_native_tail = l.eq(cur_left, 0);
  if (!p.write_only && !p.fused_merge) {
    const auto r_desc_single = unpack_field(sl_single, zero);
    exp_native_tail =
        use_keyed_progress ? l.pick(cur_in_prog, k_left_zero, r_desc_single) : r_desc_single;
  }

  // Expected native tail, RRESP/RLAST/RID check, and next progress broadcast.
  ValueId r_next_left = l.dec(cur_left);
  ValueId r_next_cursor = cursor_bits ? advance_cursor_burst(l, cur_cursor, r_desc_size,
                                                             r_desc_burst, r_desc_wrap_len, sizes)
                                      : zero;
  if (p.fused_merge && !p.write_only) {
    const auto off_t = l.b.slice(cur_cursor, 0, t_word);
    const auto is_wrap = l.eq(r_desc_burst, 2);
    const auto wlen = r_desc_wrap_len;
    const auto below_ext = l.per_size(
        r_desc_size, t_word, [&](unsigned n) { return l.num(t_word + 4, (1ULL << n) - 1); });
    const auto wmask_ext = l.either(l.shl(l.fit(wlen, t_word + 4), r_desc_size, t_word), below_ext);
    const auto small_wrap = l.both(is_wrap, l.below(wmask_ext, l.num(t_word + 4, bytes)));
    const auto cap_beats = l.per_size(r_desc_size, t_word, [&](unsigned n) {
      const unsigned per_word = 1U << (t_word - n);
      const auto beat_off =
          (n == t_word) ? l.num(t_word + 1, 0) : l.fit(l.b.slice(off_t, n, t_word - n), t_word + 1);
      return l.minus(l.num(t_word + 1, per_word), beat_off);
    });
    const unsigned cw = std::max(p.packet_len_bits, t_word + 1);
    const auto fits_this_word = l.below(l.fit(cur_left, cw), l.fit(cap_beats, cw));
    const auto merge_tail = l.either(small_wrap, fits_this_word);
    const auto merge_next_left =
        l.fit(l.minus(l.fit(cur_left, cw), l.fit(cap_beats, cw)), p.packet_len_bits);
    ValueId merge_next_cursor = l.num(cursor_bits, 0);
    if (cursor_bits > t_word) {
      const auto word_base =
          l.b.concat(l.b.slice(cur_cursor, t_word, cursor_bits - t_word), l.num(t_word, 0));
      const auto word_step = l.plus(word_base, l.num(cursor_bits, bytes));
      const auto wmask_c = l.fit(wmask_ext, cursor_bits);
      const auto wrapped_word =
          l.either(l.both(word_base, l.b.unary(Op::BitNot, wmask_c, cursor_bits)),
                   l.both(word_step, wmask_c));
      merge_next_cursor = l.pick(is_wrap, wrapped_word, word_step);
    }
    exp_native_tail = l.pick(r_desc_merge, merge_tail, exp_native_tail);
    r_next_left = l.pick(r_desc_merge, merge_next_left, r_next_left);
    r_next_cursor = l.pick(r_desc_merge, merge_next_cursor, r_next_cursor);
  }
  const auto receive_tail = l.both(receive, exp_native_tail);
  const auto rlast_bad = l.inv(l.same(target_rlast, exp_native_tail));
  const auto rid_bad = target_id_bits ? l.inv(any_native_key_hit) : zero;
  const auto rfault = l.either(rid_bad, rlast_bad);
  const auto r_code_in =
      map_resp_result(l, target_rresp, rfault,
                      passthrough ? std::optional{r_desc_lock} : std::nullopt, p.result_bits);
  const auto r_data_in =
      has_read_cmo ? l.pick(r_desc_dataless, l.num(p.data_bits, 0), target_rdata) : target_rdata;
  const auto r_groups_in =
      !p.write_only ? read_groups(one, has_read_cmo ? std::optional{r_desc_dataless} : std::nullopt)
                    : std::nullopt;
  const auto r_excl_in = passthrough ? exclusive_success(l, target_rresp, rfault, r_desc_lock)
                         : network   ? l.both(r_desc_lock, l.eq(r_code_in, 0))
                                     : zero;
  if (readers) {
    const auto excl_ok = l.state("r.exclusive_ok", 1);
    const auto take_excl = l.both(receive, r_desc_lock);
    const auto next_ok = l.pick(cur_first, r_excl_in, l.both(excl_ok, r_excl_in));
    const auto clear_ok = timeout ? l.either(l.both(receive_tail, r_desc_lock), failed)
                                  : l.both(receive_tail, r_desc_lock);
    l.b.update(excl_ok, l.pick(clear_ok, zero, l.pick(take_excl, next_ok, excl_ok)));
    readers->commit(id_to_port(r_desc_key), l.both(l.both(receive_tail, r_desc_lock), next_ok));
  }
  ValueId r_user_in = zero;
  if (has_ruser && !p.write_only) {
    const auto port_u =
        l.fit(p.data_ports.user ? l.b.slice(ruser_in(), 0, p.response_user_port_bits)
                                : in("axi", "ruser", p.response_user_port_bits),
              p.response_user_bits);
    r_user_in = l.pick(cur_first, port_u, r_desc_user_head);
  }

  // ---------------- 8. Output Arbitration (H, local_active, bhold) + ResponseSegment
  // ----------------
  auto pick_h = [&](auto getter) -> ValueId { return l.pick(buf_deq, getter(h[1]), getter(h[0])); };
  const auto h_head_data =
      !p.write_only ? pick_h([](const RSlot &s) { return s.data; }) : l.num(p.data_bits, 0);
  const auto h_head_code =
      !p.write_only ? pick_h([](const RSlot &s) { return s.code; }) : l.num(p.result_bits, 0);
  const auto h_head_row =
      !p.write_only ? pick_h([](const RSlot &s) { return s.row; }) : l.num(r_index_bits, 0);
  const auto h_head_ahead =
      !p.write_only ? pick_h([](const RSlot &s) { return s.ahead; }) : l.num(r_ah_w, 0);
  const auto h_head_size =
      !p.write_only ? pick_h([](const RSlot &s) { return s.size; }) : l.num(3, 0);
  const auto h_head_tail = !p.write_only ? pick_h([](const RSlot &s) { return s.tail; }) : zero;
  const auto h_head_first = !p.write_only ? pick_h([](const RSlot &s) { return s.first; }) : zero;
  const auto h_head_id = !p.write_only && p.id_bits ? pick_h([](const RSlot &s) { return s.id; })
                                                    : (p.id_bits ? l.num(p.id_bits, 0) : zero);
  const auto h_head_source =
      !p.write_only && stored_source_bits
          ? pick_h([](const RSlot &s) { return s.source; })
          : (stored_source_bits ? l.num(stored_source_bits, 0) : const_r_src);
  const auto h_head_tag = !p.write_only && p.tag_bits ? pick_h([](const RSlot &s) { return s.tag; })
                                                      : (p.tag_bits ? l.num(p.tag_bits, 0) : zero);
  const auto h_head_flow = !p.write_only && flow_bits
                               ? pick_h([](const RSlot &s) { return s.flow; })
                               : (flow_bits ? l.num(flow_bits, 0) : zero);
  const auto h_head_shape = !p.write_only && (p.fused_merge || p.response_run_bits > 0)
                                ? pick_h([](const RSlot &s) { return s.shape; })
                                : l.num(3, 1);
  const auto h_head_cursor = !p.write_only && cursor_bits
                                 ? pick_h([](const RSlot &s) { return s.cursor; })
                                 : (cursor_bits ? l.num(cursor_bits, 0) : zero);
  const auto h_head_excl = !p.write_only && (passthrough || network)
                               ? pick_h([](const RSlot &s) { return s.excl; })
                               : zero;
  const auto h_head_user = !p.write_only && has_ruser
                               ? pick_h([](const RSlot &s) { return s.user; })
                               : (has_ruser ? l.num(p.response_user_bits, 0) : zero);
  const auto h_head_groups =
      !p.write_only && p.carry_groups
          ? pick_h([](const RSlot &s) { return s.data_user; })
          : (p.carry_groups ? l.num(p.data_bits / 8 * p.data_user_bits_per_byte, 0) : zero);
  const auto h_head_merge =
      !p.write_only && p.fused_merge ? pick_h([](const RSlot &s) { return s.merge; }) : zero;
  const auto h_head_in_start_word = !p.write_only && p.fused_merge
                                        ? pick_h([](const RSlot &s) { return s.in_start_word; })
                                        : zero;
  const auto h_head_start_low = !p.write_only && p.fused_merge
                                    ? pick_h([](const RSlot &s) { return s.start_low; })
                                    : l.num(t_word, 0);
  const auto h_head_sub_left = !p.write_only && p.fused_merge
                                   ? pick_h([](const RSlot &s) { return s.sub_left; })
                                   : l.num(p.packet_len_bits, 0);
  const auto h_head_key =
      !p.write_only ? l.pick(buf_deq, h1_key, h0_key) : l.num(std::max(1U, target_id_bits), 0);
  const auto h_spare_row =
      !p.write_only ? l.pick(buf_deq, h[0].row, h[1].row) : l.num(r_index_bits, 0);

  // Fused sub-beat serialization inside H[deq] (passthrough/same-width always leaves word in 1
  // beat).
  ValueId h_beat_last = h_head_tail, h_leaves_word = one, next_h_cursor = h_head_cursor;
  if (p.fused_merge && !p.write_only) {
    const auto h_off = l.b.slice(h_head_cursor, 0, t_word);
    const auto h_below =
        l.per_size(h_head_size, t_word, [&](unsigned n) { return l.num(t_word, (1ULL << n) - 1); });
    const auto h_top = l.either(h_off, h_below);
    const auto h_at_end = l.eq(h_top, bytes - 1);
    const auto h_is_wrap = l.inv(l.below(h_head_shape, l.num(3, 2)));
    const auto h_wlen = shape_to_wrap_len(l, h_head_shape);
    const auto h_below_ext = l.per_size(
        h_head_size, t_word, [&](unsigned n) { return l.num(t_word + 4, (1ULL << n) - 1); });
    const auto h_wmask_ext =
        l.either(l.shl(l.fit(h_wlen, t_word + 4), h_head_size, t_word), h_below_ext);
    const auto h_small_wrap = l.both(h_is_wrap, l.below(h_wmask_ext, l.num(t_word + 4, bytes)));
    h_beat_last = l.pick(h_head_merge, l.eq(h_head_sub_left, 0), h_head_tail);
    h_leaves_word =
        l.pick(h_head_merge, l.either(h_beat_last, l.both(h_at_end, l.inv(h_small_wrap))), one);
    const auto h_stepped = l.plus(h_top, l.num(t_word, 1));
    const auto h_wmask_t = l.b.slice(h_wmask_ext, 0, t_word);
    const auto h_turned =
        l.either(l.both(h_head_start_low, l.b.unary(Op::BitNot, h_wmask_t, t_word)),
                 l.both(h_stepped, h_wmask_t));
    const auto h_next_off = l.pick(h_small_wrap, h_turned, h_stepped);
    next_h_cursor =
        cursor_bits > t_word
            ? l.b.concat(l.b.slice(h_head_cursor, t_word, cursor_bits - t_word), h_next_off)
            : h_next_off;
  }

  // Local read active packet signals.
  const auto local_last = l.either(local_miss_desc, l.eq(local_left, 0));
  const auto local_mid = l.both(local_valid, l.inv(local_first));
  const auto local_silent_drop =
      report_only ? active(l.both(l.both(local_valid, silent), l.inv(out_stalled))) : zero;
  const auto local_avail = l.both(local_valid, l.inv(local_silent_drop));

  // Direct empty-slot zero-latency pass-through: when response_direct is active and H is empty,
  // an incoming non-merged native R beat is offered directly to rrsp on the same cycle (1-cycle
  // target-to-source tail latency; if backpressured or preempted, it latches into H[enq] == H[deq]
  // with bit-identical stall-locked outputs on the following cycle).
  const bool can_direct_bypass = direct && !p.write_only;
  const auto direct_bypass_avail =
      can_direct_bypass ? l.every(std::array{l.inv(have_word), receive,
                                             p.fused_merge ? l.inv(r_desc_merge) : one})
                        : zero;
  const auto h_has_beat = can_direct_bypass ? l.either(have_word, direct_bypass_avail) : have_word;
  const auto h_eff_tail =
      can_direct_bypass ? l.pick(direct_bypass_avail, exp_native_tail, h_beat_last) : h_beat_last;
  const auto h_eff_leaves_word =
      can_direct_bypass ? l.pick(direct_bypass_avail, one, h_leaves_word) : h_leaves_word;
  const auto h_eff_row =
      can_direct_bypass ? l.pick(direct_bypass_avail, r_tree_idx, h_head_row) : h_head_row;

  // ResponseSegment successor & cut lookahead for H[deq] (joined segmented mode).
  const auto inside_blk = has_blocks ? l.inv(l.eq(block_count, p.interleave_beats - 1)) : zero;
  ValueId h_offered = h_has_beat, h_cut = zero, h_succ = zero;
  if (ilv && !direct && !p.write_only) {
    const auto b_preempts = share_resp ? l.both(bhold_valid, l.inv(inside_blk)) : zero;
    const auto loc_preempts = l.both(l.both(local_avail, local_turn), l.inv(inside_blk));
    const auto other_dir_succ = l.either(b_preempts, loc_preempts);
    const auto has_spare = buf_full;
    const auto spare_diff = l.inv(l.same(h_spare_row, h_head_row));
    // Narrow incoming R lookahead when spare slot is empty: compare incoming key against
    // H[deq].key.
    const auto incoming_r = l.both(rready_active, valid_owned_r);
    const auto incoming_diff = l.either(
        l.inv(any_native_key_hit), target_id_bits ? l.inv(l.same(r_in_key, h_head_key)) : zero);
    const auto r_succ = l.either(has_spare, incoming_r);
    const auto r_diff = l.pick(has_spare, spare_diff, incoming_diff);
    const auto mid_word = l.inv(h_leaves_word);
    h_succ = l.either(mid_word, l.either(other_dir_succ, r_succ));
    const auto h_diff = l.pick(mid_word, zero, l.pick(other_dir_succ, one, r_diff));
    h_offered = seg_window->offered(have_word, h_beat_last, h_succ, inside_blk);
    h_cut = seg_window->cut(h_beat_last, h_succ, h_diff, inside_blk);
  }

  // Output owner selection: 0 = H (native R), 1 = local_active, 2 = bhold (when share_resp).
  ValueId dyn_owner = zero, dyn_valid = zero, dyn_cut = zero, choose_h_tail = zero;
  if (share_resp) {
    const auto b_can =
        l.both(bhold_valid, l.both(l.inv(local_mid), l.both(l.inv(seg_mid), l.inv(burst_held))));
    // Without interleave_beats > 1, b_can implies b_preempts=1 -> h_succ=1 -> h_offered=h_has_beat.
    const auto r_any_ready = l.either(has_blocks ? h_offered : h_has_beat, local_avail);
    const auto choose_b = l.both(b_can, l.either(out_b_turn, l.inv(r_any_ready)));
    const auto choose_loc = l.both(
        l.inv(choose_b),
        l.both(local_avail,
               l.either(local_mid,
                        l.both(l.inv(seg_mid), l.both(l.inv(burst_held),
                                                      l.either(local_turn, l.inv(h_has_beat)))))));
    const auto choose_h = l.both(l.inv(choose_b), l.both(l.inv(choose_loc), h_offered));
    choose_h_tail = l.every(std::array{l.inv(choose_b), l.inv(choose_loc), h_has_beat, h_eff_tail});
    dyn_owner = l.pick(choose_b, l.num(2, 2), l.pick(choose_loc, l.num(2, 1), l.num(2, 0)));
    dyn_valid = l.either(choose_b, l.either(choose_loc, choose_h));
    dyn_cut = l.both(choose_h, h_cut);
  } else {
    const auto choose_loc =
        l.both(local_avail,
               l.either(local_mid,
                        l.both(l.inv(seg_mid), l.both(l.inv(burst_held),
                                                      l.either(local_turn, l.inv(h_has_beat))))));
    const auto choose_h = l.both(l.inv(choose_loc), h_offered);
    choose_h_tail = l.every(std::array{l.inv(choose_loc), h_has_beat, h_eff_tail});
    dyn_owner = l.pick(choose_loc, one, zero);
    dyn_valid = l.either(choose_loc, choose_h);
    dyn_cut = l.both(choose_h, h_cut);
  }

  // Stall lock: once offered without ready, freeze {owner, cut, valid} until handshake!
  const auto out_owner = l.pick(out_stalled, out_stall_owner, dyn_owner);
  const auto out_valid = l.pick(out_stalled, one, dyn_valid);
  const auto out_cut = ilv && !direct ? l.pick(out_stalled, out_stall_cut, dyn_cut) : zero;
  const auto out_is_b = share_resp ? l.eq(out_owner, 2) : zero;
  const auto out_is_local = l.eq(out_owner, 1);
  const auto out_is_h = l.eq(out_owner, 0);

  const auto rrsp_valid = l.both(out_valid, l.inv(out_is_b));
  const auto wrsp_valid = share_resp ? l.both(out_valid, out_is_b) : bhold_valid;
  const auto rrsp_fire = l.both(active(rrsp_valid), rrsp_ready);
  const auto b_pop = l.both(active(wrsp_valid), wrsp_ready);
  const auto shared_fire = share_resp ? l.either(rrsp_fire, b_pop) : rrsp_fire;
  const auto r_pop = l.both(rrsp_fire, out_is_h);
  const auto direct_bypass_pop = can_direct_bypass ? l.both(direct_bypass_avail, r_pop) : zero;
  if (p.monitor_capacity && !p.write_only) {
    l.bind("sva/r.out_owner", out_owner);
    l.bind("sva/r.receive", receive);
    l.bind("sva/r.receive_tail", receive_tail);
    l.bind("sva/r.receive_row", r_tree_idx);
    l.bind("sva/r.out_row", l.pick(out_is_local, local_row, h_eff_row));
    l.bind("sva/r.direct_offer", l.both(direct_bypass_avail, l.both(rrsp_valid, out_is_h)));
  }
  const auto h_pop = p.fused_merge ? l.both(r_pop, h_eff_leaves_word) : r_pop;
  const auto h_sub_step = p.fused_merge ? l.both(r_pop, l.inv(h_eff_leaves_word)) : zero;
  const auto local_fire_out = l.both(rrsp_fire, out_is_local);
  const auto local_done_out =
      l.both(local_fire_out, report_only ? l.either(local_last, silent) : local_last);
  const auto local_done = l.either(local_done_out, local_silent_drop);
  // Zero-bubble local/timeout load: reloads immediately on the retiring beat of local_active when
  // the shared R readout tree is available (`r_tree_for_local` is purely registered).
  const auto local_can_load =
      l.both(l.either(l.inv(local_valid), local_done_out),
             l.both(any_local_r, timeout ? l.either(l.inv(failed), l.inv(have_word)) : one));
  const auto r_silent_pick =
      report_only
          ? active(l.every(std::array{l.inv(local_valid), any_local_r, l.inv(have_word), silent}))
          : zero;
  const auto local_load = active(l.both(l.both(local_can_load, l.inv(silent)), r_tree_for_local));
  // At h_beat_last=1, ResponseSegment::offered equals have_word regardless of h_succ/target_rvalid.
  const auto out_h_tail_valid =
      l.pick(out_stalled, l.both(l.eq(out_stall_owner, 0), h_beat_last), choose_h_tail);
  const auto r_tail_fire = l.both(active(out_h_tail_valid), rrsp_ready);
  const auto read_done =
      l.bind("r.pop", l.either(r_tail_fire, l.either(local_done, r_silent_pick)));
  const auto read_done_row =
      l.pick(r_silent_pick, r_tree_idx, l.pick(local_done, local_row, h_eff_row));
  // Retiring read order-queue position comes directly from registered H[deq].ahead / local.ahead.
  const auto use_loc_row = report_only ? l.either(out_is_local, local_silent_drop) : out_is_local;
  const auto local_ahead_full = local_ah_w < r_ah_w ? l.zext(local_ahead, r_ah_w) : local_ahead;
  const auto h_or_loc_ahead = l.pick(use_loc_row, local_ahead_full, h_head_ahead);
  const auto r_done_ahead_live =
      can_direct_bypass
          ? l.pick(l.both(l.inv(use_loc_row), direct_bypass_avail), r_tree_pos, h_or_loc_ahead)
          : h_or_loc_ahead;
  const auto read_done_pos = report_only
                                 ? l.pick(r_silent_pick, l.fit(oldest_unrecv_rank, r_ah_w),
                                          !p.write_only ? r_done_ahead_live : local_ahead_full)
                                 : (!p.write_only ? r_done_ahead_live : local_ahead_full);

  // Update stall lock, segment state, block count, turns.
  const auto shared_stalled =
      share_resp ? l.both(active(out_valid), l.inv(l.pick(out_is_b, wrsp_ready, rrsp_ready)))
                 : l.both(active(rrsp_valid), l.inv(rrsp_ready));
  l.b.update(out_stalled, shared_stalled);
  l.b.update(out_stall_owner,
             l.pick(l.both(out_valid, l.inv(out_stalled)), dyn_owner, out_stall_owner));
  if (ilv && !direct) {
    l.b.update(out_stall_cut,
               l.pick(l.both(out_valid, l.inv(out_stalled)), dyn_cut, out_stall_cut));
    const auto h_active_for_seg = l.both(have_word, l.both(l.inv(local_mid), l.inv(out_is_b)));
    const auto seg_reset = l.either(r_pop, l.either(out_is_b, out_is_local));
    seg_window->advance(seg_reset, h_succ, h_active_for_seg, inside_blk);
    const auto next_seg_mid = l.pick(r_pop, l.both(l.inv(h_beat_last), l.inv(out_cut)), seg_mid);
    l.b.update(seg_mid, next_seg_mid);
  }
  if (has_blocks) {
    const auto next_blk =
        l.pick(r_pop,
               l.pick(l.either(h_beat_last, l.eq(block_count, p.interleave_beats - 1)),
                      l.num(l.width(block_count), 0), l.inc(block_count)),
               block_count);
    l.b.update(block_count, next_blk);
  }
  if (share_resp) {
    const auto r_end_seg = l.either(local_done_out, l.both(r_pop, l.either(h_eff_tail, out_cut)));
    l.b.update(out_b_turn, l.pick(b_pop, zero, l.pick(r_end_seg, one, out_b_turn)));
  }
  if ((!ilv || direct) && !p.write_only)
    l.b.update(burst_held, l.pick(r_pop, l.inv(h_eff_tail), burst_held));
  (void)shared_fire;

  // ---------------- 9. Drive RRSP, WRSP & Hints ----------------
  const auto local_face_code =
      p.failure_classes
          ? l.pick(local_miss_desc, l.num(p.result_bits, p.decode_flag ? 1 : 3), local_code)
          : local_code;
  const auto local_face_data =
      p.failure_classes
          ? l.pick(local_miss_desc, decode_packet::word_data(l, local_left, p.data_bits),
                   l.num(p.data_bits, 0))
          : l.num(p.data_bits, 0);
  const auto h_eff_code =
      can_direct_bypass ? l.pick(direct_bypass_avail, r_code_in, h_head_code) : h_head_code;
  const auto h_eff_data =
      can_direct_bypass ? l.pick(direct_bypass_avail, r_data_in, h_head_data) : h_head_data;
  const auto h_eff_groups = can_direct_bypass && p.carry_groups
                                ? l.pick(direct_bypass_avail, *r_groups_in, h_head_groups)
                                : h_head_groups;
  const auto h_eff_first =
      can_direct_bypass ? l.pick(direct_bypass_avail, cur_first, h_head_first) : h_head_first;
  const auto h_eff_size =
      can_direct_bypass ? l.pick(direct_bypass_avail, r_desc_size, h_head_size) : h_head_size;
  const auto h_eff_id = can_direct_bypass && p.id_bits
                            ? l.pick(direct_bypass_avail, r_desc_id, h_head_id)
                            : h_head_id;
  const auto h_eff_source = can_direct_bypass && stored_source_bits
                                ? l.pick(direct_bypass_avail, r_desc_source, h_head_source)
                                : h_head_source;
  const auto h_eff_tag = can_direct_bypass && p.tag_bits
                             ? l.pick(direct_bypass_avail, r_desc_tag, h_head_tag)
                             : h_head_tag;
  const auto h_eff_flow = can_direct_bypass && flow_bits
                              ? l.pick(direct_bypass_avail, r_desc_flow, h_head_flow)
                              : h_head_flow;
  const auto h_eff_shape = can_direct_bypass && (p.fused_merge || p.response_run_bits > 0)
                               ? l.pick(direct_bypass_avail, r_desc_shape, h_head_shape)
                               : h_head_shape;
  const auto h_eff_cursor = can_direct_bypass && cursor_bits
                                ? l.pick(direct_bypass_avail, cur_cursor, h_head_cursor)
                                : h_head_cursor;
  const auto h_eff_excl = can_direct_bypass && (passthrough || network)
                              ? l.pick(direct_bypass_avail, r_excl_in, h_head_excl)
                              : h_head_excl;
  const auto h_eff_user = can_direct_bypass && has_ruser
                              ? l.pick(direct_bypass_avail, r_user_in, h_head_user)
                              : h_head_user;
  const auto h_head_ok = l.eq(h_eff_code, 0);
  ValueId h_emit_data = h_eff_data, h_emit_groups = h_eff_groups;
  if (p.fused_merge && !p.write_only) {
    const auto bmask = read_word_byte_mask(l, h_head_size, h_head_shape, h_head_merge,
                                           h_head_in_start_word, h_head_start_low, h_head_cursor,
                                           h_head_sub_left, bytes, t_word, p.packet_len_bits);
    const auto dmask = strobe_lanes(l.b, bmask, bytes);
    const auto masked_data = l.both(h_head_data, dmask);
    h_emit_data =
        can_direct_bypass ? l.pick(direct_bypass_avail, r_data_in, masked_data) : masked_data;
    if (p.carry_groups) {
      const auto gpb = p.data_user_bits_per_byte;
      const auto masked_groups = groups::gather(
          l, l.both(groups::spread(l, h_head_groups, bytes, gpb), dmask), bytes, gpb);
      h_emit_groups = can_direct_bypass ? l.pick(direct_bypass_avail, *r_groups_in, masked_groups)
                                        : masked_groups;
    }
  }
  h_emit_data = l.pick(h_head_ok, h_emit_data, l.num(p.data_bits, 0));
  if (p.carry_groups)
    h_emit_groups =
        l.pick(h_head_ok, h_emit_groups, l.num(p.data_bits / 8 * p.data_user_bits_per_byte, 0));
  const auto r_out_data = l.pick(out_is_local, local_face_data, h_emit_data);
  const auto r_out_code = l.pick(out_is_local, local_face_code, h_eff_code);
  const auto r_out_first =
      l.pick(out_is_local, l.either(local_first, local_miss_desc), h_eff_first);
  const auto r_out_last = l.bind("r.response_last", l.pick(out_is_local, local_last, h_eff_tail));
  const auto r_out_size = l.pick(out_is_local, local_size, h_eff_size);
  const auto r_out_id =
      p.id_bits ? std::optional{l.pick(out_is_local, local_id, h_eff_id)} : std::nullopt;
  const auto r_out_source = stored_source_bits
                                ? std::optional{l.pick(out_is_local, local_source, h_eff_source)}
                                : (p.source_bits ? std::optional{const_r_src} : std::nullopt);
  const auto r_out_tag =
      p.tag_bits ? std::optional{l.pick(out_is_local, local_tag, h_eff_tag)} : std::nullopt;
  const auto r_out_cursor = cursor_bits ? l.pick(out_is_local, local_cursor, h_eff_cursor) : zero;
  const auto r_out_addr = expand_address(r_out_cursor, cursor_bits);
  const auto r_out_excl = passthrough || network ? l.pick(out_is_local, zero, h_eff_excl) : zero;
  std::optional<ValueId> r_out_user;
  if (has_ruser)
    r_out_user = l.pick(out_is_local, l.num(p.response_user_bits, 0), h_eff_user);
  std::optional<ValueId> r_out_groups;
  if (p.carry_groups)
    r_out_groups =
        l.pick(out_is_local, l.num(p.data_bits / 8 * p.data_user_bits_per_byte, 0), h_emit_groups);
  const auto r_out_count_ovr = p.failure_classes ? l.both(out_is_local, local_miss_desc) : zero;
  const auto r_out_err_flag = p.decode_flag ? r_out_count_ovr : zero;

  response_face("rrsp", rrsp_valid, r_out_addr, r_out_code, r_out_first, r_out_last, r_out_data,
                r_out_size, r_out_id, r_out_source, r_out_tag, r_out_excl, r_out_user, r_out_groups,
                r_out_count_ovr, r_out_err_flag);

  const auto w_out_addr = expand_address(bhold_addr, w_addr_bits);
  response_face("wrsp", wrsp_valid, w_out_addr, bhold_code, one, one, l.num(p.data_bits, 0),
                l.num(3, 2), p.id_bits ? std::optional{bhold_id} : std::nullopt,
                p.source_bits ? std::optional{bhold_source} : std::nullopt,
                p.tag_bits ? std::optional{bhold_tag} : std::nullopt, bhold_excl,
                has_buser ? std::optional{bhold_user} : std::nullopt,
                has_btrace ? b_groups(bhold_trace) : std::nullopt, zero, zero);

  if (ilv) {
    const auto cut_out = l.both(rrsp_valid, out_cut);
    l.bind("cut", cut_out);
    l.b.output("nl_hint_cut", cut_out, "hint", "cut");
  }
  if (p.response_run_bits) {
    const auto r_out_shape = l.pick(out_is_local, local_shape, h_eff_shape);
    Fields run_d{{"burst", shape_to_burst(l, r_out_shape)},
                 {"size", r_out_size},
                 {"length", shape_to_wrap_len(l, r_out_shape)}};
    const auto we = burst_run_end(l, run_d, r_out_addr, p.data_bits, p.response_run_bits);
    l.bind("wrap_end", we);
    l.b.output("nl_hint_wrap_end", we, "hint", "wrap_end");
  }
  if (flow_bits) {
    const auto r_out_flow = l.pick(out_is_local, local_flow, h_eff_flow);
    if (share_resp) {
      const auto flow_out = l.pick(out_is_b, bhold_flow, r_out_flow);
      l.b.output("nl_hint_response_flow", flow_out, "hint", "response_flow");
    } else {
      l.b.output("nl_hint_w_response_flow", bhold_flow, "hint", "w_response_flow");
      l.b.output("nl_hint_r_response_flow", r_out_flow, "hint", "r_response_flow");
    }
  }

  // ---------------- 10. Complete B capture & B readout tree ----------------
  const auto bhold_room = l.both(l.either(l.inv(bhold_valid), b_pop), l.inv(b_unoffered));
  const auto b_local_fire = active(l.both(l.both(bhold_room, b_loc_valid), l.inv(silent)));
  const auto wsilent = report_only ? active(l.both(b_loc_valid, silent)) : zero;
  const auto b_net_fire =
      l.bind("w.b_fire", active(l.every(std::array{l.inv(failed), bhold_room, l.inv(b_loc_valid),
                                                   b_has_cand, any_b_match, l.inv(w_refused)})));
  const auto b_retire_row_evt = l.either(b_net_fire, l.either(b_local_fire, wsilent));
  const auto b_capture_to_hold = l.either(b_net_fire, l.either(b_local_fire, w_refused));

  const auto b_use_loc_ret = l.either(b_local_fire, wsilent);
  const auto b_net_pos_idx = one_hot_index(l, b_match_pos_vec, w_index_bits);
  const auto b_net_row_idx = select_one_hot(l, w_ord_rows, b_match_pos_vec);
  const auto b_done_pos = l.pick(b_use_loc_ret, b_loc_pos, b_net_pos_idx);
  const auto b_tree_idx = l.pick(b_use_loc_ret, b_loc_row, b_net_row_idx);

  // Registered b_loc_key and b_cand_key drive retiring-key promotion and AR blocking.
  const auto b_retire_key = target_id_bits ? l.pick(b_use_loc_ret, b_loc_key, b_cand_key) : zero;

  // Share the second per-entry key comparator in shared_pool across read `ar_blk_key` (same-key
  // local read AR block) and write `b_retire_key` (promoting the next write of the same key to
  // key-head on B retirement). Because every retiring write is the unique `is_head == 1` entry of
  // its key, remaining writes of `b_retire_key` are exactly those with `!w_ord_is_head[q]`,
  // decoupling promotion and bitmap updates from `b_match_pos_vec` decode.
  const auto ar_blk_key =
      !p.write_only ? l.pick(ar_blocked, ar_id, r_req_key) : l.num(std::max(1U, target_id_bits), 0);
  std::vector<ValueId> ar_block_vec(r_cap), w_promote_cand(w_cap, zero);
  if (shared_pool) {
    for (unsigned pos = 0; pos < total_cap; ++pos) {
      const unsigned q = total_cap - 1U - pos;
      const auto aux_key_p = l.pick(r_slot_live[pos], ar_blk_key, b_retire_key);
      const auto aux_hit = target_id_bits ? l.same(r_ord[pos].key, aux_key_p) : one;
      ar_block_vec[pos] = l.both(r_st_loc[pos], ilv ? aux_hit : one);
      w_promote_cand[q] = l.every(std::array{w_ord_valid[q], l.inv(w_ord_is_head[q]), aux_hit});
    }
  } else {
    for (unsigned pos = 0; pos < r_cap; ++pos) {
      const auto kh =
          !p.write_only && ilv && target_id_bits ? l.same(r_ord_keys[pos], ar_blk_key) : one;
      ar_block_vec[pos] = l.both(r_st_loc[pos], kh);
    }
    for (unsigned q = 0; q < w_cap; ++q) {
      const auto kh = target_id_bits ? l.same(w_ord_keys[q], b_retire_key) : one;
      w_promote_cand[q] = l.every(std::array{w_ord_valid[q], l.inv(w_ord_is_head[q]), kh});
    }
  }
  const auto any_ar_block_next = !p.write_only ? l.any(ar_block_vec) : zero;
  const auto any_w_promote = use_w_key_bitmap ? l.any(w_promote_cand) : zero;
  const auto w_promote_head = first_mask_two_level(l, w_promote_cand);

  auto read_w_field = [&](auto getter) -> ValueId {
    std::vector<ValueId> vals(w_cap);
    for (unsigned k = 0; k < w_cap; ++k)
      vals[k] = getter(w_table[k]);
    return select_by_index(l, vals, b_tree_idx);
  };
  const auto b_row_id =
      p.id_bits ? (id_in_key ? l.b.slice(b_retire_key, key_idx_w, p.id_bits)
                             : read_w_field([](const CompactRow &row) { return row.id; }))
                : zero;
  const auto b_row_source = stored_source_bits
                                ? read_w_field([](const CompactRow &row) { return row.source; })
                                : const_w_src;
  const auto b_row_tag =
      p.tag_bits ? read_w_field([](const CompactRow &row) { return row.tag; }) : zero;
  const auto b_row_flow = flow_bits ? l.b.slice(b_retire_key, key_seq_w, flow_bits) : zero;
  const auto b_row_lock =
      passthrough || network ? read_w_field([](const CompactRow &row) { return row.lock; }) : zero;
  if (exclusive_writes) {
    // A failed target answers its own writes locally. A refused write never
    // reached the target and has no mark.
    const auto native_answer =
        l.either(b_net_fire, timeout ? l.both(b_use_loc_ret, b_loc_is_nat) : zero);
    exclusive_writes->update(l.every(std::array{w_head, w.at("lock"), l.inv(w_reject_eff)}),
                             id_to_port(w_req_key), l.both(native_answer, b_row_lock),
                             id_to_port(b_retire_key));
  }
  const auto b_row_excl_fail =
      network ? read_w_field([](const CompactRow &row) { return row.w_excl_fail; }) : zero;
  const auto b_row_addr =
      w_addr_bits ? read_w_field([](const CompactRow &row) { return row.w_addr; }) : zero;
  const auto b_row_bad =
      need_sep_w_code
          ? read_w_field([](const CompactRow &row) { return row.w_bad; })
          : read_w_field([&](const CompactRow &row) { return l.b.slice(row.size, 2, 1); });
  const auto b_row_code =
      need_sep_w_code
          ? read_w_field([](const CompactRow &row) { return row.w_code; })
          : read_w_field([&](const CompactRow &row) { return l.b.slice(row.size, 0, 2); });

  auto b_net_code =
      map_resp_result(l, b_cand_resp, b_row_bad,
                      passthrough ? std::optional{b_row_lock} : std::nullopt, p.result_bits);
  if (network)
    b_net_code = l.pick(b_row_excl_fail, l.num(p.result_bits, 0), b_net_code);
  const auto b_loc_code = timeout
                              ? l.pick(b_loc_is_nat,
                                       network ? l.pick(b_row_excl_fail, l.num(p.result_bits, 0),
                                                        l.num(p.result_bits, 2))
                                               : l.num(p.result_bits, 2),
                                       b_row_code)
                              : b_row_code;
  auto w_refused_code =
      windowed ? l.pick(w_head_missed, l.num(p.result_bits, 1), l.num(p.result_bits, 2))
               : l.num(p.result_bits, 2);
  if (readers)
    w_refused_code = l.pick(w_failing, l.num(p.result_bits, 0), w_refused_code);
  const auto b_cap_code =
      l.pick(b_net_fire, b_net_code, l.pick(b_local_fire, b_loc_code, w_refused_code));
  const auto b_cap_excl =
      passthrough ? l.both(b_net_fire, exclusive_success(l, b_cand_resp, b_row_bad, b_row_lock))
      : network   ? l.both(l.either(b_net_fire, b_local_fire),
                           l.both(l.both(b_row_lock, l.inv(b_row_excl_fail)), l.eq(b_cap_code, 0)))
                  : zero;

  // Update registered local-write pre-selection and b_parked. After a local answer a matching
  // target B waits for no further local answer: the pre-selection stays empty until it is taken.
  const auto b_net_first = l.every(std::array{b_turn, b_has_cand, any_b_match});
  const auto b_loc_load =
      active(l.both(l.inv(b_loc_valid), l.both(any_local_b, l.inv(b_net_first))));
  const auto b_loc_pos_adj = borrow_decrement(
      l, b_local_pos_idx, l.both(b_retire_row_evt, l.below(b_done_pos, b_local_pos_idx)), zero);
  l.b.update(b_loc_valid, l.pick(b_loc_load, one, l.pick(b_use_loc_ret, zero, b_loc_valid)));
  if (!p.read_only)
    l.b.update(b_turn, l.pick(b_use_loc_ret, one, l.pick(b_net_fire, zero, b_turn)));
  l.b.update(b_loc_row, l.pick(b_loc_load, b_local_row_idx, b_loc_row));
  l.b.update(b_loc_pos, l.pick(b_loc_load, b_loc_pos_adj, b_loc_pos));
  if (target_id_bits)
    l.b.update(b_loc_key, l.pick(b_loc_load, b_local_key_comb, b_loc_key));
  if (timeout)
    l.b.update(b_loc_is_nat, l.pick(b_loc_load, b_local_is_nat_comb, b_loc_is_nat));
  if (!p.read_only) {
    const auto b_load_park = l.both(b_arriving, l.inv(b_net_fire));
    const auto b_keep_park = l.both(l.either(b_parked, b_arriving), l.inv(b_net_fire));
    l.b.update(b_parked, timeout ? l.both(b_keep_park, l.inv(failed)) : b_keep_park);
    if (target_id_bits)
      l.b.update(b_parked_id, l.pick(b_load_park, b_in_key, b_parked_id));
    if (pooled)
      l.b.update(b_parked_phys, l.pick(b_load_park, target_bid_raw, b_parked_phys));
    l.b.update(b_parked_resp, l.pick(b_load_park, target_bresp, b_parked_resp));
    if (has_buser)
      l.b.update(b_parked_user, l.pick(b_load_park, *b_port_user, b_parked_user));
    if (has_btrace)
      l.b.update(b_parked_trace, l.pick(b_load_park, *btrace_port, b_parked_trace));
  }

  // Update bhold.
  const auto b_cap_has_row =
      l.either(l.either(b_net_fire, b_local_fire), l.both(w_refused, head_in));
  const auto b_cap_row = l.pick(l.either(b_net_fire, b_local_fire), b_tree_idx, w_admit_row);
  l.b.update(bhold_valid, l.pick(b_capture_to_hold, one, l.pick(b_pop, zero, bhold_valid)));
  l.b.update(bhold_row, l.pick(b_capture_to_hold, b_cap_row, bhold_row));
  l.b.update(bhold_has_row, l.pick(b_capture_to_hold, b_cap_has_row, bhold_has_row));
  l.b.update(bhold_code, l.pick(b_capture_to_hold, b_cap_code, bhold_code));
  if (p.id_bits)
    l.b.update(bhold_id,
               l.pick(b_capture_to_hold, l.pick(w_refused, w.at("id"), b_row_id), bhold_id));
  if (stored_source_bits)
    l.b.update(bhold_source, l.pick(b_capture_to_hold,
                                    l.pick(w_refused, w.at("source"), b_row_source), bhold_source));
  if (p.tag_bits)
    l.b.update(bhold_tag,
               l.pick(b_capture_to_hold, l.pick(w_refused, w.at("tag"), b_row_tag), bhold_tag));
  if (flow_bits)
    l.b.update(bhold_flow,
               l.pick(b_capture_to_hold, l.pick(w_refused, w_req_flow, b_row_flow), bhold_flow));
  if (passthrough || network)
    l.b.update(bhold_excl, l.pick(b_capture_to_hold, b_cap_excl, bhold_excl));
  if (has_buser)
    l.b.update(bhold_user,
               l.pick(b_capture_to_hold,
                      l.pick(b_net_fire, b_cand_user, l.num(p.response_user_bits, 0)), bhold_user));
  if (has_btrace)
    l.b.update(bhold_trace,
               l.pick(b_capture_to_hold, l.both(b_net_fire, b_cand_trace), bhold_trace));
  if (w_addr_bits)
    l.b.update(bhold_addr,
               l.pick(b_capture_to_hold,
                      l.pick(w_refused, l.fit(w_orig_addr, w_addr_bits), b_row_addr), bhold_addr));

  if (owned) {
    l.b.update(owner_gone, b_retire_row_evt);
    if (stored_source_bits)
      l.b.update(gone_source, l.pick(b_retire_row_evt, b_row_source, gone_source));
    if (p.id_bits)
      l.b.update(gone_id, l.pick(b_retire_row_evt, b_row_id, gone_id));
    l.b.update(gone_lock, l.pick(b_retire_row_evt, b_row_lock, gone_lock));
  }

  // ---------------- 11. Compacting order-queue insertion positions & tags ----------------
  const auto r_insert_pos =
      l.fit(l.pick(read_done, l.dec(r_live_count), r_live_count), r_index_bits);
  const auto w_insert_pos =
      l.fit(l.pick(b_retire_row_evt, l.dec(w_ord_cnt), w_ord_cnt), w_index_bits);
  ValueId aw_has_older = zero;
  if (use_w_key_bitmap) {
    const auto aw_key_live = target_id_bits ? select_by_index(l, w_key_has, aw_key) : w_key_has[0];
    const auto ret_same_aw =
        l.both(b_retire_row_evt, target_id_bits ? l.same(b_retire_key, aw_key) : one);
    aw_has_older = l.pick(ret_same_aw, any_w_promote, aw_key_live);
    const auto clr_key_evt = l.both(b_retire_row_evt, l.inv(any_w_promote));
    for (unsigned j = 0; j < w_num_has_keys; ++j) {
      const auto set_j = l.both(w_push, target_id_bits ? l.eq(aw_key, j) : one);
      const auto clr_j = l.both(clr_key_evt, target_id_bits ? l.eq(b_retire_key, j) : one);
      l.b.update(w_key_has[j], l.pick(set_j, one, l.pick(clr_j, zero, w_key_has[j])));
    }
  } else {
    const auto b_loc_pos_dec = decode_one_hot_factored(l, b_loc_pos, w_cap, b_use_loc_ret);
    std::vector<ValueId> aw_older_rem(w_cap);
    for (unsigned q = 0; q < w_cap; ++q) {
      const auto ret_q =
          l.pick(b_use_loc_ret, b_loc_pos_dec[q], l.both(b_net_fire, b_match_pos_vec[q]));
      aw_older_rem[q] = l.both(w_cmp_hit[q], l.inv(ret_q));
    }
    aw_has_older = l.any(aw_older_rem);
  }
  const auto r_admit_ord_tag = l.pick(r_reject_eff, l.num(2, kOrdLocWait), l.num(2, kOrdNat));
  const auto w_admit_ord_tag = l.b.concat(l.inv(aw_has_older), w_reject);

  // ---------------- 12. Update W front-end, AW/W ports, unaccepted_tail & W ID pool
  // ----------------
  const auto w_bad_now = l.either(w_bad, l.both(main_beat, w.at("error")));
  const auto w_local_code =
      (network || readers)
          ? l.pick(w_excl, l.num(p.result_bits, 0),
                   windowed ? l.pick(w_miss, l.num(p.result_bits, 1), l.num(p.result_bits, 2))
                            : l.num(p.result_bits, 2))
          : (windowed ? l.pick(w_miss, l.num(p.result_bits, 1), l.num(p.result_bits, 2))
                      : l.num(p.result_bits, 2));
  l.b.update(wb, l.pick(w_head, l.inv(w_refused), l.pick(w_push, zero, wb)));
  l.b.update(head_pending, l.pick(l.both(w_head, l.inv(l.either(head_in, w_room))), one,
                                  l.pick(take_w, zero, head_pending)));
  l.b.update(head_in, l.pick(take_w, zero, l.pick(l.both(w_head_word, w_beat_room), one, head_in)));
  l.b.update(w_reject, l.pick(w_head, w_reject_eff, w_reject));
  l.b.update(wd, l.pick(w_head, l.both(in_last, w_head_beat), l.pick(main_beat, in_last, wd)));
  l.b.update(wp, l.pick(w_head, l.inv(w_reject_eff), l.both(wp, l.inv(aw_fire))));
  l.b.update(w_bad,
             l.pick(w_head, w.at("error"), l.either(w_bad, l.both(main_beat, w.at("error")))));
  l.b.update(w_rem, l.pick(l.either(w_head, l.both(take_w, head_pending)), w.at("length"),
                           l.pick(main_beat, l.dec(w_rem), w_rem)));
  if (windowed)
    l.b.update(w_miss, l.pick(w_head, w_head_missed, w_miss));
  if (network || readers)
    l.b.update(w_excl, l.pick(w_head, w_failing, w_excl));

  // Track row indices for head_in (admit without head) and AW stage.
  const auto take_w_row = l.both(w_admit, l.inv(w_refused));
  l.b.update(w_admit_row, l.pick(take_w_row, w_alloc_idx, w_admit_row));
  l.b.update(aw_row, l.pick(l.both(w_head, l.inv(w_refused)),
                            l.pick(head_in, w_admit_row, w_alloc_idx), aw_row));

  // Precompute port-ready AW signals at w_head (frozen automatically on failed since
  // w_reject_eff=1).
  const auto attr_map = p.attributes.value_or(TargetAttributes::amba());
  const auto w_aw_load = l.both(w_head, l.inv(w_refused));
  const auto w_aw_port_load = l.both(w_aw_load, l.inv(w_reject_eff));
  if (!p.read_only) {
    const auto raw_a = w.at(p.start_address ? "start_address" : "address");
    const auto loc_a = windowed ? localized(raw_a) : raw_a;
    auto c_val = map_attributes(l, attr_map.write_cache, w.at("cache"), w.at("protection"), one);
    if (passthrough)
      c_val = exclusive_target_cache(l, p.axi3, w.at("lock"), w.at("cache"), c_val);
    const auto p_val = map_attributes(l, attr_map.prot, w.at("cache"), w.at("protection"), one);
    l.b.update(aw_addr, l.pick(w_aw_port_load, l.fit(loc_a, p.address_bits), aw_addr));
    l.b.update(aw_len, l.pick(w_aw_port_load, l.fit(w.at("length"), axi_len_bits), aw_len));
    l.b.update(aw_cache, l.pick(w_aw_port_load, c_val, aw_cache));
    l.b.update(aw_prot, l.pick(w_aw_port_load, p_val, aw_prot));
    if (p.region_port) {
      const auto reg_v =
          !windowed ? l.num(4, 0)
                    : mapping_decode::region(l, raw_a, address_bits, p.mappings, p.stripes);
      l.b.update(aw_region, l.pick(w_aw_port_load, reg_v, aw_region));
    }
    if (!p.axqos_levels.empty()) {
      std::vector<ValueId> arms;
      arms.reserve(p.axqos_levels.size());
      std::ranges::transform(p.axqos_levels, std::back_inserter(arms),
                             [&](unsigned v) { return l.num(4, v); });
      const auto qv = p.level_bits ? l.by_index(w.at("level"), arms) : arms.front();
      l.b.update(aw_qos, l.pick(w_aw_port_load, qv, aw_qos));
    }
    if (!p.user.empty()) {
      const auto flags = p.user_bits ? std::optional{w.at("user")} : std::nullopt;
      const auto uv = map_attributes(l, p.user, w.at("cache"), w.at("protection"), one, flags);
      l.b.update(aw_user, l.pick(w_aw_port_load, uv, aw_user));
    }
  }
  if (!p.read_only || network) {
    l.b.update(aw_size, l.pick(w_aw_load, w.at("size"), aw_size));
    l.b.update(aw_burst, l.pick(w_aw_load, w.at("burst"), aw_burst));
  }
  if (passthrough || network)
    l.b.update(aw_lock, l.pick(w_aw_load, w.at("lock"), aw_lock));
  if (p.id_bits)
    l.b.update(aw_id_reg, l.pick(w_aw_load, w.at("id"), aw_id_reg));
  if (stored_source_bits)
    l.b.update(aw_src_reg, l.pick(w_aw_load, w.at("source"), aw_src_reg));
  if (p.tag_bits)
    l.b.update(aw_tag_reg, l.pick(w_aw_load, w.at("tag"), aw_tag_reg));
  if (flow_bits)
    l.b.update(aw_flow_reg, l.pick(w_aw_load, w_req_flow, aw_flow_reg));
  if (q_bits)
    l.b.update(aw_key_seq_reg, l.pick(w_aw_load, l.b.slice(w_req_key, 0, q_bits), aw_key_seq_reg));
  if (w_addr_bits)
    l.b.update(aw_w_addr, l.pick(w_aw_load, l.fit(w_orig_addr, w_addr_bits), aw_w_addr));
  if (network)
    l.b.update(aw_net_len,
               l.pick(w_aw_load, merge_net_orig ? w_in.at("length") : w.at("length"), aw_net_len));
  if (merge_net_orig) {
    l.b.update(aw_net_size, l.pick(w_aw_load, w_in.at("size"), aw_net_size));
    l.b.update(aw_net_burst, l.pick(w_aw_load, w_in.at("burst"), aw_net_burst));
  }

  // W stage & unaccepted_tail.
  const auto w_drop_now = l.pick(collecting, w_reject, w_reject_eff);
  l.b.update(wf, l.pick(w_load, one, l.pick(w_beat, zero, wf)));
  const auto w_load_port = write_timer ? l.both(w_load, l.inv(failed)) : w_load;
  l.b.update(wlast, l.pick(w_load, in_last, wlast));
  l.b.update(wdrop, l.pick(w_load_port, w_drop_now, wdrop));
  const auto void_beat =
      network ? l.either(w.at("error"), l.pick(collecting, w_excl, w_failing)) : w.at("error");
  if (!p.read_only) {
    const auto w_data_in = l.pick(void_beat, l.num(p.data_bits, 0), w.at("data"));
    const auto w_strb_in = l.pick(void_beat, l.num(bytes, 0), w.at("be"));
    l.b.update(wdata_reg, use_w_merge ? l.pick(w_load_port, w_data_in,
                                               l.pick(wm_keep_load, wm.word_data, wdata_reg))
                                      : l.pick(w_load_port, w_data_in, wdata_reg));
    l.b.update(wstrb_reg, use_w_merge ? l.pick(w_load_port, w_strb_in,
                                               l.pick(wm_keep_load, wm.word_be, wstrb_reg))
                                      : l.pick(w_load_port, w_strb_in, wstrb_reg));
    if (p.carry_groups) {
      const auto w_grp_in =
          l.pick(void_beat, l.num(bytes * p.data_user_bits_per_byte, 0), w.at("data_user"));
      l.b.update(*wgroups_reg, use_w_merge
                                   ? l.pick(w_load_port, w_grp_in,
                                            l.pick(wm_keep_load, wm.word_groups, *wgroups_reg))
                                   : l.pick(w_load_port, w_grp_in, *wgroups_reg));
    }
  }

  // Unaccepted W tail tracking (blocks premature B match and B watchdog before last W crosses
  // port).
  const auto tail_loaded = l.both(main_beat, in_last);
  const auto tail_held = l.every(std::array{wvalid_active, wlast, l.inv(w_fire), l.inv(head_in)});
  const auto tail_defer = l.both(l.both(w_push, l.inv(w_reject)), l.either(tail_loaded, tail_held));
  l.b.update(
      w_tail_pending,
      timeout ? l.both(l.inv(failed), l.either(tail_defer, l.both(w_tail_pending, l.inv(w_fire))))
              : l.either(tail_defer, l.both(w_tail_pending, l.inv(w_fire))));
  const auto w_tail_src = l.pick(tail_defer, w_insert_pos, w_tail_pos);
  const auto w_tail_dec_en =
      l.both(l.inv(tail_defer), l.both(b_retire_row_evt, l.below(b_done_pos, w_tail_pos)));
  l.b.update(w_tail_pos, borrow_decrement(l, w_tail_src, w_tail_dec_en, zero));
  l.b.update(w_ord_cnt, l.pick(l.same(w_push, b_retire_row_evt), w_ord_cnt,
                               l.pick(w_push, l.inc(w_ord_cnt), l.dec(w_ord_cnt))));

  // Drive AW and W external ports.
  if (write_timer) {
    l.b.update(held_aw, l.pick(failed, l.pick(target_awready, zero, held_aw),
                               l.both(active(aw_valid_active), l.inv(aw_fire))));
    l.b.update(held_w, l.pick(failed, l.pick(target_wready, zero, held_w),
                              l.both(wvalid_active, l.inv(w_fire))));
  }
  out("axi", "awvalid",
      write_timer ? l.pick(failed, held_aw, active(aw_valid_active)) : active(aw_valid_active));
  out("axi", "awaddr", !p.read_only ? aw_addr : l.num(p.address_bits, 0));
  out("axi", "awlen", !p.read_only ? aw_len : l.num(axi_len_bits, 0));
  out("axi", "awsize",
      !p.read_only ? (write_timer ? frozen("timeout.awsize", aw_size) : aw_size) : l.num(3, 0));
  out("axi", "awburst",
      !p.read_only ? (write_timer ? frozen("timeout.awburst", aw_burst) : aw_burst) : l.num(2, 0));
  if (p.axi5_ports.cache)
    out("axi", "awcache", !p.read_only ? aw_cache : l.num(4, 0));
  if (p.axi5_ports.prot)
    out("axi", "awprot", !p.read_only ? aw_prot : l.num(3, 0));
  if (p.region_port)
    out("axi", "awregion", !p.read_only ? aw_region : l.num(4, 0));
  if (!p.axqos_levels.empty())
    out("axi", "awqos", !p.read_only ? aw_qos : l.num(4, 0));
  const auto aw_lock_out =
      p.axi3 ? l.b.concat(zero, passthrough ? aw_lock : zero) : (passthrough ? aw_lock : zero);
  out("axi", "awlock", write_timer ? frozen("timeout.awlock", aw_lock_out) : aw_lock_out);
  if (!p.user.empty())
    out("axi", "awuser", !p.read_only ? aw_user : l.num(static_cast<unsigned>(p.user.size()), 0));
  if (target_id_bits) {
    const auto aw_id_out =
        !p.read_only ? (pooled ? aw_phys_id : id_to_port(aw_key)) : l.num(phys_id_bits, 0);
    out("axi", "awid", !p.read_only && write_timer ? frozen("timeout.awid", aw_id_out) : aw_id_out);
  }
  out("axi", "wvalid", write_timer ? l.pick(failed, held_w, wvalid_active) : wvalid_active);
  out("axi", "wdata", wdata_reg);
  out("axi", "wstrb", wstrb_reg);
  out("axi", "wlast", write_timer ? frozen("timeout.wlast", wlast) : wlast);
  if (p.axi3 && target_id_bits) {
    const auto wid_src = pooled ? aw_phys_id : id_to_port(l.pick(collecting, aw_key, w_req_key));
    const auto wid_reg =
        !p.read_only ? l.latch("w.id", wid_src, w_load_port) : l.num(phys_id_bits, 0);
    out("axi", "wid", write_timer ? frozen("timeout.wid", wid_reg) : wid_reg);
  }
  write_group_outputs(wgroups_reg, wstrb_reg);

  // Update fused W-side ID pool (frozen on failed!).
  if (pooled && !p.read_only) {
    const auto aw_wait_stall =
        l.both(active(aw_valid_active), l.both(l.inv(target_awready), l.inv(failed)));
    l.b.update(w_pool_held, l.pick(failed, w_pool_held, aw_wait_stall));
    l.b.update(w_pool_idx,
               l.pick(l.both(aw_wait_stall, l.inv(w_pool_held)), aw_pool_chosen, w_pool_idx));
    for (unsigned s = 0; s < w_pool_slots; ++s) {
      const auto add = l.both(aw_fire, l.eq(aw_phys_id, s));
      const auto sub = l.both(b_net_fire, l.eq(b_cand_phys, s));
      l.b.update(w_pool_cnt[s], l.pick(l.same(add, sub), w_pool_cnt[s],
                                       l.pick(add, l.inc(w_pool_cnt[s]), l.dec(w_pool_cnt[s]))));
      l.b.update(w_pool_key[s], l.pick(l.both(add, w_pool_free[s]), aw_key, w_pool_key[s]));
    }
  }

  // ---------------- 13. Update AR head, AR ports, R ID pool, H[0..1], local_active, keyed progress
  // ----------------
  const auto raw_ra = r.at(p.start_address ? "start_address" : "address");
  ValueId r_req_merge = zero, r_req_dataless = zero;
  if (!p.write_only) {
    ValueId r_cmo = zero;
    if (has_read_op) {
      const unsigned cmo_off =
          p.user_bits - p.axi5_attributes.bits() + p.axi5_attributes.cmo_offset();
      r_cmo = l.b.slice(r.at("user"), cmo_off, p.axi5_attributes.cmo);
      if (has_read_cmo)
        r_req_dataless =
            p.axi5_attributes.cmo <= 2 ? l.inv(l.eq(r_cmo, 0)) : shareable::is_read_cmo(l, r_cmo);
    }
    ValueId ar_ra_src = raw_ra;
    ValueId ar_len_src = r.at("length");
    ValueId ar_size_src = r.at("size");
    ValueId ar_burst_src = r.at("burst");
    if (p.fused_merge) {
      const auto rplan = compute_fused_plan(l, r, false, bytes, t_word, p.packet_len_bits);
      r_req_merge = has_read_cmo ? l.both(l.inv(l.eq(rplan.mode, 0)), l.inv(r_req_dataless))
                                 : l.inv(l.eq(rplan.mode, 0));
      ar_ra_src = l.pick(r_req_merge, rplan.start, raw_ra);
      if (l.global_addresses.contains(raw_ra.index))
        ar_ra_src = l.global(ar_ra_src);
      ar_len_src = l.pick(r_req_merge, rplan.length, ar_len_src);
      ar_size_src = l.pick(r_req_merge, rplan.size, ar_size_src);
      ar_burst_src = l.pick(r_req_merge, rplan.kind, ar_burst_src);
    }
    auto rc_val = map_attributes(l, attr_map.read_cache, r.at("cache"), r.at("protection"), zero);
    if (passthrough)
      rc_val = exclusive_target_cache(l, p.axi3, r.at("lock"), r.at("cache"), rc_val);
    ValueId loc_ra = windowed ? localized(ar_ra_src) : ar_ra_src;
    if (has_read_cmo) {
      loc_ra = l.pick(r_req_dataless, shareable::line_base(l, loc_ra), loc_ra);
      ar_len_src = l.pick(r_req_dataless, l.num(l.width(ar_len_src), shareable::line_length(bytes)),
                          ar_len_src);
      ar_size_src = l.pick(r_req_dataless, l.num(3, shareable::line_size(bytes)), ar_size_src);
      ar_burst_src = l.pick(r_req_dataless, l.num(2, 1), ar_burst_src);
      rc_val = l.pick(r_req_dataless, r.at("cache"), rc_val);
    }
    const auto rp_val = map_attributes(l, attr_map.prot, r.at("cache"), r.at("protection"), zero);

    l.b.update(ar_pending,
               timeout ? l.pick(failed, zero,
                                l.pick(take_r_native, one, l.pick(ar_fire, zero, ar_pending)))
                       : l.pick(take_r_native, one, l.pick(ar_fire, zero, ar_pending)));
    const auto ar_blk_raw = l.both(l.either(take_r_native, ar_blocked), any_ar_block_next);
    l.b.update(ar_blocked, timeout ? l.both(l.inv(failed), ar_blk_raw) : ar_blk_raw);
    const auto ar_pos_src = l.pick(take_r_native, r_insert_pos, ar_ord_pos);
    const auto ar_pos_dec_en =
        l.both(l.inv(take_r_native), l.both(read_done, l.below(read_done_pos, ar_ord_pos)));
    l.b.update(ar_ord_pos, borrow_decrement(l, ar_pos_src, ar_pos_dec_en, zero));
    l.b.update(ar_addr, l.pick(take_r_native, l.fit(loc_ra, p.address_bits), ar_addr));
    l.b.update(ar_len, l.pick(take_r_native, l.fit(ar_len_src, axi_len_bits), ar_len));
    l.b.update(ar_size, l.pick(take_r_native, ar_size_src, ar_size));
    l.b.update(ar_burst, l.pick(take_r_native, ar_burst_src, ar_burst));
    l.b.update(ar_cache, l.pick(take_r_native, rc_val, ar_cache));
    l.b.update(ar_prot, l.pick(take_r_native, rp_val, ar_prot));
    if (passthrough)
      l.b.update(ar_lock, l.pick(take_r_native, r.at("lock"), ar_lock));
    if (target_id_bits)
      l.b.update(ar_id, l.pick(take_r_native, r_req_key, ar_id));
    if (p.region_port) {
      const auto reg_v =
          !windowed ? l.num(4, 0)
                    : mapping_decode::region(l, raw_ra, address_bits, p.mappings, p.stripes);
      l.b.update(ar_region, l.pick(take_r_native, reg_v, ar_region));
    }
    if (!p.axqos_levels.empty()) {
      std::vector<ValueId> arms;
      arms.reserve(p.axqos_levels.size());
      std::ranges::transform(p.axqos_levels, std::back_inserter(arms),
                             [&](unsigned v) { return l.num(4, v); });
      const auto qv = p.level_bits ? l.by_index(r.at("level"), arms) : arms.front();
      l.b.update(ar_qos, l.pick(take_r_native, qv, ar_qos));
    }
    if (!p.user.empty()) {
      const auto flags = p.user_bits ? std::optional{r.at("user")} : std::nullopt;
      const auto uv = map_attributes(l, p.user, r.at("cache"), r.at("protection"), zero, flags);
      l.b.update(ar_user, l.pick(take_r_native, uv, ar_user));
    }
    if (has_read_snoop) {
      const auto snoop_v = has_read_op ? read_cmo_opcode(r_cmo) : l.num(4, 0);
      l.b.update(ar_snoop, l.pick(take_r_native, snoop_v, ar_snoop));
    }
    if (has_ar_domain) {
      ValueId dom_v = shareable::default_domain(l, r.at("cache"));
      if (p.axi5_attributes.domain) {
        const unsigned dom_off =
            p.user_bits - p.axi5_attributes.bits() + p.axi5_attributes.domain_offset();
        dom_v = l.b.slice(r.at("user"), dom_off, p.axi5_attributes.domain);
      } else if (has_read_cmo) {
        dom_v = l.pick(r_req_dataless, l.num(2, 0), dom_v);
      }
      l.b.update(ar_domain, l.pick(take_r_native, dom_v, ar_domain));
    }
    if (timeout) {
      l.b.update(held_ar, l.pick(failed, l.pick(target_arready, zero, held_ar),
                                 l.both(active(ar_valid_active), l.inv(ar_fire))));
    }
    if (pooled) {
      const auto ar_wait_stall =
          l.both(active(ar_valid_active), l.both(l.inv(target_arready), l.inv(failed)));
      l.b.update(r_pool_held, l.pick(failed, r_pool_held, ar_wait_stall));
      l.b.update(r_pool_idx,
                 l.pick(l.both(ar_wait_stall, l.inv(r_pool_held)), ar_pool_chosen, r_pool_idx));
      for (unsigned s = 0; s < r_pool_slots; ++s) {
        const auto add = l.both(ar_fire, l.eq(ar_phys_id, s));
        const auto sub = l.both(receive_tail, l.eq(target_rid_raw, s));
        l.b.update(r_pool_cnt[s], l.pick(l.same(add, sub), r_pool_cnt[s],
                                         l.pick(add, l.inc(r_pool_cnt[s]), l.dec(r_pool_cnt[s]))));
        l.b.update(r_pool_key[s], l.pick(l.both(add, r_pool_free[s]), ar_id, r_pool_key[s]));
      }
    }
  }

  out("axi", "arvalid",
      timeout && !p.write_only ? l.pick(failed, held_ar, active(ar_valid_active))
                               : active(ar_valid_active));
  out("axi", "araddr", !p.write_only ? ar_addr : l.num(p.address_bits, 0));
  out("axi", "arlen", !p.write_only ? ar_len : l.num(axi_len_bits, 0));
  out("axi", "arsize", !p.write_only ? ar_size : l.num(3, 0));
  out("axi", "arburst", !p.write_only ? ar_burst : l.num(2, 0));
  if (p.axi5_ports.cache)
    out("axi", "arcache", !p.write_only ? ar_cache : l.num(4, 0));
  if (p.axi5_ports.prot)
    out("axi", "arprot", !p.write_only ? ar_prot : l.num(3, 0));
  if (p.region_port)
    out("axi", "arregion", !p.write_only ? ar_region : l.num(4, 0));
  if (!p.axqos_levels.empty())
    out("axi", "arqos", !p.write_only ? ar_qos : l.num(4, 0));
  if (p.axi5_ports.domain)
    out("axi", "ardomain", has_ar_domain ? ar_domain : l.num(2, 0));
  if (p.axi5_ports.read_snoop)
    out("axi", "arsnoop", has_read_snoop ? ar_snoop : l.num(4, 0));
  out("axi", "arlock",
      p.axi3 ? l.b.concat(zero, passthrough ? ar_lock : zero) : (passthrough ? ar_lock : zero));
  if (!p.user.empty())
    out("axi", "aruser", !p.write_only ? ar_user : l.num(static_cast<unsigned>(p.user.size()), 0));
  if (target_id_bits)
    out("axi", "arid",
        !p.write_only ? (pooled ? ar_phys_id : id_to_port(ar_id)) : l.num(phys_id_bits, 0));

  // Update H[0..1], r_owed, and global r_live_count.
  l.b.update(r_live_count, l.pick(l.same(take_r, read_done), r_live_count,
                                  l.pick(take_r, l.inc(r_live_count), l.dec(r_live_count))));
  if (!p.write_only) {
    const auto h_enq_evt = can_direct_bypass ? l.both(receive, l.inv(direct_bypass_pop)) : receive;
    const auto h_pop_evt = can_direct_bypass ? l.both(h_pop, l.inv(direct_bypass_pop)) : h_pop;
    if (p.monitor_capacity) {
      l.bind("sva/r.buf.push", h_enq_evt);
      l.bind("sva/r.buf.pop", h_pop_evt);
    }
    const auto used_up = l.both(h_enq_evt, l.inv(h_pop_evt));
    const auto used_dn = l.both(h_pop_evt, l.inv(h_enq_evt));
    l.b.update(buf_used,
               l.pick(used_up, l.inc(buf_used), l.pick(used_dn, l.dec(buf_used), buf_used)));
    l.b.update(buf_enq, l.pick(h_enq_evt, l.inv(buf_enq), buf_enq));
    l.b.update(buf_deq, l.pick(h_pop_evt, l.inv(buf_deq), buf_deq));
    l.b.update(r_owed, l.pick(l.same(ar_fire, receive_tail), r_owed,
                              l.pick(ar_fire, l.inc(r_owed), l.dec(r_owed))));
    if (!ilv) {
      l.b.update(r_lock_active,
                 timeout
                     ? l.pick(failed, zero, l.pick(receive, l.inv(exp_native_tail), r_lock_active))
                     : l.pick(receive, l.inv(exp_native_tail), r_lock_active));
      const auto lock_pos_src = l.pick(receive, r_tree_pos, r_lock_pos);
      const auto lock_pos_dec = l.both(read_done, l.below(read_done_pos, lock_pos_src));
      l.b.update(r_lock_pos, borrow_decrement(l, lock_pos_src, lock_pos_dec, zero));
    }
    for (unsigned s = 0; s < 2; ++s) {
      const auto wr_s = l.both(receive, l.eq(buf_enq, s));
      const auto wr_tp_s = l.both(h_enq_evt, l.eq(buf_enq, s));
      const auto wr_data_s = l.both(l.both(rready_active, valid_owned_r), l.eq(buf_enq, s));
      const auto rd_s = l.both(h_pop_evt, l.eq(buf_deq, s));
      const auto sub_s = l.both(h_sub_step, l.eq(buf_deq, s));
      const auto &tp_reg = s == 0 ? buf_tail_p0 : buf_tail_p1;
      l.b.update(tp_reg, l.pick(wr_tp_s, exp_native_tail, l.pick(rd_s, zero, tp_reg)));
      l.b.update(h[s].data, l.pick(has_read_cmo ? wr_s : wr_data_s, r_data_in, h[s].data));
      if (p.carry_groups)
        l.b.update(h[s].data_user,
                   l.pick(has_read_cmo ? wr_s : wr_data_s, *r_groups_in, h[s].data_user));
      if (has_ruser)
        l.b.update(h[s].user, l.pick(wr_s, r_user_in, h[s].user));
      l.b.update(h[s].code, l.pick(wr_s, r_code_in, h[s].code));
      if (passthrough || network)
        l.b.update(h[s].excl, l.pick(wr_s, r_excl_in, h[s].excl));
      l.b.update(h[s].row, l.pick(wr_s, r_tree_idx, h[s].row));
      const auto h_ah_src = l.pick(wr_s, r_tree_pos, h[s].ahead);
      const auto h_ah_dec = l.both(read_done, l.below(read_done_pos, h_ah_src));
      l.b.update(h[s].ahead, borrow_decrement(l, h_ah_src, h_ah_dec, zero));
      if (p.id_bits)
        l.b.update(h[s].id, l.pick(wr_s, r_desc_id, h[s].id));
      if (stored_source_bits)
        l.b.update(h[s].source, l.pick(wr_s, r_desc_source, h[s].source));
      if (p.tag_bits)
        l.b.update(h[s].tag, l.pick(wr_s, r_desc_tag, h[s].tag));
      if (flow_bits)
        l.b.update(h[s].flow, l.pick(wr_s, r_desc_flow, h[s].flow));
      if (q_bits)
        l.b.update(h[s].key, l.pick(wr_s, r_desc_key_seq, h[s].key));
      l.b.update(h[s].size, l.pick(wr_s, r_desc_size, h[s].size));
      if (p.fused_merge || p.response_run_bits > 0)
        l.b.update(h[s].shape, l.pick(wr_s, r_desc_shape, h[s].shape));
      if (cursor_bits)
        l.b.update(h[s].cursor,
                   l.pick(wr_s, cur_cursor, l.pick(sub_s, next_h_cursor, h[s].cursor)));
      l.b.update(h[s].tail, l.pick(wr_s, exp_native_tail, h[s].tail));
      l.b.update(h[s].first, l.pick(wr_s, cur_first, l.pick(sub_s, zero, h[s].first)));
      if (p.fused_merge) {
        l.b.update(h[s].merge, l.pick(wr_s, r_desc_merge, h[s].merge));
        l.b.update(h[s].in_start_word,
                   l.pick(wr_s, l.both(r_desc_merge, cur_first), h[s].in_start_word));
        l.b.update(h[s].start_low, l.pick(wr_s, l.b.slice(cur_cursor, 0, t_word), h[s].start_low));
        l.b.update(h[s].sub_left,
                   l.pick(wr_s, cur_left, l.pick(sub_s, l.dec(h[s].sub_left), h[s].sub_left)));
      }
    }
  }

  // Update local_active & local_load_req & local_turn.
  if (!p.write_only) {
    const auto want_req =
        l.every(std::array{l.inv(local_valid), l.inv(local_load), l.inv(r_silent_pick), any_local_r,
                           rready_active, l.either(local_turn, l.inv(have_word))});
    l.b.update(local_load_req, want_req);
    l.b.update(local_turn, l.pick(local_done, zero, l.pick(r_tail_fire, one, local_turn)));
  }
  const auto loc_takeover_nat =
      use_keyed_progress && timeout ? l.both(r_desc_is_nat, cur_in_prog) : zero;
  l.b.update(local_valid, l.pick(local_load, one, l.pick(local_done, zero, local_valid)));
  const auto local_step = l.both(local_fire_out, l.inv(local_done_out));
  l.b.update(local_row, l.pick(local_load, r_tree_idx, local_row));
  const auto loc_ah_src = l.pick(local_load, oldest_unrecv_rank, local_ahead);
  const auto loc_ah_src_full = local_ah_w < r_ah_w ? l.zext(loc_ah_src, r_ah_w) : loc_ah_src;
  const auto loc_ah_dec = l.both(read_done, l.below(read_done_pos, loc_ah_src_full));
  l.b.update(local_ahead, borrow_decrement(l, loc_ah_src, loc_ah_dec, zero));
  l.b.update(local_first, l.pick(local_load, l.pick(loc_takeover_nat, cur_first, r_desc_first),
                                 l.pick(local_step, zero, local_first)));
  l.b.update(local_left, l.pick(local_load, l.pick(loc_takeover_nat, cur_left, r_desc_left),
                                l.pick(local_step, l.dec(local_left), local_left)));
  l.b.update(local_size, l.pick(local_load, r_desc_size, local_size));
  const auto loaded_is_miss = r_desc_is_miss;
  l.b.update(local_code,
             l.pick(local_load,
                    l.pick(loaded_is_miss, l.num(p.result_bits, 1), l.num(p.result_bits, 2)),
                    local_code));
  if (p.failure_classes) {
    const auto is_desc = l.both(loaded_is_miss, l.inv(l.eq(r_desc_left, 0)));
    l.b.update(local_miss_desc, l.pick(local_load, is_desc, local_miss_desc));
  }
  if (p.id_bits)
    l.b.update(local_id, l.pick(local_load, r_desc_id, local_id));
  if (stored_source_bits)
    l.b.update(local_source, l.pick(local_load, r_desc_source, local_source));
  if (p.tag_bits)
    l.b.update(local_tag, l.pick(local_load, r_desc_tag, local_tag));
  if (flow_bits)
    l.b.update(local_flow, l.pick(local_load, r_desc_flow, local_flow));
  if (has_shape)
    l.b.update(local_shape, l.pick(local_load, r_desc_shape, local_shape));
  if (cursor_bits) {
    const auto loc_next_cur = advance_cursor(l, local_cursor, local_size, local_shape, sizes);
    l.b.update(local_cursor, l.pick(local_load, l.pick(loc_takeover_nat, cur_cursor, r_desc_cursor),
                                    l.pick(local_step, loc_next_cur, local_cursor)));
  }

  // Update per-key active native read progress.
  if (use_keyed_progress) {
    for (unsigned j = 0; j < r_num_prog_keys; ++j) {
      const auto prog_hit = l.both(receive, ilv && target_id_bits ? l.eq(prog_key, j) : one);
      const auto loc_clr =
          timeout ? l.every(std::array{l.either(local_load, r_silent_pick), r_desc_is_nat,
                                       ilv && target_id_bits ? l.eq(r_desc_key, j) : one})
                  : zero;
      l.b.update(key_in_prog[j], timeout
                                     ? l.pick(prog_hit, l.inv(exp_native_tail),
                                              l.pick(loc_clr, zero, key_in_prog[j]))
                                     : l.pick(prog_hit, l.inv(exp_native_tail), key_in_prog[j]));
      l.b.update(key_left[j], l.pick(prog_hit, r_next_left, key_left[j]));
      if (cursor_bits)
        l.b.update(key_cursor[j], l.pick(prog_hit, r_next_cursor, key_cursor[j]));
    }
  }

  // ---------------- 14. Update exclusive network monitor ----------------
  if (network) {
    const auto r_region = monitor->region(localized(r.at("address")), r.at("length"), r.at("size"));
    const auto w_mon_addr = merge_net_orig && w_addr_bits ? w_orig_addr : w.at("address");
    const auto w_mon_len = merge_net_orig && w_addr_bits ? w_in.at("length") : w.at("length");
    const auto w_mon_size = merge_net_orig && w_addr_bits ? w_in.at("size") : w.at("size");
    const auto w_mon_burst = merge_net_orig && w_addr_bits ? w_in.at("burst") : w.at("burst");
    const auto w_incoming =
        packet_range(l, localized(w_mon_addr), w_mon_len, w_mon_size, w_mon_burst);
    const auto reaching = l.both(w_head, l.both(l.inv(w_seen_reject), l.inv(w_failing)));
    const auto r_excl_evt = l.bind("r.exclusive_read", l.both(take_r, r.at("lock")));
    const auto w_excl_clr = l.bind("w.exclusive_clear", reaching);
    auto contaminated = l.both(reaching, monitor->overlaps(w_incoming, r_region));
    const auto aw_held = l.both(wb, l.inv(l.either(w_reject, w_excl)));
    const auto aw_rng = packet_range(l, localized(expand_address(aw_w_addr, w_addr_bits)),
                                     aw_net_len, aw_net_size, aw_net_burst);
    contaminated = l.either(contaminated, l.both(aw_held, monitor->overlaps(aw_rng, r_region)));
    for (unsigned k = 0; k < w_cap; ++k) {
      const auto &row = w_table[k];
      const auto slot_held = l.both(row.w_nat, l.inv(row.w_excl_fail));
      const auto rng = packet_range(l, localized(expand_address(row.w_addr, w_addr_bits)),
                                    row.w_length, row.w_size, row.w_burst);
      contaminated = l.either(contaminated, l.both(slot_held, monitor->overlaps(rng, r_region)));
    }
    const auto record = l.both(r_excl_evt, l.inv(l.bind("r.exclusive_contaminated", contaminated)));
    monitor->update(record, monitor->key(r), r_region, w_excl_clr, w_incoming);
  }

  // ---------------- 15. Update Order Queue(s), Row Table(s) & Verification Probes ----------------
  const auto r_ins_dec = decode_one_hot_factored(l, r_insert_pos, r_cap, take_r);
  const auto w_ins_dec = decode_one_hot_factored(l, w_insert_pos, w_cap, w_push);
  const auto r_done_ge = thermometer_ge(l, read_done_pos, r_cap);
  const auto b_loc_ge = thermometer_ge(l, b_loc_pos, w_cap);
  const auto b_net_ge = prefix_or_ge(l, b_match_pos_vec);
  std::vector<ValueId> w_done_ge(w_cap);
  for (unsigned q = 0; q < w_cap; ++q)
    w_done_ge[q] = l.pick(b_use_loc_ret, b_loc_ge[q], b_net_ge[q]);
  const bool need_b_ret_dec = owned || network || report_only;
  const auto b_ret_row_dec = need_b_ret_dec
                                 ? decode_one_hot_factored(l, b_tree_idx, w_cap, b_retire_row_evt)
                                 : std::vector<ValueId>(w_cap, zero);
  const auto recv_tail_to_h = !p.write_only ? l.both(receive_tail, l.inv(direct_bypass_pop)) : zero;
  std::vector<ValueId> loc_take_pos(r_cap, zero);
  for (unsigned pos = 0; pos < lo_lim; ++pos)
    loc_take_pos[pos] = l.both(local_load, local_pick_pos_4[pos]);

  if (shared_pool) {
    std::vector<ValueId> tag_post(total_cap);
    for (unsigned pos = 0; pos < total_cap; ++pos) {
      const unsigned q = total_cap - 1U - pos;
      const auto w_prom = l.both(b_retire_row_evt, w_promote_head[q]);
      tag_post[pos] = l.pick(loc_take_pos[pos], l.num(2, kOrdLocAct),
                             l.pick(w_prom, l.either(r_ord[pos].tag, l.num(2, 2)), r_ord[pos].tag));
    }
    for (unsigned pos = 0; pos < total_cap; ++pos) {
      const unsigned q = total_cap - 1U - pos;
      const auto r_shift = pos + 1 < total_cap
                               ? l.both(l.both(r_slot_live[pos + 1], r_done_ge[pos]), read_done)
                               : zero;
      const auto w_shift =
          pos > 0 ? l.both(l.both(w_ord_valid[q + 1], w_done_ge[q]), b_retire_row_evt) : zero;
      auto next_row = r_ord[pos].row;
      auto next_tag = tag_post[pos];
      auto next_key = r_ord_has_key ? r_ord[pos].key : zero;
      if (pos > 0) {
        next_row = l.pick(w_shift, r_ord[pos - 1].row, next_row);
        next_tag = l.pick(w_shift, tag_post[pos - 1], next_tag);
        if (r_ord_has_key)
          next_key = l.pick(w_shift, r_ord[pos - 1].key, next_key);
      }
      if (pos + 1 < total_cap) {
        next_row = l.pick(r_shift, r_ord[pos + 1].row, next_row);
        next_tag = l.pick(r_shift, tag_post[pos + 1], next_tag);
        if (r_ord_has_key)
          next_key = l.pick(r_shift, r_ord[pos + 1].key, next_key);
      }
      next_row = l.pick(w_ins_dec[q], aw_row, next_row);
      next_tag = l.pick(w_ins_dec[q], w_admit_ord_tag, next_tag);
      if (r_ord_has_key)
        next_key = l.pick(w_ins_dec[q], aw_key, next_key);
      const auto base_next_tag = l.pick(r_ins_dec[pos], r_admit_ord_tag, next_tag);
      const auto no_ins = l.both(l.inv(r_ins_dec[pos]), l.inv(w_ins_dec[q]));
      const auto hold_nat = l.every(
          std::array{no_ins, l.inv(w_shift), l.inv(loc_take_pos[pos]), native_pick_pos[pos]});
      const auto shifted_nat_pick = pos + 1 < total_cap
                                        ? l.pick(r_shift,
                                                 l.both(no_ins, l.both(l.inv(loc_take_pos[pos + 1]),
                                                                       native_pick_pos[pos + 1])),
                                                 hold_nat)
                                        : hold_nat;
      l.b.update(r_ord[pos].row, l.pick(r_ins_dec[pos], r_alloc_idx, next_row));
      l.b.update(r_ord[pos].tag, l.pick(l.both(recv_tail_to_h, shifted_nat_pick), l.num(2, kOrdInH),
                                        base_next_tag));
      if (r_ord_has_key)
        l.b.update(r_ord[pos].key, l.pick(r_ins_dec[pos], r_req_key, next_key));
    }
  } else {
    std::vector<ValueId> r_tag_post(r_cap), w_tag_post(w_cap);
    for (unsigned pos = 0; pos < r_cap; ++pos)
      r_tag_post[pos] = l.pick(loc_take_pos[pos], l.num(2, kOrdLocAct), r_ord[pos].tag);
    for (unsigned pos = 0; pos < r_cap; ++pos) {
      const auto r_shift =
          pos + 1 < r_cap ? l.both(l.both(r_slot_live[pos + 1], r_done_ge[pos]), read_done) : zero;
      auto next_row = r_ord[pos].row;
      auto next_tag = r_tag_post[pos];
      auto next_key = r_ord_has_key ? r_ord[pos].key : zero;
      if (pos + 1 < r_cap) {
        next_row = l.pick(r_shift, r_ord[pos + 1].row, next_row);
        next_tag = l.pick(r_shift, r_tag_post[pos + 1], next_tag);
        if (r_ord_has_key)
          next_key = l.pick(r_shift, r_ord[pos + 1].key, next_key);
      }
      const auto base_next_tag = l.pick(r_ins_dec[pos], r_admit_ord_tag, next_tag);
      const auto no_ins = l.inv(r_ins_dec[pos]);
      const auto hold_nat = l.both(no_ins, l.both(l.inv(loc_take_pos[pos]), native_pick_pos[pos]));
      const auto shifted_nat_pick = pos + 1 < r_cap
                                        ? l.pick(r_shift,
                                                 l.both(no_ins, l.both(l.inv(loc_take_pos[pos + 1]),
                                                                       native_pick_pos[pos + 1])),
                                                 hold_nat)
                                        : hold_nat;
      l.b.update(r_ord[pos].row, l.pick(r_ins_dec[pos], r_alloc_idx, next_row));
      l.b.update(r_ord[pos].tag, l.pick(l.both(recv_tail_to_h, shifted_nat_pick), l.num(2, kOrdInH),
                                        base_next_tag));
      if (r_ord_has_key)
        l.b.update(r_ord[pos].key, l.pick(r_ins_dec[pos], r_req_key, next_key));
    }
    for (unsigned q = 0; q < w_cap; ++q) {
      const auto w_prom = l.both(b_retire_row_evt, w_promote_head[q]);
      w_tag_post[q] = l.pick(w_prom, l.either(w_ord[q].tag, l.num(2, 2)), w_ord[q].tag);
    }
    for (unsigned q = 0; q < w_cap; ++q) {
      auto next_row = w_ord[q].row;
      auto next_tag = w_tag_post[q];
      auto next_key = target_id_bits ? w_ord[q].key : zero;
      if (q + 1 < w_cap) {
        const auto w_shift = l.both(l.both(w_ord_valid[q + 1], w_done_ge[q]), b_retire_row_evt);
        next_row = l.pick(w_shift, w_ord[q + 1].row, next_row);
        next_tag = l.pick(w_shift, w_tag_post[q + 1], next_tag);
        if (target_id_bits)
          next_key = l.pick(w_shift, w_ord[q + 1].key, next_key);
      }
      l.b.update(w_ord[q].row, l.pick(w_ins_dec[q], aw_row, next_row));
      l.b.update(w_ord[q].tag, l.pick(w_ins_dec[q], w_admit_ord_tag, next_tag));
      if (target_id_bits)
        l.b.update(w_ord[q].key, l.pick(w_ins_dec[q], aw_key, next_key));
    }
  }

  const auto r_req_shape =
      has_shape
          ? (row_burst_only ? r.at("burst") : encode_burst_shape(l, r.at("burst"), r.at("length")))
          : zero;
  const auto w_arm_dec = decode_one_hot_factored(l, aw_row, w_cap, w_push);
  const auto r_free_dec = decode_one_hot_factored(l, read_release_row, r_cap, read_release);
  const auto w_free_dec = decode_one_hot_factored(l, write_release_row, w_cap,
                                                  l.both(write_release, write_release_has_row));
  const bool need_nat_prog = !p.write_only && (!use_keyed_progress || has_ruser);
  const auto nat_prog_dec = need_nat_prog ? decode_one_hot_factored(l, r_tree_idx, r_cap, receive)
                                          : std::vector<ValueId>(r_cap, zero);

  if (shared_pool) {
    // On shared-request pools (!p.separate), take_r and take_w_row are globally mutually exclusive
    // and share alloc_r_mask: pre-mux constant burst header metadata once instead of per row.
    const bool share_meta_bus = !p.separate;
    const auto take_any_row = share_meta_bus ? l.either(take_r, take_w_row) : zero;
    const auto meta_id_in =
        share_meta_bus && p.id_bits && !id_in_key ? l.pick(take_r, r.at("id"), w.at("id")) : zero;
    const auto meta_src_in = share_meta_bus && stored_source_bits
                                 ? l.pick(take_r, r.at("source"), w.at("source"))
                                 : zero;
    const auto meta_tag_in =
        share_meta_bus && p.tag_bits ? l.pick(take_r, r.at("tag"), w.at("tag")) : zero;
    const auto meta_lock_in = share_meta_bus && (passthrough || network)
                                  ? l.pick(take_r, r.at("lock"), w.at("lock"))
                                  : zero;
    for (unsigned k = 0; k < total_cap; ++k) {
      const auto &row = r_rows[k];
      const auto tr = l.both(take_r, alloc_r_mask[k]);
      const auto tw = l.both(take_w_row, alloc_w_mask[k]);
      const auto load_meta = share_meta_bus ? l.both(take_any_row, alloc_r_mask[k]) : zero;
      const auto admit_any = share_meta_bus ? load_meta : l.either(tr, tw);
      const auto w_arm = w_arm_dec[k];
      const auto nat_prog = nat_prog_dec[k];
      const auto w_ret_hold =
          owned || network ? l.both(l.either(b_net_fire, b_local_fire), b_ret_row_dec[k]) : zero;
      const auto w_ret_sil = report_only ? l.both(wsilent, b_ret_row_dec[k]) : zero;
      const auto free_evt = l.either(r_free_dec[k], w_free_dec[k]);
      const auto clear_evt = report_only ? l.either(w_ret_sil, free_evt) : free_evt;
      l.b.update(row.occupied, l.pick(admit_any, one, l.pick(clear_evt, zero, row.occupied)));
      if (owned || network)
        l.b.update(row.is_read, share_meta_bus ? l.pick(load_meta, take_r, row.is_read)
                                               : l.pick(tr, one, l.pick(tw, zero, row.is_read)));
      if (store_is_miss)
        l.b.update(row.is_miss, l.pick(tr, r_missed, row.is_miss));
      if (owned)
        l.b.update(row.w_armed,
                   l.pick(w_arm, one, l.pick(l.either(w_ret_hold, w_ret_sil), zero, row.w_armed)));
      if (network)
        l.b.update(row.w_nat, l.pick(w_arm, l.inv(w_reject),
                                     l.pick(l.either(w_ret_hold, w_ret_sil), zero, row.w_nat)));

      // Constant burst header metadata: 2-way enable when !p.separate, 3-way when p.separate.
      if (p.fused_merge)
        l.b.update(row.merge, l.pick(tr, r_req_merge, row.merge));
      if (has_read_cmo)
        l.b.update(row.dataless, l.pick(tr, r_req_dataless, row.dataless));
      if (p.id_bits && !id_in_key)
        l.b.update(row.id, share_meta_bus
                               ? l.pick(load_meta, meta_id_in, row.id)
                               : l.pick(tr, r.at("id"), l.pick(w_arm, aw_id_reg, row.id)));
      if (stored_source_bits)
        l.b.update(row.source, share_meta_bus ? l.pick(load_meta, meta_src_in, row.source)
                                              : l.pick(tr, r.at("source"),
                                                       l.pick(w_arm, aw_src_reg, row.source)));
      if (p.tag_bits)
        l.b.update(row.tag, share_meta_bus
                                ? l.pick(load_meta, meta_tag_in, row.tag)
                                : l.pick(tr, r.at("tag"), l.pick(w_arm, aw_tag_reg, row.tag)));
      if (passthrough || network)
        l.b.update(row.lock, share_meta_bus
                                 ? l.pick(load_meta, meta_lock_in, row.lock)
                                 : l.pick(tr, r.at("lock"), l.pick(w_arm, aw_lock, row.lock)));
      if (need_sep_w_code) {
        l.b.update(row.w_bad, l.pick(w_arm, w_bad_now, row.w_bad));
        l.b.update(row.w_code, l.pick(w_arm, w_local_code, row.w_code));
        l.b.update(row.size, l.pick(tr, r.at("size"),
                                    network ? l.pick(w_arm, aw_net_size, row.size) : row.size));
      } else {
        const auto w_packed = l.b.concat(w_bad_now, w_local_code);
        l.b.update(row.size, l.pick(tr, r.at("size"), l.pick(w_arm, w_packed, row.size)));
      }
      if (w_addr_bits)
        l.b.update(row.w_addr, l.pick(w_arm, aw_w_addr, row.w_addr));
      if (use_keyed_progress) {
        l.b.update(row.left, l.pick(tr, r.at("length"),
                                    network ? l.pick(w_arm, aw_net_len, row.left) : row.left));
        if (network)
          l.b.update(row.w_excl_fail, l.pick(w_arm, w_excl, row.w_excl_fail));
      } else {
        l.b.update(row.left, l.pick(tr, r.at("length"),
                                    network ? l.pick(w_arm, aw_net_len,
                                                     l.pick(nat_prog, r_next_left, row.left))
                                            : l.pick(nat_prog, r_next_left, row.left)));
        l.b.update(row.first,
                   l.pick(tr, one,
                          network ? l.pick(w_arm, w_excl, l.pick(nat_prog, zero, row.first))
                                  : l.pick(nat_prog, zero, row.first)));
      }
      if (has_shape) {
        const auto w_sh =
            network ? (row_burst_only ? aw_net_burst : l.zext(aw_net_burst, 3)) : row.shape;
        l.b.update(row.shape,
                   l.pick(tr, r_req_shape, network ? l.pick(w_arm, w_sh, row.shape) : row.shape));
      } else if (network) {
        l.b.update(row.w_burst, l.pick(w_arm, aw_net_burst, row.w_burst));
      }
      if (cursor_bits)
        l.b.update(row.cursor, use_keyed_progress
                                   ? l.pick(tr, l.fit(raw_ra, cursor_bits), row.cursor)
                                   : l.pick(tr, l.fit(raw_ra, cursor_bits),
                                            l.pick(nat_prog, r_next_cursor, row.cursor)));
      if (has_ruser && !p.write_only)
        l.b.update(row.user_head, l.pick(l.both(nat_prog, cur_first), r_user_in, row.user_head));
    }
  } else {
    // Split read rows (0..r_cap-1).
    for (unsigned k = 0; k < r_cap; ++k) {
      const auto &row = r_rows[k];
      const auto tr = l.both(take_r, alloc_r_mask[k]);
      const auto nat_prog = nat_prog_dec[k];
      l.b.update(row.occupied, l.pick(tr, one, l.pick(r_free_dec[k], zero, row.occupied)));
      if (store_is_miss)
        l.b.update(row.is_miss, l.pick(tr, r_missed, row.is_miss));
      if (p.fused_merge)
        l.b.update(row.merge, l.pick(tr, r_req_merge, row.merge));
      if (has_read_cmo)
        l.b.update(row.dataless, l.pick(tr, r_req_dataless, row.dataless));
      if (p.id_bits && !id_in_key)
        l.b.update(row.id, l.pick(tr, r.at("id"), row.id));
      if (stored_source_bits)
        l.b.update(row.source, l.pick(tr, r.at("source"), row.source));
      if (p.tag_bits)
        l.b.update(row.tag, l.pick(tr, r.at("tag"), row.tag));
      if (passthrough || network)
        l.b.update(row.lock, l.pick(tr, r.at("lock"), row.lock));
      l.b.update(row.size, l.pick(tr, r.at("size"), row.size));
      if (use_keyed_progress) {
        l.b.update(row.left, l.pick(tr, r.at("length"), row.left));
      } else {
        l.b.update(row.left, l.pick(tr, r.at("length"), l.pick(nat_prog, r_next_left, row.left)));
        l.b.update(row.first, l.pick(tr, one, l.pick(nat_prog, zero, row.first)));
      }
      if (has_shape)
        l.b.update(row.shape, l.pick(tr, r_req_shape, row.shape));
      if (cursor_bits)
        l.b.update(row.cursor, use_keyed_progress
                                   ? l.pick(tr, l.fit(raw_ra, cursor_bits), row.cursor)
                                   : l.pick(tr, l.fit(raw_ra, cursor_bits),
                                            l.pick(nat_prog, r_next_cursor, row.cursor)));
      if (has_ruser && !p.write_only)
        l.b.update(row.user_head, l.pick(l.both(nat_prog, cur_first), r_user_in, row.user_head));
    }
    // Split write rows (0..w_cap-1).
    for (unsigned k = 0; k < w_cap; ++k) {
      const auto &row = w_rows[k];
      const auto tw = l.both(take_w_row, alloc_w_mask[k]);
      const auto w_arm = w_arm_dec[k];
      const auto w_ret_hold =
          owned || network ? l.both(l.either(b_net_fire, b_local_fire), b_ret_row_dec[k]) : zero;
      const auto w_ret_sil = report_only ? l.both(wsilent, b_ret_row_dec[k]) : zero;
      const auto clear_evt = report_only ? l.either(w_ret_sil, w_free_dec[k]) : w_free_dec[k];
      l.b.update(row.occupied, l.pick(tw, one, l.pick(clear_evt, zero, row.occupied)));
      if (owned)
        l.b.update(row.w_armed,
                   l.pick(w_arm, one, l.pick(l.either(w_ret_hold, w_ret_sil), zero, row.w_armed)));
      if (network)
        l.b.update(row.w_nat, l.pick(w_arm, l.inv(w_reject),
                                     l.pick(l.either(w_ret_hold, w_ret_sil), zero, row.w_nat)));
      l.b.update(row.w_bad, l.pick(w_arm, w_bad_now, row.w_bad));
      l.b.update(row.w_code, l.pick(w_arm, w_local_code, row.w_code));
      if (p.id_bits && !id_in_key)
        l.b.update(row.id, l.pick(w_arm, aw_id_reg, row.id));
      if (stored_source_bits)
        l.b.update(row.source, l.pick(w_arm, aw_src_reg, row.source));
      if (p.tag_bits)
        l.b.update(row.tag, l.pick(w_arm, aw_tag_reg, row.tag));
      if (passthrough || network)
        l.b.update(row.lock, l.pick(w_arm, aw_lock, row.lock));
      if (network) {
        l.b.update(row.w_excl_fail, l.pick(w_arm, w_excl, row.w_excl_fail));
        l.b.update(row.w_size, l.pick(w_arm, aw_net_size, row.w_size));
        l.b.update(row.w_length, l.pick(w_arm, aw_net_len, row.w_length));
        l.b.update(row.w_burst, l.pick(w_arm, aw_net_burst, row.w_burst));
      }
      if (w_addr_bits)
        l.b.update(row.w_addr, l.pick(w_arm, aw_w_addr, row.w_addr));
    }
  }

  // Observed-only verification probes (`canonicalize()` keeps them out of emitted hardware).
  if (p.monitor_capacity) {
    l.bind("sva/r.ord_admit_row", r_alloc_idx);
    l.bind("sva/r.ord_admit_is_local", r_reject_eff);
    l.bind("sva/r.ord_retire_row", read_done_row);
    l.bind("sva/r.ord_local_load", local_load);
    l.bind("sva/r.ord_local_row", r_tree_idx);
    l.bind("sva/w.ord_admit_row", aw_row);
    l.bind("sva/w.ord_admit_key", aw_key);
    l.bind("sva/w.ord_admit_is_local", w_reject);
    l.bind("sva/w.ord_retire", b_retire_row_evt);
    l.bind("sva/w.ord_retire_row", b_tree_idx);
  }
  if (!p.write_only)
    l.bind("r.ar_row",
           r_cap == 1 ? l.num(r_index_bits, 0) : select_one_hot(l, r_ord_rows, ar_pos_dec));
  if (!p.write_only && !ilv)
    l.bind("r.lock_row",
           r_cap == 1 ? l.num(r_index_bits, 0) : select_one_hot(l, r_ord_rows, locked_pos_dec));
  l.bind("w.tail_slot",
         w_cap == 1 ? l.num(w_index_bits, 0) : select_one_hot(l, w_ord_rows, w_tail_pos_dec));
  std::vector<ValueId> r_ord_tags(r_cap), w_ord_tags(w_cap);
  for (unsigned pos = 0; pos < r_cap; ++pos)
    r_ord_tags[pos] = r_ord[pos].tag;
  for (unsigned q = 0; q < w_cap; ++q)
    w_ord_tags[q] = w_ord_at(q).tag;
  const unsigned r_probe_aw = shared_pool ? shared_ahead_bits : r_ahead_bits;
  const unsigned w_probe_aw = shared_pool ? shared_ahead_bits : w_ahead_bits;
  auto write_row_probe = [&](unsigned k, ValueId w_code_v) {
    std::vector<ValueId> w_in_mask(w_cap);
    for (unsigned q = 0; q < w_cap; ++q)
      w_in_mask[q] = l.both(w_ord_valid[q], l.eq(w_ord_rows[q], k));
    const auto in_w = l.any(w_in_mask);
    const auto w_pos = one_hot_index(l, w_in_mask, w_index_bits);
    const auto w_tag = select_one_hot(l, w_ord_tags, w_in_mask);
    const auto w_key = target_id_bits ? select_one_hot(l, w_ord_keys, w_in_mask) : zero;
    std::vector<ValueId> older_same(w_cap);
    for (unsigned q = 0; q < w_cap; ++q)
      older_same[q] = l.every(std::array{w_ord_valid[q], l.below(l.num(w_index_bits, q), w_pos),
                                         target_id_bits ? l.same(w_ord_keys[q], w_key) : one});
    const auto w_ahead = popcount(l, older_same, w_probe_aw);
    const auto w_loc_st =
        windowed ? l.pick(l.eq(w_code_v, 1), l.num(3, kRowLocalMiss), l.num(3, kRowLocalErr))
                 : l.num(3, kRowLocalErr);
    const auto w_wait =
        l.either(l.both(wb, l.eq(aw_row, k)), l.both(head_in, l.eq(w_admit_row, k)));
    const auto w_live_st =
        l.pick(in_w, l.pick(l.b.slice(w_tag, 0, 1), w_loc_st, l.num(3, kRowNative)),
               l.pick(w_wait, l.num(3, kRowWriteWait), l.num(3, kRowOrdered)));
    return std::tuple{in_w, w_live_st, w_ahead, w_key};
  };
  for (unsigned k = 0; k < r_cap; ++k) {
    const auto at = "r.row" + std::to_string(k) + ".";
    const auto &row = r_rows[k];
    std::vector<ValueId> r_in_mask(r_cap);
    for (unsigned pos = 0; pos < r_cap; ++pos)
      r_in_mask[pos] = l.both(r_slot_live[pos], l.eq(r_ord_rows[pos], k));
    const auto in_r = l.any(r_in_mask);
    const auto r_pos = one_hot_index(l, r_in_mask, r_probe_aw);
    const auto r_tag = select_one_hot(l, r_ord_tags, r_in_mask);
    const auto r_key = r_ord_has_key ? select_one_hot(l, r_ord_keys, r_in_mask) : zero;
    const auto r_loc_st = store_is_miss
                              ? l.pick(row.is_miss, l.num(3, kRowLocalMiss), l.num(3, kRowLocalErr))
                              : (windowed ? l.num(3, kRowLocalMiss) : l.num(3, kRowLocalErr));
    const auto r_live_st = l.pick(l.eq(r_tag, kOrdLocAct), l.num(3, kRowLocalActive),
                                  l.pick(l.eq(r_tag, kOrdLocWait), r_loc_st, l.num(3, kRowNative)));
    if (shared_pool) {
      const auto w_code_v = need_sep_w_code ? row.w_code : l.b.slice(row.size, 0, 2);
      const auto [in_w, w_live_st, w_ahead, w_key] = write_row_probe(k, w_code_v);
      (void)in_w;
      const auto live_st = l.pick(in_r, r_live_st, w_live_st);
      l.bind(at + "state", l.pick(row.occupied, live_st, l.num(3, kRowFree)));
      if (!(owned || network))
        l.bind(at + "is_read", l.either(in_r, r_free_dec[k]));
      l.bind(at + "ahead", l.pick(in_r, r_pos, w_ahead));
      if (p.id_bits && id_in_key)
        l.bind(at + "id", l.b.slice(l.pick(in_r, r_key, w_key), key_idx_w, p.id_bits));
    } else {
      l.bind(at + "state", l.pick(row.occupied, l.pick(in_r, r_live_st, l.num(3, kRowOrdered)),
                                  l.num(3, kRowFree)));
      l.bind(at + "ahead", r_pos);
      if (p.id_bits && id_in_key)
        l.bind(at + "id",
               l.pick(in_r, l.b.slice(r_key, key_idx_w, p.id_bits), l.num(p.id_bits, 0)));
    }
  }
  if (!shared_pool) {
    for (unsigned k = 0; k < w_cap; ++k) {
      const auto at = "w.row" + std::to_string(k) + ".";
      const auto &row = w_rows[k];
      const auto [in_w, w_live_st, w_ahead, w_key] = write_row_probe(k, row.w_code);
      l.bind(at + "state", l.pick(row.occupied, w_live_st, l.num(3, kRowFree)));
      l.bind(at + "ahead", w_ahead);
      if (p.id_bits && id_in_key)
        l.bind(at + "id",
               l.pick(in_w, l.b.slice(w_key, key_idx_w, p.id_bits), l.num(p.id_bits, 0)));
    }
  }

  // ---------------- 16. Update pool counts & delayed release ----------------
  l.b.update(read_release, read_done);
  l.b.update(read_release_row, l.pick(read_done, read_done_row, read_release_row));
  l.b.update(write_release, b_pop);
  l.b.update(write_release_row, l.pick(b_pop, bhold_row, write_release_row));
  l.b.update(write_release_has_row, l.pick(b_pop, bhold_has_row, write_release_has_row));

  const auto w_in_evt = p.admitted ? hint_w_admit : w_admit;
  const auto r_in_evt = p.admitted ? hint_r_admit : take_r;
  if (shared_pool) {
    if (p.separate)
      l.b.update(write_turn, l.pick(w_admit, zero, l.pick(take_r, one, write_turn)));
    const auto pin = l.plus(l.fit(w_in_evt, pool_bits), l.fit(r_in_evt, pool_bits));
    auto pout = l.plus(l.fit(write_release, pool_bits), l.fit(read_release, pool_bits));
    if (report_only)
      pout = l.plus(pout, l.fit(wsilent, pool_bits));
    const auto next_pool_count = l.minus(l.plus(pool_count, pin), pout);
    l.b.update(pool_count, next_pool_count);
    l.b.update(pool_full, l.eq(next_pool_count, total_cap));
    if (total_cap >= 2)
      l.b.update(pool_nearly_full,
                 l.inv(l.below(next_pool_count, l.num(pool_bits, total_cap - 1))));
  } else {
    const auto next_pool_r = l.pick(l.same(r_in_evt, read_release), pool_r_count,
                                    l.pick(r_in_evt, l.inc(pool_r_count), l.dec(pool_r_count)));
    l.b.update(pool_r_count, next_pool_r);
    l.b.update(pool_r_full, l.eq(next_pool_r, r_cap));
    const auto w_out =
        report_only ? l.plus(l.fit(write_release, w_count_bits), l.fit(wsilent, w_count_bits))
                    : l.fit(write_release, w_count_bits);
    const auto next_pool_w = l.minus(l.plus(pool_w_count, l.fit(w_in_evt, w_count_bits)), w_out);
    l.b.update(pool_w_count, next_pool_w);
    l.b.update(pool_w_full, l.eq(next_pool_w, w_cap));
  }

  // ---------------- 17. Watchdog ----------------
  if (timeout) {
    const auto aw_wait = !p.read_only ? l.both(active(aw_valid_active), l.inv(aw_fire)) : zero;
    const auto w_wait = !p.read_only ? l.both(wvalid_active, l.inv(w_fire)) : zero;
    const auto ar_wait = !p.write_only ? l.both(active(ar_valid_active), l.inv(ar_fire)) : zero;
    const auto b_owed = !p.read_only ? l.bind("timeout.b_owed", l.any(w_owed_vec)) : zero;
    const auto b_wait_room = l.both(bhold_room, l.inv(any_local_b));
    const auto b_wait =
        !p.read_only ? l.both(b_wait_room, l.both(b_owed, l.inv(b_net_fire))) : zero;
    const auto b_valid_owned = !p.read_only ? l.both(target_bvalid, b_pool_owned) : zero;
    const auto b_blocked =
        !p.read_only ? l.both(l.both(b_valid_owned, b_owed), l.inv(bready_active)) : zero;
    // Active R watchdog: r_wait and r_blocked track valid_owned_r only.
    const auto r_credit =
        !p.write_only
            ? l.every(std::array{l.inv(buf_full), l.inv(local_load_req), l.inv(r_unoffered)})
            : zero;
    const auto r_wait =
        !p.write_only ? l.both(l.both(r_owed_nz, r_credit), l.inv(valid_owned_r)) : zero;
    const auto r_blocked =
        !p.write_only ? l.both(l.both(r_owed_nz, valid_owned_r), l.inv(r_credit)) : zero;
    l.axi_watchdog(failed, timeout, {aw_wait, w_wait, ar_wait, b_wait, r_wait},
                   l.either(b_blocked, r_blocked));
    out("status", "timed_out", failed);
  }
}

} // namespace

Result<NodeHardware> lower_axi4_compact_outlet(const Axi4OutletProfile &profile,
                                               unsigned address_bits, unsigned sizes) {
  CompactOutletLowering engine(profile, address_bits, sizes);
  engine.build();
  return engine.finish();
}

std::pair<unsigned, unsigned> axi4_compact_outlet_outstanding_bits(const Axi4OutletProfile &p) {
  const bool shared_pool = !p.capacity_split.has_value();
  const unsigned total_cap = p.max_outstanding;
  const unsigned r_cap = shared_pool ? total_cap : p.capacity_split->reads;
  const unsigned w_cap = shared_pool ? total_cap : p.capacity_split->writes;
  const bool network = p.exclusive_target.mode == ExclusiveAccess::Network;
  const bool passthrough = p.exclusive_target.mode == ExclusiveAccess::Target;
  const bool owned = passthrough && !p.exclusive_target.id_flags.empty();
  const unsigned target_id_bits = axi4_outlet_id_bits(p);
  const unsigned flow_bits = static_cast<unsigned>(std::bit_width(p.flows - 1));
  const unsigned q_bits = extra_key_bits(p);
  const bool pooled = p.pooled_id_bits > 0 && target_id_bits > 0;
  const bool has_shape = keeps_burst_shape(p);
  const bool has_ruser = p.response_user_bits > 0 && p.response_user_port_bits > 0;
  const bool has_buser = has_ruser;
  const bool has_btrace = p.carry_groups && p.byte_groups.trace && p.data_ports.trace;
  const unsigned axi_len_bits = p.axi_len_bits.value_or(p.packet_len_bits);
  const unsigned phys_id_bits = p.pooled_id_bits ? p.pooled_id_bits : target_id_bits;
  const unsigned bytes = p.data_bits / 8;
  const unsigned t_word = std::bit_width(bytes) - 1;
  const unsigned cursor_bits =
      p.fused_merge ? std::max(p.read_cursor_bits, t_word) : p.read_cursor_bits;
  const unsigned stored_source_bits =
      (p.constant_source && p.source_bits > 0 && p.id_sources.size() == 1) ? 0U : p.source_bits;
  const unsigned groups = p.carry_groups ? bytes * p.data_user_bits_per_byte : 0U;
  const bool use_keyed_progress = uses_keyed_progress(p, r_cap, target_id_bits);
  const unsigned r_num_keys =
      use_keyed_progress ? (p.interleave ? (1U << target_id_bits) : 1U) : 0U;

  // Read row payload bits (shared rows live on read side; .tag and .dataless count as control;
  // order-queue keys store logical IDs/flows in payload just like ID-pool keys).
  const bool id_in_key = elides_row_id(p, target_id_bits, flow_bits, q_bits);
  const bool r_ord_has_key =
      target_id_bits > 0 && (!p.write_only || shared_pool || id_in_key || flow_bits > 0);
  const unsigned r_shape_bits = has_shape ? (use_keyed_progress ? 2U : 3U) : 0U;
  unsigned r_row_bits = (id_in_key ? 0U : p.id_bits) + stored_source_bits + 3 + p.packet_len_bits +
                        r_shape_bits + cursor_bits +
                        (has_ruser && !p.write_only ? p.response_user_bits : 0U);
  if (shared_pool) {
    if (network || p.result_bits > 2)
      r_row_bits += p.result_bits;
    r_row_bits += p.write_address_bits;
    if (network && !has_shape)
      r_row_bits += 2U;
  }
  unsigned read_bits = r_cap * r_row_bits + (r_ord_has_key ? r_cap * target_id_bits : 0U);
  read_bits += r_num_keys * (p.packet_len_bits + cursor_bits);
  if (!p.write_only) {
    // AR head payload.
    read_bits += p.address_bits + axi_len_bits + 3 + 2 + 4 + 3 + target_id_bits +
                 (p.region_port ? 4U : 0U) + (!p.axqos_levels.empty() ? 4U : 0U) +
                 static_cast<unsigned>(p.user.size()) + (p.axi5_ports.read_snoop ? 4U : 0U) +
                 (p.axi5_ports.domain ? 2U : 0U);
    // 2-slot shared R buffer H[0..1] payload.
    const unsigned h_slot = p.data_bits + groups + (has_ruser ? p.response_user_bits : 0U) +
                            p.result_bits + p.id_bits + stored_source_bits + flow_bits + q_bits +
                            3 + (p.fused_merge || p.response_run_bits > 0 ? 3U : 0U) + cursor_bits +
                            (p.fused_merge ? t_word + p.packet_len_bits : 0U);
    read_bits += 2 * h_slot;
    if (pooled)
      read_bits += axi4_target_id_payload_bits(p.pooled_id_bits, r_cap, target_id_bits);
  }
  // local_active payload.
  read_bits += p.packet_len_bits + 3 + p.result_bits + p.id_bits + stored_source_bits + flow_bits +
               cursor_bits + (has_shape ? 3U : 0U);

  // Write side payload bits.
  unsigned write_bits = 0U;
  if (!shared_pool) {
    const unsigned w_row_bits = p.result_bits + (id_in_key ? 0U : p.id_bits) + stored_source_bits +
                                p.write_address_bits + (network ? 3U + p.packet_len_bits + 2U : 0U);
    write_bits += w_cap * w_row_bits + w_cap * target_id_bits;
  }
  // Fused write beat gatherer payload (shares w.data/w.strobes; holds only shifted WRAP word).
  if (p.fused_merge && !p.read_only) {
    const unsigned full_ab =
        p.transport_address_bits ? p.transport_address_bits : std::max(32U, p.address_bits);
    const unsigned req_ab = (p.arrival.keep && p.arrival.keep < full_ab) ? p.arrival.keep : full_ab;
    write_bits += p.packet_len_bits + 3U + req_ab + 2U + (req_ab - t_word) + p.data_bits + bytes +
                  (p.carry_groups ? groups : 0U) + p.level_bits + p.write_address_bits;
  }
  // AW head + W forward stage payload.
  if (!p.read_only) {
    write_bits += p.address_bits + axi_len_bits + 3 + 2 + 4 + 3 + (p.region_port ? 4U : 0U) +
                  (!p.axqos_levels.empty() ? 4U : 0U) + static_cast<unsigned>(p.user.size());
    write_bits += p.data_bits + p.data_bits / 8 + groups;
    if (p.axi3 && target_id_bits)
      write_bits += phys_id_bits;
    // Parked B payload.
    write_bits += target_id_bits + (pooled ? phys_id_bits : 0U) + p.bresp_bits +
                  (has_buser ? p.response_user_bits : 0U) + (has_btrace ? 1U : 0U);
    if (pooled)
      write_bits += axi4_target_id_payload_bits(p.pooled_id_bits, w_cap, target_id_bits);
  } else if (network) {
    write_bits += 3U + 2U;
  }
  write_bits += p.id_bits + stored_source_bits + flow_bits + q_bits + p.write_address_bits +
                (network ? p.packet_len_bits : 0U) +
                (p.fused_merge && !p.read_only && network ? 3U + 2U : 0U);
  // Single B hold payload.
  write_bits += p.result_bits + p.id_bits + stored_source_bits + flow_bits +
                (has_buser ? p.response_user_bits : 0U) + (has_btrace ? 1U : 0U) +
                p.write_address_bits;
  if (owned)
    write_bits += stored_source_bits + p.id_bits;

  return {write_bits, read_bits};
}

} // namespace nocloom::detail
