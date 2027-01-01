#include "atomic.hpp"
#include "axi4_outlet.hpp"
#include "capability.hpp"
#include "diagnostic.hpp"
#include "link_parity.hpp"
#include "network_plan_profiles.hpp"
#include "tilelink_uh_outlet.hpp"
#include "width_adapter.hpp"
#include "wishbone.hpp"
#include <algorithm>
#include <bit>
#include <iterator>
#include <numeric>
#include <tuple>

namespace nocloom::detail {
namespace {
constexpr unsigned endpoint_word_bytes = 4;
unsigned tilelink_context_bits(const NetworkPlan &plan, const TargetPlan &target) {
  const auto index = static_cast<unsigned>(&target - plan.targets.data());
  TileLinkUhOutletProfile profile{outlet_profile(plan, index), target.tl_source_bits,
                                  target.tl_size_bits, target.tl_sink_bits,
                                  target.tl_max_transfer_bytes};
  profile.atomic_messages = target.atomic == AtomicAccess::Target;
  const auto model = lower_tilelink_uh_outlet(profile);
  require(static_cast<bool>(model), "A TileLink context pool has a valid profile");
  unsigned total = 0;
  for (const auto &[name, value] : model.value().bindings)
    if (tilelink_uh_payload(name) && model.value().ir.values.at(value.index).op == Op::State)
      total += model.value().ir.values.at(value.index).width;
  return total;
}

// Payload register bits of one derived adapter instance: the deserializer stores one narrow
// fragment (control bundle, occupancy and lanes; a request run's end is the completing run's, not
// stored); the serializer keeps only its occupation bit and stores no payload. The burst control
// bundle is field-derived (it carries the descriptor).
unsigned adapter_payload_bits(const StagePlan &adapter, unsigned /*source_bits*/,
                              const BurstProfile &burst) {
  if (adapter.serializer)
    return 0;
  const unsigned lanes = adapter.narrow_bytes / endpoint_word_bytes;
  // A response assembler stores its words below the top, the run's start and what accumulates.
  if (adapter.response) {
    const unsigned tag_bits =
        burst.memory_tags
            ? (adapter.narrow_bytes >= 16
                   ? (adapter.wide_bytes - adapter.narrow_bytes) / 16 * tag_granule_bits(true)
                   : tag_granule_count(adapter.wide_bytes) * tag_granule_bits(true))
            : 0U;
    return (adapter.wide_bytes - adapter.narrow_bytes) / endpoint_word_bytes *
               (32 + 4 * burst.data_user_bits_per_byte) +
           static_cast<unsigned>(std::countr_zero(adapter.wide_bytes)) + burst.result_bits +
           (burst.exclusive ? 1 : 0) + tag_bits;
  }
  // A burst request deserializer stores only the low half's start offset and narrow lanes.
  const unsigned control = static_cast<unsigned>(std::countr_zero(adapter.narrow_bytes));
  const unsigned tag_bits =
      burst.memory_tags ? tag_granules_width(adapter.narrow_bytes, adapter.response) : 0U;
  return control + lanes * (36 + 4 * burst.data_user_bits_per_byte) + tag_bits;
}
// Payload register bits of the burst endpoint engine storage records, computed from the profile.
// The lowering registers the actual state words and the verifier compares, so a drift between this
// budget and the components is a lowering-time failure, never silent.
// The one AxSIZE of a Lite (or APB) source's face, as axi4_initiator.cpp sets it; 0 otherwise.
unsigned lite_beat_size(const SourcePlan &sp) {
  if (sp.protocol != Protocol::Axi4Lite)
    return 0;
  return sp.apb ? static_cast<unsigned>(std::countr_zero(sp.apb_bits / 8))
                : (sp.engine_bits == 64 ? 3U : 2U);
}
struct Axi4BurstStateBits {
  unsigned source_engine[2];
  unsigned source_return[2];
};
Axi4BurstStateBits axi4_burst_state_bits(unsigned id_bits, unsigned axi_len_bits,
                                         unsigned address_bits, unsigned source_data_bits,
                                         unsigned outstanding = 1, bool exclusive = false,
                                         bool lite = false, unsigned user_bits = 0,
                                         unsigned response_user_bits = 0, unsigned level_bits = 0,
                                         unsigned beat_size = 0, unsigned result_bits = 2,
                                         unsigned resp_bits = 2, bool lean_held = false,
                                         bool page_beat = false, bool axi3 = false) {
  const unsigned source_be = source_data_bits / 8;
  // Captured descriptor: addr, len, size, burst, lock, cache, prot[, id][, user][, level].
  // With port pipes and multiple bursts (without mode windows or stateful AXI5 descriptors),
  // AW/AR stay held during issue so only local-completion ID (and read LEN) need engine registers.
  const unsigned descriptor =
      address_bits + 13 + (axi3 ? 1U : 0U) + axi_len_bits + id_bits + user_bits + level_bits;
  const unsigned w_desc = lean_held ? id_bits : descriptor;
  const unsigned r_desc = lean_held ? id_bits + axi_len_bits : descriptor;
  Axi4BurstStateBits bits{};
  // + beat address (12-bit page offset for full AXI4/AXI3; without the bits below a Lite engine's
  // one beat size); a Lite engine also buffers the beat (data and strobes).
  bits.source_engine[0] = w_desc + (page_beat ? 12U : address_bits - beat_size) +
                          (lite ? source_data_bits + source_be : 0);
  bits.source_engine[1] = r_desc;
  // Aggregated B response register; R skid: data, result, error, last, and exclusive_okay with
  // the exclusive fields; each with the response user field.
  bits.source_return[0] = resp_bits + response_user_bits;
  bits.source_return[1] =
      source_data_bits + result_bits + 2 + (exclusive ? 1 : 0) + response_user_bits;
  if (outstanding > 1) {
    // The slot table: per slot the WLAST poison (write).
    bits.source_engine[0] += outstanding;
  }
  return bits;
}
// The write or read half of converter state bits.
unsigned half(const std::optional<StateBits> &bits, unsigned direction) {
  return !bits ? 0 : direction == 0 ? bits->first : bits->second;
}
// Payload bits of an AXI4 outlet engine, counted by the outlet's own tables; upsize merge state
// counts with its outlet engine: with the merge in front, one burst's lifecycle spans both.
unsigned outlet_engine_bits(const NetworkPlan &plan, const std::string &target,
                            unsigned direction) {
  if (compact_axi_target(plan.target(target))) {
    const auto outlet = axi4_outlet_profile(plan, plan.target_index(target));
    return half(axi4_outlet_outstanding_bits(outlet), direction);
  }
  Axi4OutletProfile outlet;
  outlet.data_bits = endpoint_word(plan, target) * 8;
  outlet.id_bits = plan.burst_id_bits;
  outlet.packet_len_bits = plan.packet_len_bits;
  outlet.axi_len_bits = plan.target(target).axi_len_bits;
  outlet.source_bits = plan.source_bits;
  outlet.start_address = true;
  outlet.transport_address_bits = plan.burst_address_bits;
  outlet.arrival = arrival_block(plan, plan.target(target));
  outlet.max_outstanding = plan.target(target).outstanding;
  outlet.capacity_split = plan.target(target).capacity_split;
  outlet.compact_rows = compact_axi_target(plan.target(target));
  outlet.fused_merge = plan.target(target).fused_merge;
  outlet.exclusive_target = plan.target(target).exclusive;
  outlet.merged = plan.target(target).upsize.has_value();
  outlet.early_data = wide_uniform_target(plan, plan.target_index(target));
  if (outlet.compact_rows) {
    const auto [read_bits, write_bits] = compact_address_bits(plan, plan.target_index(target));
    outlet.read_cursor_bits = read_bits;
    outlet.write_address_bits = write_bits;
    outlet.constant_source = plan.sources.size() == 1 &&
                             reaching_sources(plan, target).size() == 1 && outlet.source_bits > 0;
  }
  outlet.user_bits = plan.burst_user_bits;
  outlet.user = plan.target(target).user;
  outlet.response_user_bits = plan.burst_response_user_bits;
  outlet.response_user_port_bits = plan.target(target).response_user_bits;
  outlet.data_user_bits_per_byte = plan.data_user_bits_per_byte;
  outlet.byte_groups = plan.byte_groups;
  outlet.data_ports = axi5_data_ports(plan.target(target).axi5, plan.target(target).data_user_bits);
  outlet.carry_groups =
      data_side(plan, plan.target(target).axi5, plan.target(target).data_user_bits);
  outlet.axi3 = plan.target(target).axi3;
  outlet.axi5_ports = axi5_request_ports(plan.target(target).axi5);
  outlet.axi5_attributes = plan.axi5_attributes;
  outlet.translation_target = plan.target(target).translation_target;
  if (outlet.axi5_ports.domain && plan.ahb5)
    set_ahb5_domain_sources(outlet, plan, reaching_sources(plan, target));
  outlet.axqos_levels = plan.target(target).axqos_levels;
  outlet.level_bits = outlet.axqos_levels.empty() ? 0 : plan.burst_level_bits;
  outlet.interleave = joined_target(plan, plan.target(target));
  outlet.interleave_beats = interleave_words(plan.target(target));
  outlet.response_direct = joins_directly(plan.target(target));
  outlet.separate = plan.exchange.split_endpoint(target, false);
  outlet.merger_hints =
      outlet.max_outstanding > 1 && !plan.target(target).write_only && !outlet.interleave;
  outlet.read_only = plan.target(target).read_only;
  outlet.write_only = plan.target(target).write_only;
  outlet.failure_classes = plan.failure_classes;
  outlet.decode_flag = decode_flag(plan);
  outlet.exclusive = plan.exclusive;
  outlet.atomic = plan.atomic;
  outlet.tag_bits = plan.burst_tag_bits;
  outlet.pair_tag_bits = plan.burst_pair_tag_bits;
  outlet.atomic_target = plan.target(target).atomic;
  outlet.result_bits = plan.result_bits();
  outlet.memory_tags = plan.memory_tags;
  outlet.tag_match = plan.tag_match;
  outlet.mte = plan.target(target).axi5 ? plan.target(target).axi5->mte : Axi5Tagging::None;
  const bool tp_mte_std = outlet.mte == Axi5Tagging::Standard;
  const bool tp_persist = outlet.axi5_ports.write_cmo && outlet.axi5_ports.persist_cmo;
  outlet.two_part_b = (tp_mte_std || tp_persist) && !outlet.read_only;
  const bool tp_tf =
      plan.target(target).axi5 && plan.target(target).axi5->untranslated >= Axi5Untranslated::V2;
  outlet.bresp_bits =
      tp_tf || (plan.target(target).axi5 && plan.target(target).axi5->write_deferrable) ? 3U : 2U;
  outlet.rresp_bits =
      tp_tf || (plan.target(target).axi5 &&
                (plan.target(target).axi5->prefetch || plan.target(target).axi5->shareable_cache))
          ? 3U
          : 2U;
  outlet.extended_read_ok = plan.extended_read_ok;
  outlet.port_id_bits = plan.target(target).id_bits;
  outlet.align_wrap =
      aligns_wrap_reads(plan, static_cast<unsigned>(&plan.target(target) - plan.targets.data()));
  unsigned pool_bits = 0;
  if (plan.target(target).id_policy == TargetIdPolicy::Pooled) {
    const auto index = plan.target_index(target);
    const auto physical = *plan.target(target).id_bits;
    outlet.port_id_bits = std::max(1U, plan.route_index.target_id_layouts[index].bits());
    if (direction ? !outlet.write_only : !outlet.read_only) {
      const auto sidebands =
          outlet.response_user_port_bits + unsigned(outlet.data_ports.trace) +
          (!direction && outlet.two_part_b ? 1U + (tp_mte_std ? 2U : 0U) + (tp_persist ? 1U : 0U)
                                           : 0U);
      const auto read =
          outlet.data_bits + 1 + outlet.data_ports.user +
          (outlet.data_ports.poison ? (outlet.data_bits / 8 + 7) / 8 : 0) +
          (outlet.mte != Axi5Tagging::None ? tag_granules_width(outlet.data_bits / 8, true) : 0U);
      const auto resp_bits = direction ? outlet.rresp_bits : outlet.bresp_bits;
      pool_bits =
          axi4_target_id_payload_bits(physical, outlet.max_outstanding, *outlet.port_id_bits) +
          2 * (physical + resp_bits + sidebands + (direction ? read : 0));
    }
  }
  return half(axi4_outlet_outstanding_bits(outlet), direction) +
         half(plan.target(target).upsize, direction) + pool_bits;
}
// Data and byte-lane bits of a dedicated target word beyond 32 bits.
unsigned dedicated_wide_bits(const NetworkPlan &plan, const std::string &target) {
  const unsigned bytes = endpoint_word(plan, target);
  return bytes > 4 ? 9 * (bytes - 4) : 0U;
}
unsigned apb_data_user_state(const NetworkPlan &plan, const TargetPlan &target, bool read) {
  const auto width = 4 * plan.byte_groups.user;
  if (!read)
    return target.data_user_bits ? width : 0U;
  const auto single = !target.back_to_back && !target.timeout;
  return width * ((single ? 1U : 2U) + (target.data_user_bits && target.apb_bits < 32 ? 1U : 0U));
}
unsigned wishbone_storage_bits(const NetworkPlan &plan, const TargetPlan &target, unsigned group) {
  const auto index = static_cast<unsigned>(&target - plan.targets.data());
  const auto node = lower_wishbone_burst_target(outlet_profile(plan, index), target.wishbone_word,
                                                target.wishbone_retry)
                        .value();
  unsigned bits = 0;
  for (const auto &[name, value] : node.bindings) {
    const auto &v = node.ir.values.at(value.index);
    const auto own = name.starts_with("w.") ? 0U : name.starts_with("r.") ? 1U : 2U;
    // The timer, the failed flag and the End-of-Burst copy are bus control.
    if (v.op == Op::State && own == group && !name.starts_with("timeout."))
      bits += v.width;
  }
  return bits;
}
unsigned dedicated_engine_bits(const NetworkPlan &plan, const std::string &target,
                               unsigned direction) {
  const auto &t = plan.target(target);
  if (t.wishbone_burst_tags)
    return wishbone_storage_bits(plan, t, direction);
  const bool monitored = t.exclusive.mode == ExclusiveAccess::Network;
  // The pipelined AXI4-Lite engine: a one-entry response stage and one packet queue per
  // direction; a write packet's slot keeps its local answer, and the head packet its B error.
  if (t.protocol == Protocol::Axi4Lite) {
    const unsigned capacity = t.outstanding;
    const unsigned word = endpoint_word(plan, target);
    const unsigned bits = arrival_bits(plan, t), len = plan.packet_len_bits;
    const unsigned ids = plan.burst_id_bits, srcs = plan.source_bits;
    // The response user field of a target with BUSER and RUSER: in the response stage, and the
    // first B of the head write packet or the head of a read packet.
    const unsigned user = t.response_user_bits ? plan.burst_response_user_bits : 0U;
    // The exclusive monitor keeps a write packet's length and burst.
    const unsigned range = monitored ? len + 2 : 0U;
    if (direction == 0)
      return capacity * (bits + 5 + range + ids + srcs) + (plan.failure_classes ? 2 : 1) + bits +
             5 + ids + srcs + range + 2 * user;
    return capacity * (bits + len + 13 + ids + srcs + (t.user.empty() ? 0 : plan.burst_user_bits)) +
           2 * bits + bits + 5 + word * 8 + ids + srcs + 2 * user;
  }
  // A pipelined AHB read keeps subread data and result, its issue address apart from
  // the response beat, and a two-entry response buffer of data and result. A pipelined AHB write
  // keeps one word (address, data, byte lanes) besides HWDATA. A merge in front of a wide AHB
  // target counts with its engine. Flags and start offsets (r.transfer, r.start_offset, w.peeled,
  // *.start) are control state, not payload.
  // AHB5 adds the HRUSER groups of the two read buffers and the subread gather, the write word's
  // HWUSER groups, and with its own monitor each read buffer's and write context's HEXOKAY.
  const unsigned groups = t.ahb5 ? t.data_user_bits : 0U;
  const unsigned exokay = t.ahb5 && t.exclusive.mode == ExclusiveAccess::Target ? 1U : 0U;
  const unsigned response_user = t.ahb5 && t.response_user_bits ? plan.burst_response_user_bits : 0;
  if (direction == 1 && t.protocol == Protocol::AhbLite)
    return 28U + 4 * arrival_bits(plan, t) + plan.packet_len_bits + 3 * plan.burst_id_bits +
           3 * plan.source_bits + 24 * endpoint_word(plan, target) + half(t.upsize, direction) +
           (t.ahb5 ? plan.burst_user_bits : 0) + 3 * groups + 2 * exokay + 4 * response_user;
  if (t.protocol == Protocol::AhbLite)
    return 49U + 5 * arrival_bits(plan, t) + 4 * plan.packet_len_bits + 4 * plan.burst_id_bits +
           4 * plan.source_bits + 9 * endpoint_word(plan, target) + half(t.upsize, direction) +
           (t.ahb5 ? 3 * plan.burst_user_bits : 0) + groups + 3 * exokay + 4 * response_user;
  // APB: the write side stages each completed packet's B snapshot in two
  // slots (address, result, size, [id,] [source]); the read side keeps two
  // full entries (address, result, data, size, [id,] [source]). A serial
  // outlet without a timer keeps one slot and one entry. Addresses keep the
  // bits of the target's arrival block. A full-width APB3/APB2 word's lanes are one bit.
  // A log bank target's payload is its gathered read data; a word waits on its face.
  if (t.log_bank)
    return direction == 1 ? 24U : 0U;
  if (apb_target(plan, target)) {
    const unsigned bits = arrival_bits(plan, t), len = plan.packet_len_bits;
    const unsigned ids = plan.burst_id_bits, srcs = plan.source_bits;
    const auto form =
        apb_outlet_form(outlet_profile(plan, static_cast<unsigned>(&t - plan.targets.data())));
    const unsigned user =
        apb_data_user_state(plan, t, direction == 1) +
        (t.user.empty() ? 0U : plan.burst_user_bits) +
        (t.response_user_bits ? plan.burst_response_user_bits * (form.single ? 2U : 3U) : 0U);
    const bool one_lane =
        (t.protocol == Protocol::Apb3 || t.protocol == Protocol::Apb2) && t.apb_bits >= 32;
    const unsigned extra_data = t.data_bits - 32;
    const unsigned extra_mask = form.at_once ? 0 : extra_data / 8;
    if (direction == 0) {
      // A word issued as it is taken: its data and running result, the response entry's fields.
      if (form.write_in_entry)
        return user + bits + 37 + ids + srcs + extra_data;
      const unsigned entry = bits + 5 + ids + srcs + (monitored ? len + 2 : 0U);
      if (form.at_once)
        return user + bits + len + 46 + ids + srcs + entry + extra_data;
      return user + 4 * bits + len + 60 + 3 * ids + 3 * srcs + (monitored ? 2 * (len + 2) : 0U) -
             (form.single ? entry : 0U) - (one_lane ? 3U : 0U) + extra_data + extra_mask;
    }
    if (!form.single)
      return user + 4 * bits + len + 94 + 3 * ids + 3 * srcs + (t.apb_bits < 32 ? 32U : 0U) +
             2 * extra_data + extra_mask;
    // Its address, data, code and length, the response entry's fields; narrow words keep their
    // mask and gather, a sub-page window also the attributes and the word's code.
    return user + 2 * bits + len + 41 + ids + srcs + (form.at_once ? 0U : 4U) +
           (form.packet_coded ? 0U : 9U) + (t.apb_bits < 32 ? 32U : 0U) + extra_data + extra_mask;
  }
  return 0U; // unreachable: AHB, APB and AXI4-Lite return above
}
unsigned dedicated_bus_bits(const NetworkPlan &plan, const std::string &target) {
  // Latched local address, mask, data and protection; APB3/APB2 latch no
  // protection, and a serial APB outlet without a timer drives its word buffer. AHB latches the
  // address phase (address, HSIZE and a four-bit HPROT, no mask) and the data phase's HWDATA. A
  // target of several flows latches the transfer's flow.
  const auto &t = plan.target(target);
  if (t.wishbone_burst_tags)
    return wishbone_storage_bits(plan, t, 2);
  if (t.log_bank)
    return 0U;
  // AHB5 also latches HEXCL, HAUSER, and the write transfer's lanes and HWUSER.
  if (t.protocol == Protocol::AhbLite)
    return 7U + t.local_bits + 8 * endpoint_word(plan, target) + t.flow_bits() +
           (t.ahb5 ? t.hprot_bits - 4 + unsigned(t.hnonsec) + t.hmaster_bits +
                         unsigned(t.exclusive.mode == ExclusiveAccess::Target) +
                         static_cast<unsigned>(t.user.size()) +
                         (t.data_user_bits ? endpoint_word(plan, target) + t.data_user_bits : 0U)
                   : 0);
  const unsigned fixed = t.protocol == Protocol::Apb3 || t.protocol == Protocol::Apb2 ? 36U : 39U;
  const bool single = apb_target(plan, target) && !t.back_to_back && !t.timeout;
  const auto address = apb_target(plan, target)
                           ? apb_bus_address_bits(outlet_profile(
                                 plan, static_cast<unsigned>(&t - plan.targets.data())))
                           : t.local_bits;
  return fixed + address + dedicated_wide_bits(plan, target) - (single ? t.data_bits : 0U) +
         static_cast<unsigned>(t.user.size()) + t.flow_bits() +
         (t.data_user_bits ? 4 * plan.byte_groups.user : 0U) +
         (t.wishbone_packet_outlet() ? (t.data_bits + 1) * t.outstanding : 0U);
}
// The obligations of one plan in the single domain, built source sides first, then target
// services, packet grants and link stages.
struct Obligations {
  const NetworkPlan &plan;
  CrossGraph graph{};
  const std::string init = "domain/" + plan.domain.name + "/init";
  void resource(std::string id, std::string role, unsigned bits, std::string owner,
                std::string release) {
    graph.resources.push_back(
        {id, id, plan.domain.name, std::move(role), std::move(owner), std::move(release), bits});
  }
  void wait(std::string from, std::string to, CrossWaitKind kind, std::string condition) {
    graph.waits.push_back({std::move(from), std::move(to), std::move(condition), kind});
  }
  void sources() {
    for (const auto &sp : plan.sources) {
      const auto &source = sp.name;
      if (sp.external_protocol == Protocol::TlUl) {
        const unsigned source_bits = std::max(1U, sp.tl_source_bits);
        const unsigned beat_exponents = std::bit_width(sp.engine_bits / 8);
        const unsigned reject_bits = std::max(1U, (1U << sp.tl_size_bits) - beat_exponents);
        const unsigned bits = 16 + 2 * sp.engine_bits + sp.engine_bits / 8 + 2 * reject_bits +
                              sp.address_bits + 2 * (source_bits + sp.tl_size_bits) +
                              sp.engine_slots * (1 + source_bits + sp.tl_size_bits);
        resource("source/" + source + "/tilelink", "protocol_adapter", bits,
                 "single-beat request and response", "D channel consumption");
      }
      if (sp.external_protocol == Protocol::TlUh) {
        const auto profile =
            initiator_profile(plan, static_cast<unsigned>(&sp - plan.sources.data()));
        const unsigned source_bits = std::max(1U, profile.tl_source_bits);
        const unsigned bits = 68 + 2 * (9 + profile.address_bits + profile.axi_len_bits) +
                              2 * (sp.engine_bits + sp.engine_bits / 8) + sp.engine_bits + 5 +
                              source_bits + profile.tl_size_bits +
                              profile.tl_message_slots * (32 + source_bits + profile.tl_size_bits);
        // Atomic messages: the slot marks, the write code, the 8 returned bytes with their
        // results and the collection flags of a 32-bit face.
        const unsigned atomic_bits = sp.tl_atomic ? profile.tl_message_slots + atomic_code_bits +
                                                        64 + 1 + (sp.engine_bits == 32 ? 5U : 1U)
                                                  : 0U;
        resource("source/" + source + "/tilelink", "protocol_adapter", bits + atomic_bits,
                 "TileLink message and completion storage", "last D channel consumption");
      }
      const unsigned source_bresp_bits =
          sp.axi5 && (sp.axi5->untranslated >= Axi5Untranslated::V2 || sp.axi5->write_deferrable)
              ? 3U
              : 2U;
      const auto source_mte = sp.axi5 ? sp.axi5->mte : Axi5Tagging::None;
      const bool has_mte = source_mte != Axi5Tagging::None;
      const bool has_match = source_mte == Axi5Tagging::Standard;
      const bool has_persist = sp.axi5 && sp.axi5->cmo_on_write && sp.axi5->persist_cmo;
      const auto ports = axi5_request_ports(sp.axi5);
      const bool lean_held =
          sp.engine_slots > 1 && !sp.ahb && !sp.apb && sp.protocol != Protocol::Axi4Lite &&
          sp.external_protocol != Protocol::Wishbone && sp.external_protocol != Protocol::TlUl &&
          sp.external_protocol != Protocol::TlUh &&
          !plan.decodes_modes(static_cast<unsigned>(&sp - plan.sources.data())) && !has_mte &&
          !has_persist && !ports.has_dataless_write() && !ports.mmu_valid;
      const bool page_beat = sp.protocol != Protocol::Axi4Lite && !sp.apb && !sp.ahb &&
                             !sp.atomics() && plan.burst_address_bits > 12;
      auto source_state = axi4_burst_state_bits(
          plan.burst_id_bits, std::min(8U, plan.packet_len_bits), plan.burst_address_bits,
          sp.engine_bits, sp.engine_slots, plan.exclusive, sp.protocol == Protocol::Axi4Lite,
          plan.burst_user_bits + plan.burst_audit_bits +
              (coherence_checked(ports) || has_mte ? 1U : 0U) + (has_mte ? 2U : 0U),
          plan.burst_response_user_bits, sp.qos.axqos_map.empty() ? 0U : plan.burst_level_bits,
          lite_beat_size(sp), plan.result_bits(), source_bresp_bits, lean_held, page_beat, sp.axi3);
      if (sp.engine_slots > 1 && sp.protocol != Protocol::Axi4Lite && !sp.apb && !sp.ahb)
        source_state.source_engine[1] += sp.engine_slots * std::countr_zero(sp.engine_bits / 8);
      if (has_match && sp.engine_slots > 1)
        source_state.source_engine[0] += sp.engine_slots;
      if (sp.atomics() && !lean_held)
        source_state.source_engine[0] += atomic_code_bits;
      if (has_persist)
        source_state.source_engine[0] += 1U + (sp.engine_slots > 1 ? sp.engine_slots : 0U);
      // An APB face holds its transfer: no descriptor, beat or count in the engine.
      if (sp.apb)
        source_state.source_engine[0] = source_state.source_engine[1] = 0;
      // The response echoes of an AXI5 face: in the descriptor, in each slot of several bursts
      // and with the staged B or R beat.
      for (unsigned direction = 0; direction < 2; ++direction)
        if (const auto echo = axi5_echo_ports(sp.axi5).bits(direction == 0)) {
          source_state.source_engine[direction] +=
              echo * (1 + (sp.engine_slots > 1 ? sp.engine_slots : 0));
          source_state.source_return[direction] += echo;
        }
      if (has_match)
        source_state.source_return[0] += 2;
      if (has_persist)
        source_state.source_return[0] += 1;
      if (has_mte && plan.memory_tags)
        source_state.source_return[1] += tag_granules_width(sp.engine_bits / 8, true);
      // The staged B's trace bit of an AXI5 face with trace in a network that carries it.
      if (axi5_echo_ports(sp.axi5).trace && plan.byte_groups.trace &&
          data_side(plan, sp.axi5, sp.data_user_bits))
        source_state.source_return[0] += 1;
      // The staged R beat's data user bits of an APB5 face (a 32-bit container) or an AHB5 face (a
      // source word), the byte groups of an AXI5 face.
      if ((sp.apb || sp.ahb5) && sp.data_user_bits)
        source_state.source_return[1] += (sp.apb ? 4 : sp.engine_bits / 8) * plan.byte_groups.user;
      else if (data_side(plan, sp.axi5, sp.data_user_bits))
        source_state.source_return[1] += sp.engine_bits / 8 * plan.data_user_bits_per_byte;
      for (unsigned direction = 0; direction < 2; ++direction) {
        const auto operation = direction == 0 ? "write" : "read";
        const auto id = flow_id(source, operation);
        // An AHB face holds its data phase with the read engine: HADDR, HWRITE, HSIZE, HBURST,
        // HPROT, HMASTLOCK and NONSEQ, and on AHB5 HNONSEC, HMASTER, HEXCL and HAUSER.
        const unsigned face =
            sp.ahb && direction == 1
                ? sp.address_bits + 13 +
                      (sp.ahb5 ? sp.hprot_bits - 4 + unsigned(sp.hnonsec) + sp.hmaster_bits +
                                     unsigned(sp.hexcl) + sp.user_bits
                               : 0)
                : 0;
        // A decode with conditional mappings holds the plane of a write in service.
        const unsigned plane =
            direction == 0 && plan.decodes_modes(static_cast<unsigned>(&sp - plan.sources.data()))
                ? plan.plane_bits
                : 0;
        resource(id, "burst_source_engine",
                 source_state.source_engine[direction] + half(sp.clamp, direction) +
                     half(sp.packets, direction) + face + plane,
                 "external burst", "the burst's response stream is consumed at the AXI face");
        resource(id + "/return", "burst_return", source_state.source_return[direction], id,
                 "response face consumption");
        resource(id + "/consumer", "environment", 0, "initiator",
                 "legal external response consumption");
        wait(id, id + "/return", CrossWaitKind::Completion,
             sp.outstanding > 1
                 ? "the slot table holds each burst identity until its response is consumed; "
                   "the bursts of one AXI ID share one route, so a response reaching the staging "
                   "is the oldest of its ID and the staging stays private to the flow"
                 : "the engine holds the burst identity until its response stream reaches the "
                   "staging; one outstanding burst per flow keeps the staging private to the flow");
        wait(id + "/return", id + "/consumer", CrossWaitKind::Environment,
             "only this direction waits for its consumer");
        if (sp.pooled)
          wait(id, flow_id(source, direction == 0 ? "read" : "write") + "/return",
               CrossWaitKind::Capacity,
               "a burst starts while the source's transactions in flight, reads and writes "
               "together, are fewer than its capacity; a burst's answer reaching either "
               "direction's staging frees one, as does each piece of a narrow-split burst");
        wait(id, init, CrossWaitKind::Startup, "local initialization before business capture");
        wait(id + "/return", init, CrossWaitKind::Startup, "local initialization before capture");
        for (const auto &target : names(plan.targets))
          if (reaches(plan, source, target))
            wait(
                id, "burst_service/" + target + "/" + operation, CrossWaitKind::Capacity,
                "the burst's request fragments wait for the addressed target engine's consumption; "
                "the packet occupation holds the route for the whole burst");
        if (sp.qos.holds())
          wait(id, "source/" + source + "/shaper", CrossWaitKind::Capacity,
               "a request head waits while the charged budget exceeds the burst_bytes");
        if (sp.qos.picks())
          wait(id, "source/" + source + "/marker", CrossWaitKind::Capacity,
               "a request head waits while an upgrade packet holds the source output");
      }
      if (sp.qos.picks()) {
        // Each context keeps its route, and the committed control slot freezes another.
        resource("source/" + source + "/marker", "marker",
                 plan.transport_address_bits + plan.target_bits + plan.route_class_bits(sp),
                 "charged response bytes", "an upgrade packet leaves through its switch outputs");
        graph.resources.back().capacity = sp.outstanding + 1;
        wait("source/" + source + "/marker", "domain/" + plan.domain.name + "/clock",
             CrossWaitKind::Environment,
             "the arrival of every target takes an upgrade packet without waiting for its engine");
      }
      if (sp.qos.holds()) {
        resource("source/" + source + "/shaper", "shaper", 0, "charged request bytes",
                 "the budget drains every clock edge");
        wait("source/" + source + "/shaper", "domain/" + plan.domain.name + "/clock",
             CrossWaitKind::Environment, "the budget drains every qualified clock edge");
      }
    }
  }
  void targets() {
    for (const auto &target : names(plan.targets)) {
      const auto service = "burst_service/" + target;
      const auto target_env = service + "/target";
      const auto &tp = plan.target(target);
      const bool tilelink_packets = tp.tilelink_packet_outlet();
      if (tp.external_protocol == Protocol::TlUl && !tilelink_packets)
        resource(service + "/tilelink", "protocol_adapter",
                 5 + 2 * tp.data_bits + tp.local_bits + tp.tl_size_bits,
                 "single-beat request and response", "D channel consumption");
      if (tilelink_packets)
        resource(service + "/tilelink", "protocol_adapter",
                 tp.outstanding > 1
                     ? tilelink_context_bits(plan, tp)
                     : 5 * arrival_bits(plan, tp) + tp.local_bits + tp.tl_size_bits +
                           plan.packet_len_bits + 7 + tp.data_bits * 4 + tp.data_bits / 8 * 3 +
                           plan.burst_id_bits + plan.source_bits + plan.burst_tag_bits +
                           // Atomic messages: the code, the read steering tag and the first
                           // half of an 8-byte operand that arrives as two half words.
                           (plan.atomic && tp.atomic == AtomicAccess::Target
                                ? atomic_code_bits + plan.burst_pair_tag_bits +
                                      (tp.data_bits == 64 ? 32U : 0U)
                                : 0U),
                 "packet context and independent A and D progress", "packet response consumption");
      const bool ahb = ahb_target(plan, target);
      const bool apb = apb_target(plan, target);
      const bool lite = lite_target(plan, target);
      const bool wb_pool = tp.wishbone_packet_outlet();
      const bool wishbone = wb_pool || tp.wishbone_burst_tags;
      const bool apb2 = tp.protocol == Protocol::Apb2;
      const bool shared_bus = ahb || apb || lite;
      for (unsigned direction = 0; direction < 2; ++direction) {
        const auto operation = direction == 0 ? "write" : "read";
        const auto engine = service + "/" + operation;
        resource(engine,
                 wishbone           ? "burst_wishbone_outlet"
                 : tilelink_packets ? "burst_tilelink_outlet"
                 : apb              ? "burst_apb_outlet"
                 : lite             ? "burst_axi_lite_outlet"
                 : ahb              ? "burst_ahb_outlet"
                                    : "burst_axi_outlet",
                 tilelink_packets ? 0
                 : shared_bus     ? dedicated_engine_bits(plan, target, direction)
                                  : outlet_engine_bits(plan, target, direction),
                 "admitted burst", "the response stream is accepted by the response switches");
        if (shared_bus)
          wait(engine, service + "/bus", CrossWaitKind::Capacity,
               wishbone ? "the word waits for Wishbone termination and response credit"
               : apb    ? "the beat waits for its shared APB SETUP/ACCESS transfer grant"
               : lite   ? "the beat waits for its shared AXI4-Lite single-transfer grant"
                        : "the beat waits for its shared AHB address/data transfer grant");
        else
          wait(engine, target_env, CrossWaitKind::Environment,
               tilelink_packets
                   ? "the packet waits for its TileLink message completions"
                   : "the AXI burst waits for its target response on this direction, or "
                     "the target timeout");
        wait(engine, init, CrossWaitKind::Startup, "local initialization before business capture");
        for (const auto &source : names(plan.sources))
          if (reaches(plan, source, target))
            wait(engine, flow_id(source, operation) + "/return", CrossWaitKind::ReservedWrite,
                 "the admitted burst's response stream writes the matching flow's response "
                 "staging; the staging is reserved by the engine's single-outstanding "
                 "lifecycle, whose response readiness is a function of the flow's own state "
                 "and the external consumer");
      }
      if (shared_bus) {
        resource(
            service + "/bus",
            wishbone ? "burst_wishbone_grant"
            : apb    ? "burst_apb_grant"
            : lite   ? "burst_axi_lite_grant"
                     : "burst_ahb_grant",
            dedicated_bus_bits(plan, target),
            apb || lite ? "one read or write beat" : "one read or write subtransfer",
            wb_pool ? "ACK, ERR or enabled RTY completes the oldest accepted request"
            : tp.wishbone_burst_tags ? "ACK, ERR or enabled RTY completes only the current word"
            : apb2 ? "PSEL && PENABLE releases the bus after one ACCESS cycle independently of "
                     "response consumption"
            : apb
                ? "PSEL && PENABLE && PREADY releases the bus independently of response consumption"
            : lite ? "the accepted B or R response releases the bus independently of response "
                     "consumption"
                   : "the completed AHB data phase releases the bus independently of response "
                     "consumption");
        wait(service + "/bus", target_env, CrossWaitKind::Environment,
             wb_pool                  ? "ACK, ERR or enabled RTY for an accepted request"
             : tp.wishbone_burst_tags ? "ACK, ERR or enabled RTY while STB is high"
             : apb2                   ? "PSEL && PENABLE"
             : apb                    ? "PSEL && PENABLE && PREADY"
             : lite                   ? "the AXI4-Lite B or R handshake"
                                      : "legal AHB data phase completion");
        wait(service + "/bus", init, CrossWaitKind::Startup,
             "local reset release before bus issue");
      }
      // Separate read and write paths into a target of one transfer at a time: one packet
      // arbiter joins them at its attachment.
      if (joins_paths(plan, tp)) {
        resource(service + "/join", "packet_grant", 0, "selected request path packet",
                 "tail fragment accepted");
        wait(service + "/join", init, CrossWaitKind::Startup, "common reset release");
        for (const auto *operation : {"write", "read"})
          wait(service + "/join", service + "/" + operation, CrossWaitKind::Capacity,
               "packet ownership releases after the target engine accepts its tail");
      }
      resource(target_env, "environment", 0, "target",
               wb_pool                  ? "ACK, ERR or enabled RTY for an accepted request"
               : tp.wishbone_burst_tags ? "ACK, ERR or enabled RTY while STB is high"
               : tilelink_packets       ? "TileLink A and D message completion"
               : apb2                   ? "PSEL && PENABLE"
               : apb                    ? "PSEL && PENABLE && PREADY"
               : lite                   ? "the AXI4-Lite B or R handshake"
               : ahb                    ? "legal AHB data phase completion"
                                        : "legal AXI burst completion");
    }
  }
  void grants() {
    // A grant holds a read or a write packet; its destinations take both. A graph of separate
    // paths holds the packets of its own direction only.
    for (const auto *g : plan.exchange.graphs()) {
      const bool response = g->graph.response;
      std::vector<const char *> operations;
      if (g->graph.carried != Carried::Reads)
        operations.push_back("write");
      if (g->graph.carried != Carried::Writes)
        operations.push_back("read");
      for (const auto &o : g->outputs)
        if (o.inputs.size() > 1) {
          const auto id = "graph/" + g->scope() + o.node + ">" +
                          (o.endpoint ? "endpoint/" : "node/") + o.output;
          if (g->graph.separate_nodes.contains(o.node)) {
            output_grant(id, o, response, {"write"});
            output_grant(path_lane(id, true), o, response, {"read"});
          } else {
            output_grant(id, o, response, operations);
          }
        }
    }
    for (const auto &link : plan.links)
      for (const bool receiver : {false, true})
        if (link.joins(receiver)) {
          const auto id = link.join_id(receiver);
          resource(id, "packet_grant", 0, "selected input packet", "tail fragment accepted");
          wait(id, init, CrossWaitKind::Startup, "common reset release");
        }
  }
  void output_grant(const std::string &id, const SwitchOutputPlan &o, bool response,
                    const std::vector<const char *> &operations) {
    resource(id, "packet_grant", 0, "selected input packet", "tail fragment accepted");
    wait(id, init, CrossWaitKind::Startup, "common reset release");
    for (const auto &destination : o.destinations)
      for (const auto *operation : operations)
        wait(id,
             response ? flow_id(destination, operation) + "/return"
                      : "burst_service/" + destination + "/" + operation,
             response ? CrossWaitKind::ReservedWrite : CrossWaitKind::Capacity,
             "packet ownership releases after the selected destination accepts its tail");
  }
  void links() {
    // Link stages are inventoried without wait edges. A serializer or deserializer subdivides one
    // segment's message-level transfer wait without adding a resource any other flow can wait on;
    // pipes are outside the current deadlock witness scope and must not inherit a certificate for
    // an unbuffered link. The clock placement adds the crossings.
    const auto burst = transport_burst(plan);
    for (const auto &link : plan.links)
      for (const auto &stage : link.stages)
        if (stage.kind == StageKind::Adapter)
          resource(stage.name, "edge_pipeline",
                   adapter_payload_bits(stage, plan.source_bits, burst), "in-flight fragment",
                   "downstream fragment acceptance");
        else if (stage.kind == StageKind::Pipe) {
          // A slot holds the fragment and its link parity.
          auto fields = fragment_fields(stage.response, stage.wide_bytes, plan.source_bits, burst);
          std::ranges::copy(link_parity_fields(plan.link_parity, stage.wide_bytes,
                                               stage.response && burst.decode_packets),
                            std::back_inserter(fields));
          resource(stage.name, "link_pipeline",
                   std::accumulate(fields.begin(), fields.end(), 0U,
                                   [](unsigned sum, const auto &f) { return sum + f.second; }),
                   "in-flight fragment", "downstream fragment acceptance");
          graph.resources.back().capacity = stage.pipe.slot_count();
          graph.resources.back().pipe = stage.pipe;
        }
    // Endpoint pipes likewise: a slot of each mode.
    auto endpoint = [&](const std::vector<EndpointPipe> &pipes) {
      for (const auto &pipe : pipes) {
        resource(pipe.name, "endpoint_pipeline", pipe.bits, "in-flight word",
                 "downstream word acceptance");
        graph.resources.back().capacity = pipe.mode.slot_count();
        graph.resources.back().pipe = pipe.mode;
      }
    };
    for (const auto &s : plan.sources)
      endpoint(s.pipes);
    for (const auto &t : plan.targets)
      endpoint(t.pipes);
  }
};
} // namespace

// Resources and waits for the burst profile, following the joint waiting template: request
// inventory persists until its response stream is consumed. Dedicated AHB directions aggregate
// their packet contexts and reserved responses here; these resources describe storage and do not
// explore their queue scheduling. The service face is an environment terminal.
CrossGraph build_axi4_exchange_obligations(const NetworkPlan &plan) {
  Obligations o{plan};
  const auto clock = "domain/" + plan.domain.name + "/clock";
  o.resource(clock, "environment", 0, "integration", "qualified clock edge");
  o.resource(o.init, "release_chain", 0, "local reset", "local release terminal visible");
  // The divider counter of the single domain (clocked graphs add theirs in plan_clocking).
  if (plan.domain.type == DomainEdges::Divided || plan.domain.type == DomainEdges::Enabled)
    o.resource("domain/" + plan.domain.name + "/divider", "clock_divider", 0, "clock port",
               "free-running division");
  o.wait(o.init, clock, CrossWaitKind::Environment,
         "local qualified edges and common reset release");
  o.sources();
  o.targets();
  o.grants();
  o.links();
  auto graph = std::move(o.graph);
  std::ranges::sort(graph.resources, {}, &CrossResource::id);
  std::ranges::sort(graph.waits, [](const auto &a, const auto &b) {
    return std::tie(a.from, a.to, a.kind, a.condition) <
           std::tie(b.from, b.to, b.kind, b.condition);
  });
  graph.waits.erase(std::unique(graph.waits.begin(), graph.waits.end()), graph.waits.end());
  return graph;
}
// Obligation checks for the burst profile: the budgets against independent
// lowerings of the components, then the graph against a fresh build.
Status verify_axi4_exchange_obligations(const NetworkPlan &plan, bool clocked) {
  auto fail = [](std::string message) {
    return Status::failure(
        error("NCL_EXCHANGE_OBLIGATION", "exchange.resources", std::move(message)));
  };
  if (std::ranges::any_of(plan.sources, [](const auto &source) {
        const auto bits = source.engine_bits;
        return bits < 32 || bits > 1024 || !std::has_single_bit(bits);
      }))
    return fail("Missing or unsupported source width binding");
  // The transport occupancy holds the widest transport word and no more.
  {
    unsigned occupancy = 6;
    const auto widest_bytes = [&](unsigned bytes) {
      occupancy = std::max(occupancy, static_cast<unsigned>(std::bit_width(bytes)));
    };
    const auto widest = [&](unsigned bits) { widest_bytes(bits / 8); };
    if (plan.per_endpoint) {
      std::ranges::for_each(plan.sources, widest, &SourcePlan::engine_bits);
      std::ranges::for_each(plan.targets, widest, &TargetPlan::data_bits);
    }
    std::ranges::for_each(plan.nodes, widest_bytes, &NodePlan::word_bytes);
    for (const auto &link : plan.links)
      if (link.word)
        widest_bytes(*link.word);
    if (plan.occupancy_bits != occupancy)
      return fail("Transport occupancy width differs from the widest transport word");
  }
  // Merged targets are exactly the reached AXI4 targets in per-endpoint width mode, with
  // budgets matching an independent lowering of their merges.
  {
    const auto expected = upsize_targets(plan);
    for (unsigned ti = 0; ti < plan.targets.size(); ++ti) {
      const auto &t = plan.targets[ti];
      const bool compact = compact_axi_target(t);
      if (t.upsize.has_value() != (!compact && expected.contains(t.name)) ||
          t.fused_merge != (compact && expected.contains(t.name)))
        return fail("Upsized targets differ from the reached AXI4 targets");
      if (t.upsize && axi4_upsize_state_bits(upsize_profile(plan, ti)) != *t.upsize)
        return fail("Upsize merge budget differs from its lowered state for " + t.name);
    }
  }
  // Packetized sources are exactly the AXI4 sources and clamped sources exactly those with a
  // route to a narrower window, with budgets matching an independent lowering of their splitters
  // and clamps (the clamp error mode only selects response data and adds no state, so it is not
  // needed here).
  for (unsigned si = 0; si < plan.sources.size(); ++si) {
    const auto &s = plan.sources[si];
    if (s.packets.has_value() != (s.protocol != Protocol::Axi4Lite))
      return fail("Packetized sources differ from the AXI4 sources");
    if (s.packets && axi4_packetizer_state_bits(packet_profile(plan, si)) != *s.packets)
      return fail("Packet splitter budget differs from its lowered state for " + s.name);
    const bool narrowing = std::ranges::any_of(plan.exchange.request.routes, [&](const auto &r) {
      if (!plan.per_endpoint || r.entry != s.name ||
          endpoint_word(plan, r.entry) <= endpoint_word(plan, r.exit))
        return false;
      const auto ti = plan.target_index(r.exit);
      const auto flow = r.target_path.value_or(0);
      return s.translation_target == r.exit ||
             std::ranges::any_of(
                 plan.targets[ti].mappings,
                 [&](const auto &m) { return m.flow == flow && !m.routes.empty(); }) ||
             std::ranges::any_of(plan.stripes, [&](const StripePlan &stripe) {
               return std::ranges::any_of(
                   stripe.members, [&](const auto &m) { return m.target == ti && m.flow == flow; });
             });
    });
    if (s.clamp.has_value() != narrowing)
      return fail("Width clamp sources differ from the narrowing routes");
    if (s.clamp && axi4_width_clamp_state_bits(clamp_profile(plan, si)) != *s.clamp)
      return fail("Width clamp budget differs from its lowered state for " + s.name);
  }
  if (std::ranges::any_of(plan.targets, [](const TargetPlan &t) {
        return t.protocol != Protocol::Axi4 && !dedicated_protocol(t.protocol);
      }))
    return fail("Invalid target protocol binding");
  auto ordered = order_cross_domain_graph(plan.graph);
  if (!ordered)
    return Status::failure(ordered.diagnostics());
  std::map<std::string, const CrossResource *> resources;
  if (std::ranges::any_of(plan.graph.resources,
                          [&](const auto &r) { return !resources.emplace(r.id, &r).second; }))
    return fail("Resource identities must be unique");
  // The graph is a fresh build from the plan.
  if ((clocked ? clocked_obligations(plan) : build_axi4_exchange_obligations(plan)) != plan.graph)
    return fail("Resources or waits differ from a fresh build of the plan");
  if (std::ranges::any_of(plan.graph.waits, [&](const auto &w) {
        return w.kind == CrossWaitKind::ReservedWrite && resources.at(w.to)->role != "burst_return";
      }))
    return fail("A reserved write requires a lifecycle-reserved return staging");
  return Status::success({});
}
} // namespace nocloom::detail
