#pragma once
#include <algorithm>
#include <array>
#include <bit>

namespace nocloom::detail {
// Own internal 2-bit MMU flow encoding carried in Axi5Attributes::mmu_flow:
// Stall (0), ATST (1), NoStall (2), PRI (3). v1 AxMMUATST maps 0->Stall and 1->ATST at the source.
inline constexpr unsigned mmu_flow_stall = 0;
inline constexpr unsigned mmu_flow_atst = 1;
inline constexpr unsigned mmu_flow_no_stall = 2;
inline constexpr unsigned mmu_flow_pri = 3;

// Own internal read opcode classes carried in Axi5Attributes::cmo (read_op).
// Codes 0..3 match the two-bit read CMO encoding so networks without extended opcodes keep the
// exact same layout and generated RTL.
inline constexpr unsigned read_op_data = 0;
inline constexpr unsigned read_op_clean_shared = 1;
inline constexpr unsigned read_op_clean_invalid = 2;
inline constexpr unsigned read_op_make_invalid = 3;
inline constexpr unsigned read_op_clean_shared_persist = 4;
inline constexpr unsigned read_op_once_clean_invalid = 5;
inline constexpr unsigned read_op_once_make_invalid = 6;
inline constexpr unsigned read_op_read_shared = 7;
inline constexpr unsigned read_op_read_clean = 8;

// Own internal write opcode classes carried in Axi5Attributes::snoop (write_op).
// Codes 0..1 match the one-bit snoop field (Plain vs WriteUniqueFull) so networks without extended
// write opcodes keep the exact same layout and generated RTL.
inline constexpr unsigned write_op_plain = 0;
inline constexpr unsigned write_op_unique_full = 1;
inline constexpr unsigned write_op_cmo = 2;
inline constexpr unsigned write_op_write_ptl_cmo = 3;
inline constexpr unsigned write_op_write_full_cmo = 4;
inline constexpr unsigned write_op_unique_ptl_stash = 5;
inline constexpr unsigned write_op_unique_full_stash = 6;
inline constexpr unsigned write_op_stash_once_shared = 7;
inline constexpr unsigned write_op_stash_once_unique = 8;
inline constexpr unsigned write_op_prefetch = 9;
inline constexpr unsigned write_op_write_zero = 10;
inline constexpr unsigned write_op_invalidate_hint = 11;
inline constexpr unsigned write_op_no_snoop_full = 12;
inline constexpr unsigned write_op_deferrable = 13;
inline constexpr unsigned write_op_stash_translation = 14;
inline constexpr unsigned write_op_unstash_translation = 15;
inline constexpr unsigned write_op_write_back_full = 16;
inline constexpr unsigned write_op_write_evict_full = 17;

// Single-source-of-truth opcode encoding tables (IHI 0022 Issue L Tables A7.3 and A7.4).
// Both initiator decoding and outlet encoding derive their wire values from these tables.
struct ReadOpEntry {
  unsigned code;
  unsigned arsnoop;
  bool cmo;
};
inline constexpr std::array<ReadOpEntry, 9> read_op_table{{
    {read_op_data, 0, false},
    {read_op_clean_shared, 8, true},
    {read_op_clean_invalid, 9, true},
    {read_op_make_invalid, 13, true},
    {read_op_clean_shared_persist, 10, true},
    {read_op_once_clean_invalid, 4, false},
    {read_op_once_make_invalid, 5, false},
    {read_op_read_shared, 1, false},
    {read_op_read_clean, 2, false},
}};

struct WriteOpEntry {
  unsigned code;
  unsigned awsnoop;
  bool dataless;
  bool line_dataless;
  bool unique_id;
};
inline constexpr std::array<WriteOpEntry, 18> write_op_table{{
    {write_op_plain, 0, false, false, false},
    {write_op_unique_full, 1, false, false, false},
    {write_op_cmo, 6, true, true, false},
    {write_op_write_ptl_cmo, 10, false, false, false},
    {write_op_write_full_cmo, 11, false, false, false},
    {write_op_unique_ptl_stash, 8, false, false, false},
    {write_op_unique_full_stash, 9, false, false, false},
    {write_op_stash_once_shared, 12, true, true, false},
    {write_op_stash_once_unique, 13, true, true, false},
    {write_op_prefetch, 15, true, true, true},
    {write_op_write_zero, 7, true, true, true},
    {write_op_invalidate_hint, 18, true, true, true},
    {write_op_no_snoop_full, 1, false, false, false},
    {write_op_deferrable, 16, false, false, true},
    {write_op_stash_translation, 14, true, false, false},
    {write_op_unstash_translation, 17, true, false, true},
    {write_op_write_back_full, 3, false, false, false},
    {write_op_write_evict_full, 5, false, false, false},
}};

inline constexpr unsigned read_op_to_arsnoop(unsigned code) {
  return code < read_op_table.size() ? read_op_table[code].arsnoop : 0U;
}
inline constexpr bool is_read_cmo_op(unsigned code) {
  return code < read_op_table.size() && read_op_table[code].cmo;
}
inline constexpr unsigned write_op_to_awsnoop(unsigned code) {
  return code < write_op_table.size() ? write_op_table[code].awsnoop : 0U;
}
inline constexpr bool is_dataless_write_op(unsigned code) {
  return code < write_op_table.size() && write_op_table[code].dataless;
}
inline constexpr bool is_line_dataless_write_op(unsigned code) {
  return code < write_op_table.size() && write_op_table[code].line_dataless;
}
inline constexpr bool is_unique_id_write_op(unsigned code) {
  return code < write_op_table.size() && write_op_table[code].unique_id;
}

// The AXI5 request attributes in the request user field (message.hpp point 13). They sit above the
// user flags and the AHB5 metadata, from low to high: NSAID, PBHA, the subsystem ID, MPAM, the
// trace bit (AxTRACE), the MMU request fields (mmu_valid, mmu_secsid, mmu_sid, mmu_ssid with SSIDV
// in bit 0, and the 2-bit mmu_flow), the write-only ACE5-Lite attribute fields (cmo_type for
// AWCMO, stash_nid for {AWSTASHNIDEN, AWSTASHNID}, stash_lpid for {AWSTASHLPIDEN, AWSTASHLPID}),
// the read opcode field (cmo: 0, 2, 3 or 4 bits), the domain (2 bits) and the write opcode field
// (snoop: 0..5 bits). Each field has the width of its widest source, and a zero width omits it.
// The MPAM field keeps MPAM_NS in bit 0, PARTID above it and PMG in its top bit (IHI 0022 Issue L,
// A12.1.2). Domain and snoop are the two top fields.
struct Axi5Attributes {
  unsigned nsaid = 0, pbha = 0, subsystem_id = 0, mpam = 0, trace = 0;
  unsigned mmu_valid = 0, mmu_secsid = 0, mmu_sid = 0, mmu_ssid = 0, mmu_flow = 0;
  unsigned cmo_type = 0, stash_nid = 0, stash_lpid = 0;
  unsigned cmo = 0, domain = 0, snoop = 0;
  unsigned bits() const {
    return nsaid + pbha + subsystem_id + mpam + trace + mmu_valid + mmu_secsid + mmu_sid +
           mmu_ssid + mmu_flow + cmo_type + stash_nid + stash_lpid + cmo + domain + snoop;
  }
  unsigned mmu_valid_offset() const { return nsaid + pbha + subsystem_id + mpam + trace; }
  unsigned mmu_flow_offset() const {
    return mmu_valid_offset() + mmu_valid + mmu_secsid + mmu_sid + mmu_ssid;
  }
  unsigned cmo_type_offset() const { return mmu_flow_offset() + mmu_flow; }
  unsigned stash_nid_offset() const { return cmo_type_offset() + cmo_type; }
  unsigned stash_lpid_offset() const { return stash_nid_offset() + stash_nid; }
  unsigned cmo_offset() const { return stash_lpid_offset() + stash_lpid; }
  unsigned domain_offset() const { return cmo_offset() + cmo; }
  unsigned snoop_offset() const { return domain_offset() + domain; }
  bool operator==(const Axi5Attributes &) const = default;
};
// The AXI5 request ports of one endpoint (docs/axi5.md). The defaults are the AXI4 ports.
struct Axi5RequestPorts {
  unsigned mpam = 0;            // AxMPAM bits: 0, 11 or 14
  unsigned subsystem_id = 0;    // AxSUBSYSID bits, 0..8
  unsigned subsystem_value = 0; // the AxSUBSYSID value of an initiator without the port
  bool nsaid = false, pbha = false, trace = false;
  bool prot = true, priv_inst = false, pas = false, cache = true;
  // Shareable transactions: AWDOMAIN and ARDOMAIN, AWSNOOP (4 or 5 bits) and ARSNOOP (4 bits).
  bool domain = false, write_snoop = false, write_snoop_5 = false, read_snoop = false;
  bool read_cmo = false;
  bool write_cmo = false, write_plus_cmo = false, persist_cmo = false;
  bool stash_basic = false, stash_full = false, stash_nid = false, stash_lpid = false;
  bool prefetch = false, write_zero = false, write_no_snoop_full = false;
  bool invalidate_hint = false, deallocation = false, write_deferrable = false;
  bool unstash_translation = false, shareable_cache = false;
  // Untranslated transactions (IHI 0022 Issue L chapter A13): AxMMUVALID (v3/v4), AxMMUSECSID
  // (v1..v4), AxMMUSID (0..32), AxMMUSSIDV + AxMMUSSID (0..20), AxMMUATST (v1) or AxMMUFLOW
  // (v2..v4). mmu_always_valid is true on v1/v2 sources and on v3/v4 targets reached only by
  // v1/v2 sources when the mmu_valid transport field is omitted.
  unsigned mmu_sid = 0, mmu_ssid = 0;
  bool mmu_valid = false, mmu_secsid = false, mmu_atst = false, mmu_flow = false;
  bool mmu_always_valid = false;
  // Atomic transactions: AWATOP[5:0] input on an initiator or output on a native target.
  bool atomic = false;

