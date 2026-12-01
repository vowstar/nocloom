#pragma once

namespace nocloom::detail {
// Own internal 2-bit MMU flow encoding carried in Axi5Attributes::mmu_flow:
// Stall (0), ATST (1), NoStall (2), PRI (3). v1 AxMMUATST maps 0->Stall and 1->ATST at the source.
inline constexpr unsigned mmu_flow_stall = 0;
inline constexpr unsigned mmu_flow_atst = 1;
inline constexpr unsigned mmu_flow_no_stall = 2;
inline constexpr unsigned mmu_flow_pri = 3;

// The AXI5 request attributes in the request user field (message.hpp point 13). They sit above the
// user flags and the AHB5 metadata, from low to high: NSAID, PBHA, the subsystem ID, MPAM, the
// trace bit (AxTRACE), the MMU request fields (mmu_valid, mmu_secsid, mmu_sid, mmu_ssid with SSIDV
// in bit 0, and the 2-bit mmu_flow), the read cache maintenance opcode, the domain and the write
// snoop bit. Each field has the width of its widest source, and a zero width omits it.
// The MPAM field keeps MPAM_NS in bit 0, PARTID above it and PMG
// in its top bit (IHI 0022 Issue L, A12.1.2). The domain field is AxDOMAIN. The snoop field is
// AWSNOOP bit 0 of a WriteUniqueFull that is one Regular cache line at its source. Domain and snoop
// are the two top fields. A field added later goes below domain.
struct Axi5Attributes {
  unsigned nsaid = 0, pbha = 0, subsystem_id = 0, mpam = 0, trace = 0;
  unsigned mmu_valid = 0, mmu_secsid = 0, mmu_sid = 0, mmu_ssid = 0, mmu_flow = 0;
  unsigned cmo = 0, domain = 0, snoop = 0;
  unsigned bits() const {
    return nsaid + pbha + subsystem_id + mpam + trace + mmu_valid + mmu_secsid + mmu_sid +
           mmu_ssid + mmu_flow + cmo + domain + snoop;
  }
  unsigned mmu_valid_offset() const { return nsaid + pbha + subsystem_id + mpam + trace; }
  unsigned mmu_flow_offset() const {
    return mmu_valid_offset() + mmu_valid + mmu_secsid + mmu_sid + mmu_ssid;
  }
  bool operator==(const Axi5Attributes &) const = default;
};
// The AXI5 request ports of one endpoint (docs/axi5.md). The defaults are the AXI4 ports.
struct Axi5RequestPorts {
  unsigned mpam = 0;            // AxMPAM bits: 0, 11 or 14
  unsigned subsystem_id = 0;    // AxSUBSYSID bits, 0..8
  unsigned subsystem_value = 0; // the AxSUBSYSID value of an initiator without the port
  bool nsaid = false, pbha = false, trace = false;
  bool prot = true, priv_inst = false, pas = false, cache = true;
  // Shareable transactions: AWDOMAIN and ARDOMAIN, and the four-bit AWSNOOP and ARSNOOP.
  bool domain = false, write_snoop = false, read_snoop = false;
  bool read_cmo = false;
  // Untranslated transactions (IHI 0022 Issue L chapter A13): AxMMUVALID (v3/v4), AxMMUSECSID
  // (v1..v4), AxMMUSID (0..32), AxMMUSSIDV + AxMMUSSID (0..20), AxMMUATST (v1) or AxMMUFLOW
  // (v2..v4). mmu_always_valid is true on v1/v2 sources and on v3/v4 targets reached only by
  // v1/v2 sources when the mmu_valid transport field is omitted.
  unsigned mmu_sid = 0, mmu_ssid = 0;
  bool mmu_valid = false, mmu_secsid = false, mmu_atst = false, mmu_flow = false;
  bool mmu_always_valid = false;
  // Atomic transactions: AWATOP[5:0] input on an initiator or output on a native target.
  bool atomic = false;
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
// drives the request signals zero and ignores the response ones. With trace the request's AxTRACE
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
