#pragma once
#include "axi5_ports.hpp"
#include "logic.hpp"
#include <iterator>
#include <numeric>
#include <optional>
#include <vector>

namespace nocloom::detail {
namespace axi5 {
// An MPAM value of 11 or 14 bits in the other layout: PARTID zero-extends or keeps its low 9 bits,
// MPAM_NS stays in bit 0 and PMG in the top bit.
inline ValueId mpam_resize(logic::Logic &l, ValueId value, unsigned bits) {
  const auto from = l.width(value);
  if (from == bits)
    return value;
  const auto pmg = l.b.slice(value, from - 1, 1);
  const auto low = l.b.slice(value, 0, 10);
  return l.b.concat(pmg, bits > from ? l.b.concat(l.num(bits - from, 0), low) : low);
}
// The request attributes of a source, none without attribute bits. port(name, bits) reads an AXI5
// port of the address channel. A declared port exists even when no target takes its field. A source
// without MPAM ports sends MPAM_NS from AxPROT[1] (A12.1.3) and zero above it.
template <class Port>
std::optional<ValueId> source_attributes(logic::Logic &l, const Axi5Attributes &a,
                                         const Axi5RequestPorts &ports, ValueId prot,
                                         const Port &port) {
  const auto read = [&](bool present, const char *name, unsigned bits) {
    return present ? std::optional{port(name, bits)} : std::nullopt;
  };
  const auto nsaid = read(ports.nsaid, "nsaid", 4), pbha = read(ports.pbha, "pbha", 4);
  const auto subsystem = read(ports.subsystem_id, "subsysid", ports.subsystem_id);
  const auto mpam = read(ports.mpam, "mpam", ports.mpam);
  const auto trace = read(ports.trace, "trace", 1);
  const auto mmu_valid = read(ports.mmu_valid, "mmuvalid", 1);
  const auto mmu_secsid = read(ports.mmu_secsid, "mmusecsid", 1);
  const auto mmu_sid = read(ports.mmu_sid, "mmusid", ports.mmu_sid);
  const auto mmu_ssidv = read(ports.mmu_ssid, "mmussidv", 1);
  const auto mmu_ssid = read(ports.mmu_ssid, "mmussid", ports.mmu_ssid);
  const auto mmu_atst = read(ports.mmu_atst, "mmuatst", 1);
  const auto mmu_flow = read(ports.mmu_flow, "mmuflow", 2);
  std::vector<ValueId> fields;
  if (a.nsaid)
    fields.push_back(nsaid.value_or(l.num(4, 0)));
  if (a.pbha)
    fields.push_back(pbha.value_or(l.num(4, 0)));
  if (a.subsystem_id)
    fields.push_back(subsystem ? l.fit(*subsystem, a.subsystem_id)
                               : l.num(a.subsystem_id, ports.subsystem_value));
  if (a.mpam)
    fields.push_back(mpam ? mpam_resize(l, *mpam, a.mpam)
                          : l.b.concat(l.num(a.mpam - 1, 0), l.b.slice(prot, 1, 1)));
  if (a.trace)
    fields.push_back(trace.value_or(l.num(1, 0)));
  if (a.mmu_valid)
    fields.push_back(mmu_valid.value_or(l.num(1, ports.mmu_always_valid ? 1 : 0)));
  if (a.mmu_secsid)
    fields.push_back(mmu_secsid.value_or(l.num(1, 0)));
  if (a.mmu_sid)
    fields.push_back(mmu_sid ? l.fit(*mmu_sid, a.mmu_sid) : l.num(a.mmu_sid, 0));
  if (a.mmu_ssid) {
    if (mmu_ssid)
      fields.push_back(l.b.concat(l.fit(*mmu_ssid, a.mmu_ssid - 1), *mmu_ssidv));
    else
      fields.push_back(l.num(a.mmu_ssid, 0));
  }
  if (a.mmu_flow) {
    if (mmu_flow)
      fields.push_back(*mmu_flow);
    else if (mmu_atst)
      fields.push_back(l.b.concat(l.num(1, 0), *mmu_atst));
    else
      fields.push_back(l.num(2, mmu_flow_stall));
  }
  if (fields.empty())
    return std::nullopt;
  return std::accumulate(std::next(fields.begin()), fields.end(), fields.front(),
                         [&](ValueId block, ValueId field) { return l.b.concat(field, block); });
}
// The AXI5 request ports of a target from the attributes at bit `offset` of the request user field.
// emit(name, value) drives one port. A target port wider than its field takes zeros above it.
// Without a field, NSAID, PBHA, the subsystem ID and AxTRACE are zero and MPAM carries MPAM_NS from
// protection bit 1. `nonsecure` is set when the target sees a Non-secure request. NSAID is zero
// for every other request (IHI 0022 Issue L, A10.1.1, and Issue F, E2.13.1: a Secure request
// uses NSAID zero), and without `nonsecure` for all of them.
template <class Emit>
void target_attributes(logic::Logic &l, const Axi5Attributes &a, const Axi5RequestPorts &ports,
                       unsigned offset, ValueId user, ValueId protection,
                       std::optional<ValueId> nonsecure, Emit emit) {
  unsigned at = offset;
  const auto field = [&](unsigned bits) {
    const auto value = bits ? std::optional{l.b.slice(user, at, bits)} : std::nullopt;
    at += bits;
    return value;
  };
  const auto nsaid = field(a.nsaid), pbha = field(a.pbha);
  const auto subsystem = field(a.subsystem_id), mpam = field(a.mpam), trace = field(a.trace);
  const auto mmu_valid = field(a.mmu_valid), mmu_secsid = field(a.mmu_secsid);
  const auto mmu_sid = field(a.mmu_sid), mmu_ssid = field(a.mmu_ssid);
  const auto mmu_flow = field(a.mmu_flow);
  if (ports.nsaid)
    emit("nsaid", nsaid && nonsecure ? l.b.select(*nonsecure, *nsaid, l.num(4, 0)) : l.num(4, 0));
  if (ports.pbha)
    emit("pbha", pbha.value_or(l.num(4, 0)));
  if (ports.subsystem_id)
    emit("subsysid",
         subsystem ? l.fit(*subsystem, ports.subsystem_id) : l.num(ports.subsystem_id, 0));
  if (ports.mpam)
    emit("mpam", mpam ? mpam_resize(l, *mpam, ports.mpam)
                      : l.b.concat(l.num(ports.mpam - 1, 0), l.b.slice(protection, 1, 1)));
  if (ports.trace)
    emit("trace", trace.value_or(l.num(1, 0)));
  if (ports.mmu_valid)
    emit("mmuvalid", mmu_valid.value_or(l.num(1, ports.mmu_always_valid ? 1 : 0)));
  if (ports.mmu_secsid)
    emit("mmusecsid", mmu_secsid.value_or(l.num(1, 0)));
  if (ports.mmu_sid)
    emit("mmusid", mmu_sid ? l.fit(*mmu_sid, ports.mmu_sid) : l.num(ports.mmu_sid, 0));
  if (ports.mmu_ssid) {
    emit("mmussidv", mmu_ssid ? l.b.slice(*mmu_ssid, 0, 1) : l.num(1, 0));
    emit("mmussid", mmu_ssid ? l.fit(l.b.slice(*mmu_ssid, 1, a.mmu_ssid - 1), ports.mmu_ssid)
                             : l.num(ports.mmu_ssid, 0));
  }
  if (ports.mmu_atst)
    emit("mmuatst", mmu_flow ? l.b.slice(*mmu_flow, 0, 1) : l.num(1, 0));
  if (ports.mmu_flow)
    emit("mmuflow", mmu_flow.value_or(l.num(2, mmu_flow_stall)));
}
} // namespace axi5
} // namespace nocloom::detail