  unsigned write_snoop_bits() const { return write_snoop ? (write_snoop_5 ? 5U : 4U) : 0U; }
  bool has_stash_translation() const { return stash_full && mmu_secsid; }
  bool any_extended_write_op() const {
    return write_cmo || write_plus_cmo || stash_basic || stash_full || prefetch || write_zero ||
           write_no_snoop_full || invalidate_hint || write_deferrable || unstash_translation ||
           shareable_cache;
  }
  bool any_extended_read_op() const {
    return (read_cmo && persist_cmo) || deallocation || shareable_cache;
  }
  bool any_extended_op() const { return any_extended_write_op() || any_extended_read_op(); }
  bool has_dataless_write() const {
    return write_cmo || stash_basic || stash_full || prefetch || write_zero || invalidate_hint ||
           unstash_translation;
  }
  bool has_local_ok_write() const {
    return stash_basic || stash_full || prefetch || invalidate_hint || unstash_translation ||
           shareable_cache;
  }
  bool has_write_op_windows() const {
    return write_cmo || write_plus_cmo || stash_basic || stash_full || prefetch || write_zero ||
           invalidate_hint || write_deferrable || unstash_translation || shareable_cache;
  }
  unsigned max_write_op() const {
    unsigned top = domain && write_snoop ? write_op_unique_full : 0U;
    if (write_cmo)
      top = std::max(top, write_op_cmo);
    if (write_plus_cmo)
      top = std::max(top, write_op_write_full_cmo);
    if (stash_basic || stash_full)
      top = std::max(top, write_op_stash_once_unique);
    if (prefetch)
      top = std::max(top, write_op_prefetch);
    if (write_zero)
      top = std::max(top, write_op_write_zero);
    if (invalidate_hint)
      top = std::max(top, write_op_invalidate_hint);
    if (write_no_snoop_full || shareable_cache)
      top = std::max(top, write_op_no_snoop_full);
    if (write_deferrable)
      top = std::max(top, write_op_deferrable);
    if (has_stash_translation())
      top = std::max(top, write_op_stash_translation);
    if (unstash_translation)
      top = std::max(top, write_op_unstash_translation);
    if (shareable_cache)
      top = std::max(top, write_op_write_evict_full);
    return top;
  }
  unsigned max_read_op() const {
    unsigned top = read_cmo ? read_op_make_invalid : 0U;
    if (read_cmo && persist_cmo)
      top = std::max(top, read_op_clean_shared_persist);
    if (deallocation)
      top = std::max(top, read_op_once_make_invalid);
    if (shareable_cache)
      top = std::max(top, read_op_read_clean);
    return top;
  }
  unsigned write_op_bits() const {
    const auto top = max_write_op();
    return top ? static_cast<unsigned>(std::bit_width(top)) : 0U;
  }
  unsigned read_op_bits() const {
    const auto top = max_read_op();
    return top ? static_cast<unsigned>(std::bit_width(top)) : 0U;
  }
  bool operator==(const Axi5RequestPorts &) const = default;
};
// Whether an initiator checks the AxSNOOP and AxDOMAIN pair of each request: with any of their
// ports. Its descriptor then keeps the result.
inline bool coherence_checked(const Axi5RequestPorts &ports) {
  return ports.domain || ports.write_snoop || ports.read_snoop;
}
// The AXI5 data side ports of one endpoint (docs/axi5.md): WUSER and the data part of RUSER, of
// `user` bits, WPOISON and RPOISON, WTRACE and RTRACE.
struct Axi5DataPorts {
  unsigned user = 0;
  bool poison = false, trace = false;
  bool any() const { return user || poison || trace; }
  bool operator==(const Axi5DataPorts &) const = default;
};
// The values an AXI5 initiator returns with each response of a request
// (docs/axi5.md#response-echoes): AxIDUNQ on BIDUNQ and RIDUNQ, AxLOOP on BLOOP and RLOOP. A target
// drives AxLOOP low. AxIDUNQ depends on the operation (Axi4OutletProfile::echo). The target
// outlet ignores the returned IDUNQ and LOOP signals. With trace the request's AxTRACE
// is stored too: BTRACE and RTRACE hold it OR the trace bits of the response. bits() is the width
// of one direction's stored value: the unique bit lowest, the loop value above it, the trace bit
// on top.
struct Axi5EchoPorts {
  bool unique = false;
  unsigned write_loop = 0, read_loop = 0;
  bool trace = false;
  unsigned loop(bool write) const { return write ? write_loop : read_loop; }
  unsigned bits(bool write) const { return (unique ? 1U : 0U) + loop(write) + (trace ? 1U : 0U); }
  bool operator==(const Axi5EchoPorts &) const = default;
};
// The group of bits beside each data byte (message.hpp point 20): the data user bits from bit 0,
// then the poison bit and the trace bit. The data_user payload field holds one group per byte,
// byte b's at bits() * b.
struct ByteGroups {
  unsigned user = 0; // transport.data_user_bits_per_byte
  bool poison = false, trace = false;
  unsigned bits() const { return user + (poison ? 1U : 0U) + (trace ? 1U : 0U); }
  unsigned poison_bit() const { return user; }
  unsigned trace_bit() const { return user + (poison ? 1U : 0U); }
  bool operator==(const ByteGroups &) const = default;
};
} // namespace nocloom::detail
