#pragma once

#include "nocloom/result.hpp"
#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace nocloom {
// Apb3 and Apb2 are dialects of the APB family: Apb3 keeps PREADY and PSLVERR
// but has no PPROT or PSTRB; Apb2 completes every access in a fixed
// zero-wait-state cycle and has no PREADY, PSLVERR, PPROT or PSTRB. Initiators
// may be Apb5, Apb4 or Apb3 (single transfers, 8, 16 or 32 data bits); Apb2 is never a
// valid initiator protocol. Axi4 is the full AXI4 burst profile. AhbLite
// is AMBA 3 AHB-Lite: a target outlet, or an initiator's subordinate port. Axi3 is an AMBA 3 AXI
// port of an initiator or a target: AXI4 bursts of at most 16 beats with WID and a two-bit AxLOCK.
// Axi5 is an AMBA AXI5 port (IHI 0022 Issue L) with AXI4 bursts and the properties of its
// Axi5Properties object. Ace5Lite is an ACE5-Lite port: an Axi5 port whose properties take the
// ACE5-Lite constraints of IHI 0022 Issue L, B2.1.2, with shareable transactions.
enum class Protocol {
  Apb4,
  Axi4Lite,
  Apb3,
  Apb2,
  Axi4,
  AhbLite,
  Axi3,
  Ahb5,
  Apb5,
  Wishbone,
  TlUl,
  TlUh,
  Axi5,
  Ace5Lite
};
namespace detail {
// Internal. The name of each protocol in a definition file, in the order of the manual. Every
// protocol serves a target; initiator is false for a protocol that does not serve an initiator.
struct ProtocolName {
  Protocol protocol;
  const char *name;
  bool initiator;
};
inline constexpr ProtocolName protocol_names[] = {
    {Protocol::Axi5, "axi5", true},          {Protocol::Ace5Lite, "ace5_lite", true},
    {Protocol::Axi4, "axi4", true},          {Protocol::Axi3, "axi3", true},
    {Protocol::Axi4Lite, "axi4_lite", true}, {Protocol::Apb5, "apb5", true},
    {Protocol::Apb4, "apb4", true},          {Protocol::Apb3, "apb3", true},
    {Protocol::Apb2, "apb2", false},         {Protocol::AhbLite, "ahb_lite", true},
    {Protocol::Ahb5, "ahb5", true},          {Protocol::Wishbone, "wishbone", true},
    {Protocol::TlUl, "tl_ul", true},         {Protocol::TlUh, "tl_uh", true}};
// The protocol names that an initiator, or a target, accepts, as in "axi4, axi3 or apb4".
inline std::string supported_protocols(bool initiator) {
  std::string list;
  for (const auto &p : protocol_names)
    if (p.initiator || !initiator)
      list += (list.empty() ? "" : ", ") + std::string(p.name);
  return list.replace(list.rfind(','), 1, " or");
}
} // namespace detail
enum class AddressUnit { Byte, Word };
enum class WishboneRetry { Error };
enum class WishboneCycles { Classic, Pipelined };
enum class TargetIdPolicy { Automatic, Fields, Folded, Pooled };
// Each endpoint zone has its own gate by default. Both zones must be gated to share one gate.
struct EndpointClockGates {
  bool protocol = true;
  bool transport = true;
  bool single_gate = false;
  bool operator==(const EndpointClockGates &) const = default;
};
// Which flip-flops get a reset pin. All (the default) resets every flip-flop; Minimal resets only
// the control ones, and a clock crossing's payload slots and receive register then keep their
// value through a reset. A crossing's reset-handshake Gray counts have no reset pin in either
// mode: they clear synchronously while their side's handshake enable is low, so they never change
// asynchronously with the announce the other side samples (see "Clocks and resets").
enum class ResetCoverage { All, Minimal };
// The paths of reads and writes through the network. Shared (the default): one request graph and
// one response graph carry both. Separate: reads and writes each take their own request and
// response graphs, with their own switches, arbiters, links, pipes and crossings, built from the
// one configured topology (see docs/read-write-paths.md).
enum class ReadWritePaths { Shared, Separate };
enum class Backend { Verilog2001 };
// How a register with a reset pin clears. Asynchronous (the default): at once while its reset is
// low. Synchronous: on a rising edge of its clock while its reset is low, synchronizer and reset
// release registers included; every clock gate then also passes its clock while its domain is in
// reset, and every clock must run while its reset is low (see "Clocks and resets").
enum class RegisterReset { Asynchronous, Synchronous };
// Arbitration of each switch output. FixedPriority requires a complete per-output list.
// LevelRoundRobin keeps one position per scheduling level.
enum class ArbitrationPolicy { RoundRobin, Fifo, RotatingPriority, FixedPriority, LevelRoundRobin };
// Endpoint direction. AXI ports omit AW/W/B for read-only and AR/R for write-only.
// Dedicated buses can share pins between both directions. See docs/protocols.md.
enum class Access { ReadWrite, ReadOnly, WriteOnly };
// Merge permits eligible narrow beats to merge regardless of AxCACHE.
// With MergeModifiable, each beat of an ordinary non-atomic narrow INCR with AxCACHE[1] and
// AxLOCK clear uses its own packet. Other requests follow the packet and width rules in
// docs/packets.md and docs/width-conversion.md. Only full AXI initiators select this option.
enum class NarrowBursts { Merge, MergeModifiable };
// Mapped FIXED bursts at dedicated targets. Reject fails the packet without a bus access.
// Under Single, each admitted beat is served separately at the repeated
// address. Physical transfer count depends on bus width and strobes: every read beat returns its
// own result, and a write answers one B that fails if any beat failed.
enum class FixedBursts { Reject, Single };
// Exclusive access at a target (AXI A7.2). None serves a permitted access as ordinary:
// a successful transfer returns OKAY, and writes obey their strobes. Network checks a
// reservation by owner. A mismatch makes no change to target bytes. On a healthy full AXI
// or AXI4-Lite port the write still issues with zero strobes. See docs/exclusive-access.md.
// Target: a full
// AXI (AXI5, ACE5-Lite, AXI4 or AXI3) or AHB5 target with its own monitor
// receives AxLOCK or HEXCL, and an exclusive access carries those flags in its
// target ID or HMASTER.
enum class ExclusiveAccess { None, Network, Target };
// Atomic transaction support on a target (AMBA AXI5 A6.4). None rejects a mapped atomic
// request locally. AXI returns SLVERR. TL-UH returns a denied AccessAckData.
// Network: the target adapter executes a read-modify-write sequence using
// ordinary AXI reads and writes for Normal memory on full AXI targets. Target sends AWATOP
// to AXI5 or ACE5-Lite, or ArithmeticData or LogicalData to TL-UH for supported operations.
// See docs/axi5-atomic.md.
enum class AtomicAccess { None, Network, Target };
// The reservations kept by a network monitor.
struct ExclusiveMonitorOptions {
  // 1 to min(16, owner values). Absent uses that upper bound.
  std::optional<unsigned> reservations = std::nullopt;
  // Reservation alignment in bytes, a power of two from 1 to 128. Default 1.
  unsigned granule_bytes = 1;
  bool operator==(const ExclusiveMonitorOptions &) const = default;
};

// Target attribute mapping. Each target attribute bit takes a
// constant or a flag the source burst carries, optionally inverted. Flags:
// bufferable AxCACHE[0], modifiable AxCACHE[1], allocate AxCACHE[2] on reads
// and AxCACHE[3] on writes, lookup AxCACHE[2] | AxCACHE[3], privileged
// AxPROT[0], nonsecure AxPROT[1], instruction AxPROT[2]. User drives a network
// user flag from bit `index` of the initiator's AxUSER, PAUSER or HAUSER
// (Initiator::user_flags only).
enum class AttributeSource {
  Zero,
  One,
  Bufferable,
  Modifiable,
  Allocate,
  Lookup,
  Privileged,
  Nonsecure,
  Instruction,
  User
};
struct AttributeBit {
  AttributeSource source = AttributeSource::Zero;
  bool invert = false;
  unsigned index = 0; // the AxUSER, PAUSER or HAUSER bit of AttributeSource::User

  bool operator==(const AttributeBit &) const = default;
};
// Bit i of each array drives bit i of the target signal: full AXI ARCACHE and
// AWCACHE, full AXI and AXI4-Lite AxPROT or APB5 and APB4 PPROT, and the AHB mapping m with
// HPROT = {m[3], m[2], m[1], ~m[0]}. A target uses the arrays of its protocol.
struct TargetAttributes {
  // Exclusive requests handled by AXI4 and AXI5 targets retain the incoming
  // AxCACHE on both channels, bypassing these two cache maps.
  std::array<AttributeBit, 4> read_cache{};
  std::array<AttributeBit, 4> write_cache{};
  std::array<AttributeBit, 3> prot{};
  std::array<AttributeBit, 4> hprot{};
  // The conventional AMBA mapping, and all-zero constants.
  static TargetAttributes amba() {
    using S = AttributeSource;
    TargetAttributes t;
    t.read_cache = {{{S::Bufferable}, {S::Modifiable}, {S::Allocate}, {S::Lookup}}};
    t.write_cache = {{{S::Bufferable}, {S::Modifiable}, {S::Lookup}, {S::Allocate}}};
    t.prot = {{{S::Privileged}, {S::Nonsecure}, {S::Instruction}}};
    t.hprot = {{{S::Instruction}, {S::Privileged}, {S::Bufferable}, {S::Modifiable}}};
    return t;
  }
  static TargetAttributes zero() { return {}; }
  bool operator==(const TargetAttributes &) const = default;
};
// One AxUSER, PAUSER or HAUSER bit of a target: the network user flag named `flag`, or the
// constant `value` when flag is empty, optionally inverted.
struct UserBit {
  std::string flag;
  bool value = false;
  bool invert = false;
  bool operator==(const UserBit &) const = default;
};

struct AddressWindow {
  // Global byte address interval [base, base + size). Validation checks addition overflow.
  std::uint64_t base = 0;
  std::uint64_t size = 0;
  bool operator==(const AddressWindow &) const = default;
};
// One address mapping of a target: the global interval [base, base + size) reaches the target at
// local byte address local_address + (address - base). A mapping is whole 4 KiB pages (base and
// local_address 4 KiB aligned), or a power-of-two sub-page of at least four bytes,
// aligned at both addresses. The target word and protocol can require a larger minimum.
struct AddressMapping {
  std::uint64_t base = 0;
  std::uint64_t size = 0;
  std::uint64_t local_address = 0;
  // The mode condition (docs/address-map.md#address-selectors): the mapping decodes only while
  // every named address selector has the given value. Empty decodes in every mode. A conditional
  // mapping is whole pages.
  std::map<std::string, bool> when = {};
  // The target flow the mapping reaches (Target::flows), 0 for a target of one flow.
  unsigned flow = 0;
  // The AxREGION value of a request that the mapping decodes, 0..15. A nonzero value needs
  // Target::region_port.
  unsigned region = 0;
  AddressWindow window() const { return {base, size}; }
  bool operator==(const AddressMapping &) const = default;
};
// One member of a striped address region: a target flow and its starting local byte address.
struct StripeMember {
  std::string target;
  unsigned flow = 0;
  std::uint64_t local_address = 0;
  bool operator==(const StripeMember &) const = default;
};
// A global interval [base, base + size) split into G = stripe_bytes stripes dealt round robin
// to N = members.size() target flows. N and G are powers of two; base and size are multiples of
// G * N; every member sees the compact local interval [local_address, local_address + size / N).
struct AddressStripe {
  std::string name;
  std::uint64_t base = 0;
  std::uint64_t size = 0;
  std::uint64_t stripe_bytes = 0;
  std::vector<StripeMember> members = {};
  // Optional cache-line size check (no hardware): power of two dividing stripe_bytes and base,
  // and no member local interval may alias another mapping or stripe member on that target flow.
  std::optional<std::uint64_t> line_bytes = std::nullopt;
  AddressWindow window() const { return {base, size}; }
  bool operator==(const AddressStripe &) const = default;
};
// An address input port, 1 to 32 bits wide; the name is the port name as written. Every source
// whose address decode depends on it is in clock_domain, which samples it.
struct AddressInput {
  std::string name;
  unsigned width = 1;
  std::string clock_domain;
  bool operator==(const AddressInput &) const = default;
};
// An address selector: true while every listed address input equals its value. The inputs it does
// not list do not matter; it lists at least one.
struct AddressSelector {
  std::string name;
  std::map<std::string, std::uint32_t> equals;
  bool operator==(const AddressSelector &) const = default;
};
// An active-low reset input port; the name is the port name as written.
struct ResetPort {
  std::string name;
  bool operator==(const ResetPort &) const = default;
};
// A test mode input port, active high; the name is the port name as written. While it is high,
// every clock gate of the domains that name it passes its clock.
struct TestPort {
  std::string name;
  bool operator==(const TestPort &) const = default;
};
// An active-high input marking the rising edges a domain uses.
// The name is the port name as written. Every enable port serves at least one domain.
struct EnablePort {
  std::string name;
  bool operator==(const EnablePort &) const = default;
};
// An ungate input port, active high; the name is the port name as written. While it is high,
// every clock gate of the domains that name it passes its clock.
struct UngatePort {
  std::string name;
  bool operator==(const UngatePort &) const = default;
};
// A library cell bound to a generated cell wrapper by module and pin names. Every other input
// pin of the cell is tied to a constant (tie: pin -> value); unlisted pins stay unconnected.
// clock_gate: a positive-edge integrated clock gating cell with an active-high enable and an
// optional test pin (without one, enable receives enable | test). synchronizer: a flip-flop
// (stages 1) the wrapper chains, or an integrated synchronizer of stages 2..10 used as is for
// chains of that length; its reset pin (active low unless reset_active_low is false) clears it.
struct ClockGateCell {
  std::string module, clock, enable;
  std::optional<std::string> test = std::nullopt;
  std::string output;
  std::map<std::string, bool> tie = {};
  bool operator==(const ClockGateCell &) const = default;
};
struct SynchronizerBinding {
  std::string module;
  unsigned stages = 1;
  std::string clock, data, reset;
  bool reset_active_low = true;
  std::string output;
  std::map<std::string, bool> tie = {};
  bool operator==(const SynchronizerBinding &) const = default;
};
struct TechnologyCells {
  std::optional<ClockGateCell> clock_gate = std::nullopt;
  std::optional<SynchronizerBinding> synchronizer = std::nullopt;
  bool operator==(const TechnologyCells &) const = default;
};
// A physical clock root shared by explicitly related domains. Equal periods do not imply a root.
struct ClockRoot {
  std::string name;
  std::string clock_port;
  std::optional<std::uint64_t> period_ps = std::nullopt;
  bool operator==(const ClockRoot &) const = default;
};
// One clock domain: its clock input port and the reset port that resets its
// flip-flops (several domains may share one reset port). Port names are used
// as written.
struct ClockDomain {
  std::string name;
  std::string clock_port;
  std::string reset_port;
  // The test port of the domain's clock gates; required when the network gates this domain,
  // which it does by default (Definition::clock_gating).
  std::optional<std::string> test_port = std::nullopt;
  // Optional whole period in ps for clocked graphs. A fixed chain takes its exact period.
  // A chain with an enable port takes a minimum edge spacing at least as large as the
  // bound from its root and ancestor declarations. Planning uses this value when given.
  std::optional<std::uint64_t> period_ps = std::nullopt;
  // False disables automatic region clock gates in this domain.
  bool gated = true;
  // Use one of every ratio parent edges, or clock_port edges without a parent.
  std::optional<unsigned> ratio = std::nullopt;
  // Use the rising edges marked by this input. Absent by default. Mutually exclusive with ratio.
  std::optional<std::string> enable_port = std::nullopt;
  // With clock_roots, every domain names a physical root.
  // A domain with ratio or enable_port also names a parent domain in the same root.
  std::optional<std::string> clock_root = std::nullopt, edge_parent = std::nullopt;
  // An optional active-high input that holds this domain's clock gates open.
  std::optional<std::string> ungate_port = std::nullopt;
  // By default, two registers on the input clock synchronize release of reset_port.
  // False drives the domain directly. The system must meet recovery and removal times.
  bool reset_synchronizer = true;
  // With link parity (TransportOptions::link_parity), the output that goes high when a parity
  // checker of this domain reports an error and stays high until reset. Required on, and allowed
  // only on, every domain that holds an endpoint or a switch.
  std::optional<std::string> parity_error_port = std::nullopt;
  bool operator==(const ClockDomain &) const = default;
};
// Asynchronous Gray-count FIFO options. depth is 2..22; synchronizer_stages is 2..10.
struct AsyncClockCrossing {
  std::optional<unsigned> depth = std::nullopt;
  std::optional<unsigned> synchronizer_stages = std::nullopt;
  std::optional<bool> reset_handshake = std::nullopt;
  bool operator==(const AsyncClockCrossing &) const = default;
};
// Related-clock buffered-count options. depth is 2..4; fast requires depth 2 and removes both
// local return registers, not the data buffer.
struct RelatedClockCrossing {
  std::optional<unsigned> depth = std::nullopt;
  bool fast = false;
  bool operator==(const RelatedClockCrossing &) const = default;
};
// Common-edge adapter options. The slow-side isolation pipe defaults on.
struct EdgeAlignedCrossing {
  bool slow_pipeline = true;
  bool operator==(const EdgeAlignedCrossing &) const = default;
};
using ClockCrossingOptions =
    std::variant<AsyncClockCrossing, RelatedClockCrossing, EdgeAlignedCrossing>;
// Overrides for every crossing whose sender is from_domain and whose receiver is to_domain.
// The default options are asynchronous; related modes require an explicit common-root plan.
struct ClockCrossing {
  std::string from_domain;
  std::string to_domain;
  ClockCrossingOptions options = AsyncClockCrossing{};
  ClockCrossing(std::string from, std::string to, ClockCrossingOptions mode = AsyncClockCrossing{})
      : from_domain(std::move(from)), to_domain(std::move(to)), options(std::move(mode)) {}
  ClockCrossing(std::string from, std::string to, std::optional<unsigned> depth,
                std::optional<unsigned> stages = std::nullopt,
                std::optional<bool> reset_handshake = std::nullopt)
      : ClockCrossing(std::move(from), std::move(to),
                      AsyncClockCrossing{depth, stages, reset_handshake}) {}
  bool operator==(const ClockCrossing &) const = default;
};
// Fixed network scheduling levels, 0..7; larger values have higher priority.
struct QosLevels {
  unsigned read = 0;
  unsigned write = 0;
  bool operator==(const QosLevels &) const = default;
};
// A source's bandwidth budget. Alone it holds new transfers back while the source has used more
// than burst_bytes beyond its rate; a started transfer completes. The budget counts request bytes.
// YAML requires one rate field. With both C++ fields absent the rate is zero.
struct QosShaper {
  std::optional<unsigned> bytes_per_1024_cycles{};  // 0..65535
  unsigned burst_bytes = 0;                         // 0..65535
  std::optional<unsigned> bytes_per_32768_cycles{}; // 0..2097151
  bool operator==(const QosShaper &) const = default;
};
// With a shaper: the budget picks the scheduling level instead of holding transfers back. A source
// that has used at most threshold_percent of burst_bytes takes under_level, otherwise over_level.
struct QosMarker {
  unsigned under_level = 0;       // 0..7
  unsigned over_level = 0;        // 0..7
  unsigned threshold_percent = 0; // 0..100
  bool operator==(const QosMarker &) const = default;
};
// Only axqos_map reads source AxQOS. Target::axqos_levels can drive target AxQOS from
// fixed, mapped or marked request levels.
struct InitiatorQos {
  QosLevels levels{};
  // Absent: requests enter the network without a bandwidth budget.
  std::optional<QosShaper> shaper = std::nullopt;
  // Needs a shaper and excludes fixed levels.
  std::optional<QosMarker> marker = std::nullopt;
  // A full AXI (axi5, ace5_lite, axi4 or axi3) initiator's AxQOS map: entry q is the scheduling
  // level (0..7) of a burst
  // whose AWQOS or ARQOS is q. Its length (2, 4, 8 or 16) sets the AWQOS and ARQOS port width
  // (1..4 bits) and its entries never decrease. Empty: no AxQOS ports. It excludes the fixed
  // levels, the shaper and the marker.
  std::vector<unsigned> axqos_map{};
  // Whether the budget holds transfers back, or picks levels.
  bool holds() const { return shaper.has_value() && !marker.has_value(); }
  bool picks() const { return marker.has_value(); }
  bool operator==(const InitiatorQos &) const = default;
};
// None wires through. Forward registers valid and payload. Backward registers ready.
// Full registers both with two slots. Half uses one slot and transfers every two clocks.
enum class PipeSlice { None, Forward, Backward, Full, Half };

// A pipe clocked at one end of a link or at an endpoint.
struct LinkPipeline {
  PipeSlice slice = PipeSlice::None;
  // A static input that bypasses the forward slot. Empty means no bypass input.
  std::string bypass_port{};
  // False uses the region clock. True keeps the slice on the domain clock.
  bool ungated = false;
  constexpr bool forward_stage() const {
    return slice == PipeSlice::Forward || slice == PipeSlice::Full || slice == PipeSlice::Half;
  }
  constexpr bool backward_stage() const {
    return slice == PipeSlice::Backward || slice == PipeSlice::Full || slice == PipeSlice::Half;
  }
  constexpr unsigned slot_count() const {
    return slice == PipeSlice::Full ? 2U : slice == PipeSlice::None ? 0U : 1U;
  }
  bool operator==(const LinkPipeline &) const = default;
};
// Pipe positions in an initiator endpoint.
struct InitiatorPipes {
  // The default registers AWREADY, WREADY and ARREADY.
  LinkPipeline request{.slice = PipeSlice::Backward};
  // One shared pipe with a scheduling marker, otherwise one per direction after packet splitting
  // and width conversion. No slice by default.
  LinkPipeline packets{};
  // An optional forward stage after read/write merge and burst admission.
  bool issue = false;
  // The default registers R and B in the initiator engine. Full also registers their ready inputs.
  LinkPipeline response{.slice = PipeSlice::Forward};
  bool operator==(const InitiatorPipes &) const = default;
};
// Pipe positions in a target endpoint.
struct TargetPipes {
  // Network exit. No slice by default.
  LinkPipeline arrival{};
  // An optional forward stage before the direction split.
  bool dispatch = false;
  // After response merge. No slice by default.
  LinkPipeline response{};
  // The default registers AW, W and AR in the outlet. Full also registers their ready inputs.
  LinkPipeline request{.slice = PipeSlice::Forward};
  bool operator==(const TargetPipes &) const = default;
};
// A closed interval of source AxIDs assigned to a declared route class.
struct IdRange {
  unsigned first = 0, last = 0;
  std::string route_class;
  bool operator==(const IdRange &) const = default;
};
// AHB5 interface properties. A zero HMASTER width omits its port. The user ports use the endpoint
// fields: user_width or user (HAUSER), data_user_width (HWUSER and HRUSER) and
// response_user_width (HBUSER).
struct Ahb5Properties {
  unsigned hprot_width = 4;   // 4 or 7 protection bits
  bool hnonsec = false;       // include the HNONSEC port
  unsigned hmaster_width = 0; // 0..32, carried with the request
  // Initiators only: the HEXCL input and the HEXOKAY output. A target has these ports with
  // Target::exclusive set to ExclusiveAccess::Target.
  bool exclusive = false;
  bool operator==(const Ahb5Properties &) const = default;
};
// AXI5 interface properties of an axi5 or ace5_lite endpoint (IHI 0022 Issue L, table B2.4). On
// axi5 the defaults add no port, and an endpoint without the object takes them. docs/axi5.md maps
// each field to its property name and states which values the network accepts.
enum class Axi5Mpam { None, PartId9, PartId12 };
enum class Axi5Tagging { None, Basic, Simplified, Standard };
enum class Axi5InterfaceCheck { None, Data, All };
enum class Axi5Untranslated { None, V1, V2, V3, V4 };
enum class Axi5CacheStash { None, Basic, Full };
enum class Axi5Dvm { None, Receiver };
enum class Axi5FlowControl { Ready, Credited };
struct Axi5Properties {
  // Request attributes that go with each packet to the target.
  Axi5Mpam mpam = Axi5Mpam::None;
  unsigned subsystem_id_width = 0; // 0..8
  // The AxSUBSYSID value of an initiator without the port (subsystem_id_width 0), 0..255.
  std::optional<unsigned> subsystem_id = std::nullopt;
  bool nsaid = false, pbha = false, trace = false, poison = false;
  // Values that an initiator stores and returns with the response.
  bool unique_id = false;
  unsigned write_loop_width = 0, read_loop_width = 0; // 0..8
  // Protection and memory attribute ports.
  bool prot = true, priv_inst = false, cache = true;
  unsigned pas_width = 0; // 0 or 1 on AXI5, 0 on ACE5-Lite.
  // Shareable transactions: AxDOMAIN ports, and AxSNOOP ports (AWSNOOP 0, 4 or 5 bits;
  // ARSNOOP 0 or 4 bits). Absent takes the protocol default: false and 0 on axi5, true and 4 on
  // ace5_lite.
  std::optional<bool> shareable = std::nullopt;
  std::optional<unsigned> write_snoop_width = std::nullopt, read_snoop_width = std::nullopt;
  // Atomic transactions (AWATOP, IHI 0022 A6.4). Absent defaults to false on an initiator and
  // follows Target::atomic == AtomicAccess::Target on a target.
  std::optional<bool> atomic = std::nullopt;
  unsigned cache_line_bytes = 64;
  // Constraints that the validator checks.
  bool consistent_decerr = false, regular_only = false, wrap_line_only = false;
  bool no_fixed_bursts = false, device_normal_independence = false;
  unsigned max_transaction_bytes = 4096;
  // Other interface properties.
  bool wakeup = false, qos_accept = false, busy = false, read_chunking = false;
  Axi5Tagging mte = Axi5Tagging::None;
  // Odd parity on the physical AXI5 port. Data covers only WDATA and RDATA.
  Axi5InterfaceCheck interface_check = Axi5InterfaceCheck::None;
  Axi5Untranslated untranslated = Axi5Untranslated::None;
  unsigned sid_width = 0, ssid_width = 0; // AxMMUSID 0..32, AxMMUSSID 0..20 (+ AxMMUSSIDV)
  bool mmu_flow = false;                  // MMUFLOW_Present: AxMMUATST (v1) or AxMMUFLOW (v2+)
  bool unstash_translation = false;       // UnstashTranslation_Transaction (AWSNOOP opcode)
  bool rme = false, gdi = false, mec = false;
  Axi5CacheStash cache_stash = Axi5CacheStash::None;
  bool stash_nid = false, stash_lpid = false; // STASHNID_Present and STASHLPID_Present
  bool cmo_on_read = false; // Cache maintenance on AR and R, with read_snoop_width defaulting to 4.
  bool cmo_on_write = false, write_plus_cmo = false;
  bool persist_cmo = false, storage_cmo = false;
  bool prefetch = false, write_zero = false, write_deferrable = false;
  bool write_no_snoop_full = false, invalidate_hint = false, deallocation = false;
  bool shareable_cache = false, coherency_connection = false, act = false;
  Axi5Dvm dvm = Axi5Dvm::None;
  Axi5FlowControl flow_control = Axi5FlowControl::Ready;
  bool operator==(const Axi5Properties &) const = default;
};
struct Initiator {
  std::string name;
  std::string clock_domain;
  // Absent inherits the global address width.
  std::optional<unsigned> address_width = std::nullopt;
  // Required: axi5, ace5_lite, axi4, axi3, a single-beat axi4_lite, apb5, apb4 or apb3 ingress,
  // an ahb_lite (AHB-Lite) or ahb5 ingress, or wishbone, tl_ul or tl_uh. An axi3 initiator
  // follows the axi4
  // rules with len_width 0..4. An APB initiator is 8, 16 or 32 bits wide and
  // sets none of id_width, len_width, access, narrow_bursts or max_outstanding above one. An AHB
  // initiator is 32 to 1024 bits wide under the AXI4 width rules and sets none of them either.
  std::optional<Protocol> protocol = std::nullopt;
  // Required. Full AXI and AHB use 32, 64, 128, 256, 512 or 1024 bits.
  // AXI4-Lite, Wishbone and TileLink use 32 or 64 bits. APB uses 8, 16 or 32.
  std::optional<unsigned> data_width = std::nullopt;
  // Full AXI (AXI5, ACE5-Lite, AXI4 and AXI3) sources only: the AxID port width, 0..16 (absent
  // 4), and the AxLEN
  // port width, 0..8 (AXI3 0..4; absent 4). The network widens its own ID and length
  // fields to the widest source and the longest packet.
  std::optional<unsigned> id_width = std::nullopt;
  std::optional<unsigned> len_width = std::nullopt;
  std::optional<Access> access = std::nullopt;
  // Absent means NarrowBursts::Merge.
  std::optional<NarrowBursts> narrow_bursts = std::nullopt;
  // Bursts this source keeps in flight, reads and writes together, 1..64; absent
  // inherits transport.max_outstanding. Above one, the bursts of one AXI ID in
  // flight on a direction go to one target (or complete locally) and answer
  // in issue order; a burst whose ID is bound to another destination waits
  // until that ID has no burst in flight. Different IDs may go to different
  // targets and answer in any order. An AXI4-Lite source carries no AXI ID: all
  // its transactions of a direction share one ordering key, so they pipeline to
  // one destination and wait to change it. Combines with exclusive access
  // support, clocked graphs, packets and width conversion, including
  // per-target widths. A conversion that needs several pieces or a local
  // error drains earlier responses and excludes later packets until complete.
  // The ordinary splitter has four counted packet credits per direction. Source WRAP read
  // replay can use one context per source slot. A no-split replay path does not charge the
  // ordinary piece counter (docs/packets.md#split-packet-limit). Every full AXI and
  // AXI4-Lite source also keeps at most n = max_outstanding transactions in
  // flight, reads and writes together: a burst takes one entry as its first
  // packet leaves and holds it until the last packet of its response arrives
  // back, however many packets the burst was cut into, and each single-beat
  // piece of a narrow-split burst takes one of its own. Bursts completed
  // locally take none.
  std::optional<unsigned> max_outstanding = std::nullopt;
  // Entries of the source's ID table, shared by reads and writes. A full AXI (AXI5, ACE5-Lite,
  // AXI4 or AXI3) source has
  // {direction, AXI ID} keys and, with max_outstanding above one, accepts 1..min(max_outstanding,
  // directions * 2^ID width). An AXI4-Lite source has only direction keys and accepts
  // 1..min(max_outstanding, directions): one entry makes its reads and writes mutually exclusive;
  // two is its unconstrained bound. Absent inherits transport.id_table_entries, else the bound
  // (the table never fills). A new key waits while every entry is busy. On a shared full AXI
  // request path, a selected request can hold the other direction. Separate paths wait at the
  // entry of their own direction. An entry frees as its last response reaches the source.
  std::optional<unsigned> id_table_entries = std::nullopt;
  // Full AXI (AXI5, ACE5-Lite, AXI4 or AXI3) or AHB (AHB-Lite or AHB5) sources to full AXI
  // targets at least as wide as the network, or all 32-bit APB, on one clock or placed on
  // several. Burst capacities and packets keep their ordinary limits; switch outputs arbitrate
  // by the inherited level carried for each packet (docs/scheduling.md#inherited-level-rules).
  // Each level is 0..7. All zero is the default scheduling. A shaper or a marker needs a 32-bit
  // APB (apb5, apb4 or apb3) or full AXI initiator; an APB initiator with a marker has no
  // packets or issue pipes.
  InitiatorQos qos{};
  InitiatorPipes pipes{};
  // A reachable target for misses routed to an outlet. Local responses bypass it. Absent: the
  // target of the smallest reached aligned block that starts inside the source's address space.
  // Equal sizes take the lowest block address, then the target name.
  std::optional<std::string> default_target = std::nullopt;
  // AXI5/ACE5-Lite untranslated transactions: requests that need translation go to this target
  // with their complete initiator address, regardless of the physical address map.
  std::optional<std::string> translation_target = std::nullopt;
  // AXI5, ACE5-Lite, AXI4, AXI3 and AXI4-Lite sources: the AWUSER and ARUSER port width, 1..256;
  // absent has no port. APB5 PAUSER and AHB5 HAUSER have 0..128 bits; absent or zero omits the
  // port.
  std::optional<unsigned> user_width = std::nullopt;
  // With transport.user_flags, every source drives every flag (and no other): from an AxUSER,
  // PAUSER or HAUSER bit (AttributeSource::User), an AxCACHE or AxPROT flag of the burst, or a
  // constant, optionally inverted. An APB source carries AxCACHE 0 and its PPROT, an AHB source
  // its HPROT mapping.
  std::map<std::string, AttributeBit> user_flags = {};
  // With ErrorLogging::audit_flags, the driver of each flag, in the form of user_flags.
  std::map<std::string, AttributeBit> audit_flags = {};
  // AXI5, ACE5-Lite, AXI4, AXI3 and AXI4-Lite sources: the BUSER and RUSER port width, 1..256;
  // absent has no port. APB5 PBUSER and AHB5 HBUSER have 0..16 bits. Absent or zero omits the
  // port.
  // They carry the low transport.response_user_bits of the response user field, zero above.
  std::optional<unsigned> response_user_width = std::nullopt;
  // Data user port width for APB5 (PWUSER and PRUSER), AHB5 (HWUSER and HRUSER) and AXI5
  // (WUSER and upper RUSER). Zero omits the ports; nonzero equals data bytes times
  // transport.data_user_bits_per_byte.
  unsigned data_user_width = 0;
  // Static source routing classes, at most 32. Their declaration indexes are source_path values
  // in connectivity and explicit routes. Empty means one direct class. With declared classes,
  // default_class is required and receives IDs outside id_ranges. Each class must be reachable.
  // Ranges of different classes must not overlap. A zero-bit ID permits only one class.
  std::vector<std::string> route_classes = {};
  std::optional<std::string> default_class = std::nullopt;
  std::vector<IdRange> id_ranges = {};
  std::optional<Ahb5Properties> ahb5 = std::nullopt;
  // Axi5 and Ace5Lite only. Absent takes the defaults.
  std::optional<Axi5Properties> axi5 = std::nullopt;
  // By default, the zones have separate gates. An override requires a gated domain.
  std::optional<EndpointClockGates> clock_gating = std::nullopt;
  // Wishbone requires an explicit address unit. Only targets accept retry: error.
  std::optional<AddressUnit> address_unit = std::nullopt;
  std::optional<WishboneRetry> retry = std::nullopt;
  std::optional<WishboneCycles> cycles = std::nullopt;
  // Optional CTI/BTE on classic Wishbone. Omission and false omit the ports.
  std::optional<bool> burst_tags = std::nullopt;
  // TileLink source defaults to 4 bits on an initiator.
  // A zero width omits the port. Size defaults to 2 bits for TL-UL and 3 for TL-UH.
  // Sink defaults to 0 bits.
  std::optional<unsigned> source_width = std::nullopt;
  std::optional<unsigned> size_width = std::nullopt;
  std::optional<unsigned> sink_width = std::nullopt;
  // TL-UL permits its data word size (4 bytes for 32-bit, 8 bytes for 64-bit). TL-UH initiators
  // permit powers of two from 4 to 4096, default 64.
  std::optional<unsigned> max_transfer_bytes = std::nullopt;
  // TL-UH initiators only. True admits ArithmeticData and LogicalData messages of 1, 2, 4 or 8
  // bytes (TileLink 1.8.1 sections 8.2.1 and 8.2.2) and sends them as atomic transactions.
  // Absent and false answer every atomic message locally with a denied AccessAckData.
  std::optional<bool> atomic = std::nullopt;
  // AXI5, ACE5-Lite, AXI4, AXI3 and AXI4-Lite only. True maps decode, target and translation
  // failures to SLVERR. Eligible WriteDeferrable responses retain DEFER and UNSUPPORTED. Omission
  // and false preserve DECERR.
  std::optional<bool> slverr_only = std::nullopt;
  bool operator==(const Initiator &) const = default;
};
// Action taken when a target watchdog expires.
enum class TimeoutAction {
  Report, // Latch status. Packet-context TileLink targets continue processing.
  Error,  // Complete failed work locally under the rules below.
};
// Each watchdog counts consecutive target clock cycles waiting for its protocol handshake.
// See docs/timeout-and-progress.md for the wait and drain rules of each adapter.
// Report allows held responses to leave. Except on packet-context TileLink targets, unanswered
// and later requests receive no new response.
// Error preserves window decode failures. A mapped network exclusive write without a reservation
// match returns OKAY. A matching write returns SLVERR. Neither write accesses the failed target.
struct TargetTimeout {
  unsigned cycles = 0; // Target clock cycles, 16..1048576.
  TimeoutAction on_expiry = TimeoutAction::Report;
  bool operator==(const TargetTimeout &) const = default;
};
// Read and write quotas for one read-write AXI4 or AXI3 target.
struct TargetCapacitySplit {
  unsigned reads = 0;
  unsigned writes = 0;
  bool operator==(const TargetCapacitySplit &) const = default;
};
struct Target {
  std::string name;
  std::string clock_domain;
  // At least one mapping unless the target is a member of an address stripe region. Where global
  // intervals overlap the smaller aligned block decodes (docs/address-map.md#target-mappings);
  // local intervals of one target may overlap.
  std::vector<AddressMapping> mappings;
  // Local address port; every mapping's local interval must fit.
  std::optional<unsigned> address_width = std::nullopt;
  // Required: axi5, ace5_lite, axi4, axi3 (an AXI4 target with len_width 4, WID and a two-bit
  // AxLOCK), or a dedicated ahb_lite, ahb5, apb5, apb4, apb3, apb2, axi4_lite, wishbone, tl_ul
  // or tl_uh port.
  std::optional<Protocol> protocol = std::nullopt;
  // Full AXI omits AW/W/B on read-only targets and AR/R on write-only targets.
  // A refused ordinary data write consumes W and returns one SLVERR. A refused ordinary
  // read returns SLVERR and zero data on each beat. Dataless operations follow their opcode
  // rules in docs/ace5-lite-opcodes.md.
  std::optional<Access> access = std::nullopt;
  // Required: APB 8, 16 or 32 bits; other targets 32, 64,
  // 128, 256, 512 or 1024 bits (AxSIZE 7,
  // 128 bytes, is the widest AXI beat). AXI4-Lite, Wishbone and TileLink use 32
  // or 64 bits. APB targets use a 32-bit internal container and
  // split each beat into enabled physical words, gathering its read response.
  // The route can merge eligible narrow bursts into full AXI or AHB target words. See
  // docs/width-conversion.md for packing, native narrow accesses and width limits.
  std::optional<unsigned> data_width = std::nullopt;
  // Required on full AXI (AXI5, ACE5-Lite, AXI4 and AXI3), AXI4-Lite, APB5, APB4 and AHB
  // targets (TargetAttributes::amba() is the conventional mapping); APB3, APB2, Wishbone and
  // TileLink targets have none.
  std::optional<TargetAttributes> attributes = std::nullopt;
  // Full AXI target AxID width is 0..31. The default is 4 for a single entry without target
  // exclusives or target atomics. Other targets derive the width (docs/width-conversion.md).
  // AxLEN width is 4..8 (AXI3 requires 4), default 4. It bounds the target's packets
  // to 2^len_width target words (at most 4 KiB) and its WRAP to 16 words.
  std::optional<unsigned> id_width = std::nullopt;
  std::optional<unsigned> len_width = std::nullopt;
  // AXI4, AXI5 and ACE5-Lite targets only. True completes one read before another ID's data.
  // False allows interleaving. Absent derives the behavior from the interface.
  std::optional<bool> read_interleaving_disabled = std::nullopt;
  // AXI4, AXI5 and ACE5-Lite targets only. Target words kept together at an ID change, 1, 2, 4 or
  // 8, up to 32 bytes.
  // An explicit block size enables interleaving unless read_interleaving_disabled is true.
  std::optional<unsigned> read_block_words = std::nullopt;
  // Dedicated APB, AXI4-Lite, AHB, Wishbone and TileLink targets; absent
  // means Reject. Full AXI targets reject this field and receive supported FIXED bursts
  // within the route's width and packet limits (docs/width-conversion.md).
  std::optional<FixedBursts> fixed_bursts = std::nullopt;
  // AHB targets only; absent means true. False never drives HBURST
  // INCR: a packet of another length goes out as INCR16, INCR8, INCR4 and
  // SINGLE blocks that stay inside its 1 KiB boundary and the window. The
  // NONSEQ of the next block follows the last transfer of a block directly when
  // it is ready. Otherwise the bus shows IDLE. False makes every write SINGLE.
  std::optional<bool> undefined_length_bursts = std::nullopt;
  // AHB targets only; 1 or 2, absent means 1. One bit is the AMBA 3
  // AHB-Lite and AHB5 HRESP (0 OKAY, 1 ERROR). Two bits are the AMBA 2 AHB
  // HRESP[1:0] (OKAY, ERROR, RETRY, SPLIT) for AMBA 2 subordinates. ERROR
  // answers SLVERR. RETRY and SPLIT cancel the next address and fail the current
  // packet. The adapter does not retry.
  std::optional<unsigned> hresp_width = std::nullopt;
  // Optional watchdog. APB2 rejects it. TileLink accepts Report only.
  // See TargetTimeout and docs/timeout-and-progress.md for responses and bus activity after expiry.
  std::optional<TargetTimeout> timeout = std::nullopt;
  // Bursts a full AXI target keeps in flight: 1..16, 32, 64 or 128 on AXI4 and AXI3 targets, and
  // 1..16 on AXI5 and ACE5-Lite targets. Reads and writes share one pool unless capacity_split
  // sets separate read and write limits. For a dedicated AXI4-Lite target, packets of one
  // direction in flight at once, 1..256 (a direction change waits for every earlier packet's
  // response; words can issue back to back when the channels and response storage are ready).
  // TileLink targets keep 1..16 packet contexts. Pipelined Wishbone targets keep 1..16 accepted
  // requests. Absent means 1. APB, AHB and classic Wishbone accept only 1.
  // Tagged Wishbone can queue another write. Back-to-back APB can queue a write and hold a
  // completed response for the network. Full AXI admits a head only with
  // room. Normal completion uses the final response, including the network tail of a standalone
  // read merger. A report timeout can reclaim the entry silently. Reads and writes can overlap
  // across target IDs. Read data follows the target's interleaving rules. See
  // docs/width-conversion.md for narrow burst packing. On a row table, a selected width merger
  // shares the outlet storage. Eligible AXI4 initiators can replay packed WRAP reads from their
  // source contexts. AXI4-Lite and APB sources reach it with AxID 0. Packets each occupy one pool
  // entry, independently of the source's original burst capacity and its split-packet limit, which
  // is four counted packets in flight for each direction (docs/packets.md#split-packet-limit).
  std::optional<unsigned> max_outstanding = std::nullopt;
  // Optional split of a read-write AXI4 or AXI3 target's pool. The counts must each be at
  // least 1 and sum to max_outstanding. A split has no shared last-entry turn.
  std::optional<TargetCapacitySplit> capacity_split = std::nullopt;
  // Shared start-word stores in an interleaved AXI4 target merge, 1..max_outstanding.
  // An unaligned multi-word WRAP read waits for a free store at admission. See
  // docs/width-conversion.md#wrap-start-words for eligible paths and the default count.
  std::optional<unsigned> wrap_start_words = std::nullopt;
  // Exclusive access support; absent means ExclusiveAccess::None.
  // Network needs a read-write target; Target needs a read-write full AXI (AXI5, ACE5-Lite,
  // AXI4 or AXI3) or AHB5 target. A target with exclusive access needs at least one reaching
  // read-write full AXI source or AHB5 source with ahb5.exclusive set.
  std::optional<ExclusiveAccess> exclusive = std::nullopt;
  // Atomic transaction support (AXI5 A6.4); absent means AtomicAccess::None.
  // Target needs a read-write axi5 or ace5_lite target without folded or pooled target IDs,
  // or a tl_uh target.
  // Network needs a read-write full AXI target.
  std::optional<AtomicAccess> atomic = std::nullopt;
  // Network monitors only. Absent uses ExclusiveMonitorOptions defaults.
  std::optional<ExclusiveMonitorOptions> exclusive_monitor = std::nullopt;
  // Distinct transport.user_flags naming the owner. The first name in lexical order is its low bit.
  // Empty uses the initiator and AxID for a network monitor. Target monitors require flags.
  // A target AXI monitor uses the initiator, its AxID and the flags that change there when
  // flags could alias and the port has room. A narrower port checks the last reader of a shared ID.
  std::vector<std::string> exclusive_owner_flags = {};
  // APB targets only. True permits consecutive SETUP/ACCESS pairs
  // when requests and response capacity are available; the packet capacity
  // stays one per direction. Absent or false preserves the default idle
  // cycle between accesses.
  std::optional<bool> apb_back_to_back = std::nullopt;
  // AXI4, AXI5 and ACE5-Lite targets: AWREGION and ARREGION ports that carry the
  // AddressMapping::region of
  // the mapping each request hits.
  bool region_port = false;
  // AXI4, AXI5 and ACE5-Lite targets: AWQOS and ARQOS ports. Entry L is the AxQOS value, 0..15,
  // of a request
  // at scheduling level L; eight entries that never decrease. A request without a level takes
  // entry 0. Empty has no port.
  std::vector<unsigned> axqos_levels = {};
  // Every target protocol; absent means false. True marks reads (and writes) with side effects:
  // a full AXI or AHB source shapes an admitted ordinary INCR with AxCACHE[1] and AxLOCK clear
  // into naturally aligned power-of-two packet blocks when its start lies in this target.
  // The source gathers read responses. The target still uses its physical transfer granularity.
  // TL-UH and multi-context TL-UL targets also use exact blocks for the WRAP tail and head runs.
  std::optional<bool> read_side_effects = std::nullopt;
  // AXI5, ACE5-Lite, AXI4, AXI3 and AXI4-Lite targets: the AWUSER and ARUSER port, bit i from
  // user[i] (1..256 bits). APB5 PAUSER and AHB5 HAUSER take 0..128 bits. Empty has no port.
  // Every packet of a burst carries the flags its source drove.
  std::vector<UserBit> user = {};
  // AXI5, ACE5-Lite, AXI4, AXI3 and AXI4-Lite targets: the BUSER and RUSER port width, 1..256;
  // absent has no port
  // (the response user field is zero). A response packet carries the user of its first R beat, or
  // of the B, in the low transport.response_user_bits. APB5 uses PBUSER with 0..16
  // bits, absent or zero omits the port. Its packet carries the first completed access's PBUSER.
  // A timeout write response carries zero. Timeout read responses retain the packet's first value.
  // AHB5 HBUSER has 0..16 bits and also uses the first completed access. AHB5 error completions
  // and local responses supply zero.
  std::optional<unsigned> response_user_width = std::nullopt;
  // Data user port width for APB5 (PWUSER and PRUSER), AHB5 (HWUSER and HRUSER) and AXI5
  // (WUSER and upper RUSER). Zero omits the ports; nonzero equals data bytes times
  // transport.data_user_bits_per_byte.
  unsigned data_user_width = 0;
  TargetPipes pipes{};
  // Target flows, 1..32, each reached by its own mappings (AddressMapping::flow, every flow at
  // least one) and taking its own explicit routes (ExchangeRoute::target_path). An apb5, apb4,
  // apb3, apb2, ahb_lite, ahb5 or axi4_lite target has one complete port set per flow; a full
  // AXI (axi5, ace5_lite, axi4 or axi3) target carries the flow number in the lowest bits of its
  // port AxID. Wishbone and TileLink targets use one flow. Capacity and ordering stay the
  // target's.
  unsigned flows = 1;
  // The window of error logging's registers (docs/error-logging.md): this target has no ports of
  // its own. A configuration writes it as error_logging.registers; protocol stays apb4 here.
  bool log_registers = false;
  std::optional<Ahb5Properties> ahb5 = std::nullopt;
  // Axi5 and Ace5Lite only. Absent takes the defaults.
  std::optional<Axi5Properties> axi5 = std::nullopt;
  // By default, the zones have separate gates. An override requires a gated domain.
  std::optional<EndpointClockGates> clock_gating = std::nullopt;
  // Wishbone requires an explicit address unit. Only targets accept retry: error.
  std::optional<AddressUnit> address_unit = std::nullopt;
  std::optional<WishboneRetry> retry = std::nullopt;
  std::optional<WishboneCycles> cycles = std::nullopt;
  // Optional CTI/BTE on classic Wishbone. Omission and false omit the ports.
  std::optional<bool> burst_tags = std::nullopt;
  // TileLink targets derive source width from 1..16 packet contexts.
  // Explicit source width can widen that encoding to 16 bits. Sink defaults to zero.
  // A zero width omits the port. Size defaults to 2 bits for TL-UL and 3 for TL-UH.
  std::optional<unsigned> source_width = std::nullopt;
  std::optional<unsigned> size_width = std::nullopt;
  std::optional<unsigned> sink_width = std::nullopt;
  // TL-UL accepts its data word size (4 bytes for 32-bit, 8 bytes for 64-bit). TL-UH accepts
  // powers of two from 4 to 4096, default 64.
  std::optional<unsigned> max_transfer_bytes = std::nullopt;
  // Full AXI target ID assignment. Automatic selects fields or folding from the ID width.
  TargetIdPolicy id_policy = TargetIdPolicy::Automatic;
  bool operator==(const Target &) const = default;
};
struct TreeNode {
  std::string name;
  std::optional<std::string> parent;
  std::vector<std::string> targets;
  std::optional<std::string> clock_domain = std::nullopt;
};

// Arbitration of one physical output of a switch node. output names
// the output as "node/<successor>" or "endpoint/<target or initiator>"; it must
// have at least two candidates. policy is RoundRobin, Fifo, RotatingPriority,
// FixedPriority or LevelRoundRobin. priority (FixedPriority only, and required there) lists
// every candidate of the output once, highest priority first: "node/<name>"
// for a predecessor switch, "endpoint/<name>" for an attached entry. The
// setting applies to the output's write and read channels alike.
struct OutputArbitration {
  std::string output;
  ArbitrationPolicy policy = ArbitrationPolicy::RoundRobin;
  std::vector<std::string> priority;
  bool operator==(const OutputArbitration &) const = default;
};
// Directional exchange objects. Node names are scoped to a graph.
struct ExchangeNode {
  std::string name;
  std::optional<unsigned> transport_word_bytes = std::nullopt;
  // Explicitly clocked graphs bind every switch to a declared domain.
  std::optional<std::string> clock_domain = std::nullopt;
  // Per-output arbitration overrides; the other outputs follow the default.
  std::vector<OutputArbitration> arbitration = {};
  // Absent inherits Definition::read_write.
  std::optional<ReadWritePaths> read_write = std::nullopt;
  bool operator==(const ExchangeNode &) const = default;
};
// The side of a link's clock crossing: the sending switch's chain of width adapters, in its domain
// and gate region, or the receiving switch's chain.
enum class LinkSide { Sender, Receiver };
// An ordered list of pipes at one position of a link (docs/pipes.md#stage-lists). A side has a
// position at its start word and after each of its width adapters; word_bytes names the word that
// passes the position, absent the switch end of the side. At the switch end a sender list follows
// sender_pipeline and a receiver list precedes pipeline. clock_domain, when given, must name the
// domain of the position. Every pipe has a slice; pipes are in data flow order.
struct LinkStages {
  LinkSide side = LinkSide::Receiver;
  std::optional<unsigned> word_bytes = std::nullopt;
  std::optional<std::string> clock_domain = std::nullopt;
  std::vector<LinkPipeline> pipes = {};
  bool operator==(const LinkStages &) const = default;
};
// transport_word_bytes absent takes the narrower end word that still carries
// the slower end's bandwidth (word times 1 / period_ps); ends without both
// periods count as equally fast.
struct ExchangeLink {
  std::string from, to;
  std::optional<unsigned> transport_word_bytes = std::nullopt;
  // pipeline: at the receiving switch, after the link width conversion and any
  // clock crossing; sender_pipeline: at the sending switch, before both.
  LinkPipeline pipeline{};
  LinkPipeline sender_pipeline{};
  // Stage lists, at most one per position.
  std::vector<LinkStages> stages = {};
  // Absent inherits Definition::read_write.
  std::optional<ReadWritePaths> read_write = std::nullopt;
  bool operator==(const ExchangeLink &) const = default;
};
struct ExchangeAttachment {
  std::string endpoint, node;
  // At the switch, which receives an entry and sends an exit.
  LinkPipeline pipeline{};
  bool operator==(const ExchangeAttachment &) const = default;
};
struct ExchangeGraph {
  std::vector<ExchangeNode> nodes;
  std::vector<ExchangeLink> links;
  std::vector<ExchangeAttachment> entries, exits;
  bool operator==(const ExchangeGraph &) const = default;
};
// The explicit route of one flow pair of a connected pair, keyed by its initiator, route class,
// target and target flow. request lists the request graph nodes from the initiator's attachment
// node to the target's, response the response graph nodes from the target's attachment node to the
// initiator's; each follows declared links and enters a node it passes again by another link (the
// route waits decide whether that is legal). At least one is given; an absent one is the unique
// route of its graph.
struct ExchangeRoute {
  std::string initiator, target;
  std::vector<std::string> request = {}, response = {};
  // The route class index and the target flow index the route carries (Initiator::route_classes,
  // Target::flows); each pair of a connected endpoint pair takes its own route entry or the unique
  // route of each graph.
  unsigned source_path = 0, target_path = 0;
  bool operator==(const ExchangeRoute &) const = default;
};
// An explicit topology describes only the physical graphs; Definition::connectivity
// decides which source-target pairs they carry. routes fixes the paths of some connected pairs;
// every other connected pair needs a unique route in each graph.
struct ExchangeTopology {
  ExchangeGraph request, response;
  std::vector<ExchangeRoute> routes = {};
  bool operator==(const ExchangeTopology &) const = default;
};
// Connectivity matrix: the source-target pairs the network carries.
// A source reaches only its listed targets. An unconnected flow pair is a decode miss,
// completed at the source or by the default target adapter without target bus access (see
// docs/address-map.md#decode-misses). The result is
// DECERR at AXI initiators (SLVERR with slverr_only). all = true admits every pair and takes no
// pairs. Every initiator and every target must appear in at least one pair. An entry connects every
// pair of the source's route classes (Initiator::route_classes) and the target's flows
// (Target::flows), or only those of source_path and target_path when given; several entries of one
// pair connect distinct flow pairs. A burst of a flow pair the matrix does not connect misses as
// above.
struct ConnectivityEntry {
  std::string source, target;
  std::optional<unsigned> source_path = std::nullopt, target_path = std::nullopt;
  bool operator==(const ConnectivityEntry &) const = default;
};
struct Connectivity {
  bool all = false;
  std::vector<ConnectivityEntry> pairs = {};
  bool operator==(const Connectivity &) const = default;
};
// Narrower packet limits of one connected pair of a full AXI source and a target. Every full AXI
// source cuts its bursts into packets at the limits of the target a packet
// reaches (see docs/packets.md#bounded-packets). max_bytes and boundary_bytes are
// powers of two at or above the pair's alignment word (the wider of the two
// data widths, APB counting 4 bytes). Each configured limit and its default
// both apply. At least one field is set.
struct PacketLimit {
  std::string source, target;
  std::optional<std::uint64_t> max_bytes = std::nullopt;
  std::optional<std::uint64_t> boundary_bytes = std::nullopt;
  bool operator==(const PacketLimit &) const = default;
};
// Odd parity on every link of both graphs (docs/link-parity.md). header covers each fragment's
// control fields with one parity bit; payload covers each 4-byte lane of data with its byte
// enables and data user bits with one bit per lane. Both false disable parity.
struct LinkParity {
  bool header = false;
  bool payload = false;
  bool enabled() const { return header || payload; }
  bool operator==(const LinkParity &) const = default;
};
// Network options. max_outstanding: 1..64 bursts for each full AXI or AXI4-Lite source, reads
// and writes together, without its own value (and its shared pool of transactions in flight, see
// Initiator::max_outstanding); id_table_entries: the ID table entries of each full AXI or
// AXI4-Lite source with more than one outstanding transaction and without its own value (absent
// derives the bound, see Initiator::id_table_entries). data_width: the network width, 32 or 64
// bits. If absent, take the smallest endpoint data_width, capped at 64, counting APB engines as 32.
// Both network widths accept each endpoint's protocol widths. transport_word_bytes: 4, 8, 16,
// 32, 64 or 128. The default is the network data width in bytes. Without an explicit data_width,
// an AXI4 or AXI3 target above 16 entries or with capacity_split selects the smallest
// endpoint word, capped at 32 bytes. APB counts as 4 bytes. packet_limits narrows the limits of
// connected source-target pairs (see PacketLimit).
struct TransportOptions {
  std::optional<unsigned> data_width = std::nullopt;
  unsigned max_outstanding = 1;
  std::optional<unsigned> transport_word_bytes = std::nullopt;
  std::optional<unsigned> id_table_entries = std::nullopt;
  std::vector<PacketLimit> packet_limits = {};
  // Network user flags, 1..256 distinct names: each one bit of every request packet header, driven
  // by every source (Initiator::user_flags) and mapped onto target AxUSER, PAUSER or HAUSER bits
  // (Target::user).
  std::vector<std::string> user_flags = {};
  // The response user field of every response packet, 0..256 bits (zero omits it).
  unsigned response_user_bits = 0;
  // Data user bits per data byte, 0..4. Zero omits the payload field.
  unsigned data_user_bits_per_byte = 0;
  // Use one internal failure class. All AXI initiators must set slverr_only and
  // target-response logs must omit failure classes. Parity logs may store their class. The default
  // keeps distinct internal failure classes.
  bool compact_failure_responses = false;
  LinkParity link_parity = {};
  bool operator==(const TransportOptions &) const = default;
};
// Which errors a logger of an error log keeps, and what it does with them (docs/error-logging.md).
struct ErrorLoggerAccept {
  // Target logs accept target, decode and, on a supported PRI path, translation_fault.
  // Parity logs accept parity. An omitted filter accepts every
  // class. Setting classes on a target log requires ErrorLogging::capture_class.
  std::optional<std::vector<std::string>> classes = std::nullopt;
  // The values a record's audit flags and user flags must have; a flag not named may have any.
  std::map<std::string, bool> flags = {};
  bool operator==(const ErrorLoggerAccept &) const = default;
};
struct ErrorLogger {
  ErrorLoggerAccept accept = {};
  // A record leaves for the next logger when this logger rejects it, or always (All).
  enum class PassOn : std::uint8_t { Rejected, All } pass_on = PassOn::Rejected;
  // Bank offset in window bytes. When absent, mapping coverage can change automatic placement
  // (docs/error-logging.md#configuration).
  std::optional<std::uint64_t> offset = std::nullopt;
  bool operator==(const ErrorLogger &) const = default;
};
// A record of the first error of the targets it watches, read and cleared through a bank of
// registers.
struct ErrorLog {
  std::string name;
  // The data targets whose responses it watches; this order is their arbitration order.
  std::vector<std::string> watch;
  // The clock of its logger and bank; absent: the window's.
  std::optional<std::string> clock_domain = std::nullopt;
  // Target errors keep the full stored address field and every user flag when true.
  bool whole_record = false;
  // Its loggers in chain order; empty: one logger of the defaults.
  std::vector<ErrorLogger> loggers = {};
  // Bits per word on the log crossing: 8, 16 or 32.
  unsigned serial_word_bits = 32;
  // Low address bits retained on target errors without whole_record: absent uses default 8,
  // valid range 0..address_width.
  std::optional<unsigned> target_address_bits = std::nullopt;
  // Watch the network's link parity checkers instead of data targets.
  bool watch_parity = false;
  bool operator==(const ErrorLog &) const = default;
};
struct ErrorLogging {
  // Flags each request carries from its source to its target for a record to show; they grant and
  // deny nothing. A record's word holds them in this order.
  std::vector<std::string> audit_flags = {};
  std::vector<ErrorLog> logs = {};
  // Every bank's revision register; absent: the generator version (major, minor and patch, one
  // byte each), so the RTL then changes with that version.
  std::optional<std::uint32_t> revision = std::nullopt;
  // Capture the error class in target logs. False clears their class field. Parity logs keep
  // their parity class with either setting.
  bool capture_class = true;
  bool operator==(const ErrorLogging &) const = default;
};
// Delay estimates and limits for the path report and the stage planner (docs/path-report.md).
// They describe the physical design and never change the generated hardware. Every time is in
// ps, 0 to 1000000000; an absent value is unknown.
enum class LinkGraph { Request, Response };
// A pipe's own delays: from its register to its output (launch), from its input into its
// registers (capture), and through it in a direction it does not register (pass).
struct StageDelays {
  std::optional<std::uint64_t> launch_ps = std::nullopt, capture_ps = std::nullopt;
  std::optional<std::uint64_t> forward_pass_ps = std::nullopt, ready_pass_ps = std::nullopt;
  bool operator==(const StageDelays &) const = default;
};
// The span of a link from the position named as in LinkStages to the next point (the next
// position, the crossing or the receiving switch). A span through a width adapter also has a
// turn: from the forward signals at its start, through the adapter, to its ready at its start.
struct SpanDelays {
  LinkSide side = LinkSide::Sender;
  std::optional<unsigned> word_bytes = std::nullopt;
  std::optional<std::uint64_t> forward_ps = std::nullopt, ready_ps = std::nullopt,
                               turn_ps = std::nullopt;
  bool operator==(const SpanDelays &) const = default;
};
// The span from a clock crossing to the first receiver position.
struct CrossingDelays {
  std::optional<std::uint64_t> forward_ps = std::nullopt, ready_ps = std::nullopt;
  bool operator==(const CrossingDelays &) const = default;
};
// The time a link may spend on a path that leaves or enters it at a switch end. forward: a
// forward path between the switch end and a register of the link; ready: a ready path between a
// register of the link and the switch end; return_ps (sender end only): a path that enters forward
// at the sending switch and returns to it as ready. The through allowance is for a path that
// crosses the whole link. An absent allowance allows no such path.
struct EndAllowance {
  std::optional<std::uint64_t> forward_ps = std::nullopt, ready_ps = std::nullopt,
                               return_ps = std::nullopt;
  bool operator==(const EndAllowance &) const = default;
};
struct LinkAllowances {
  EndAllowance sender = {}, receiver = {}, through = {};
  bool operator==(const LinkAllowances &) const = default;
};
// The estimates of one switch link, named by its graph and switch names.
struct LinkDelays {
  LinkGraph graph = LinkGraph::Request;
  std::string from, to;
  std::vector<SpanDelays> spans = {};
  std::optional<CrossingDelays> crossing = std::nullopt;
  LinkAllowances allowances = {};
  bool operator==(const LinkDelays &) const = default;
};
// The most link pipe cycles every path of a connected pair may take, per direction.
struct LatencyLimit {
  std::string initiator, target;
  std::optional<unsigned> request_cycles = std::nullopt, response_cycles = std::nullopt;
  bool operator==(const LatencyLimit &) const = default;
};
// The clock period that paths of a domain must fit. A domain without one takes the period of its
// clock_domains entry in an explicitly clocked graph, and is unknown otherwise.
struct DomainPeriod {
  std::string clock_domain;
  std::uint64_t period_ps = 0;
  bool operator==(const DomainPeriod &) const = default;
};
struct LinkTiming {
  std::vector<DomainPeriod> periods = {};
  StageDelays stage = {};
  std::vector<LinkDelays> links = {};
  std::vector<LatencyLimit> latency_limits = {};
  bool operator==(const LinkTiming &) const = default;
};
// A component outside the network that has several of its endpoints, and the waits between
// them (docs/external-components.md). The waits enter the dependency graph and never change the
// generated hardware.
enum class EndpointRole { Initiator, Target };
enum class ChannelDirection { Request, Response };
// One direction of an endpoint: the requests or the responses that pass there.
struct EndpointChannel {
  EndpointRole role = EndpointRole::Initiator;
  std::string endpoint;
  ChannelDirection direction = ChannelDirection::Request;
  bool operator==(const EndpointChannel &) const = default;
};
// A buffer of whole responses in the component, with the two rules that the component keeps.
// It takes the wait off an initiator's response: the initiator's request waits in its place.
enum class BufferAdmission {
  // Reserve the whole response before issuing the request. An atomic AW that returns data
  // requires room for all R bytes and one B entry at the same time.
  ReserveBeforeRequest
};
enum class BufferRelease {
  // Free reserved room only after the whole response arrives and the network takes
  // the corresponding transfer on waits_for.
  // An R or B response still in flight keeps its own reservation.
  AfterAwaitedTransfer
};
struct WaitBuffer {
  BufferAdmission admission = BufferAdmission::ReserveBeforeRequest;
  BufferRelease release = BufferRelease::AfterAwaitedTransfer;
  bool operator==(const WaitBuffer &) const = default;
};
// The component can keep `channel` without a transfer until the network takes a transfer on
// `waits_for`, which is an initiator's request or a target's response. The two channels belong
// to different endpoints of the component. A buffer needs an initiator's response as `channel`.
struct ComponentWait {
  EndpointChannel channel, waits_for;
  std::optional<WaitBuffer> buffer = std::nullopt;
  bool operator==(const ComponentWait &) const = default;
};
// The endpoints of one component, two or more. An endpoint belongs to one component at most.
struct ExternalComponent {
  std::string name;
  std::vector<std::string> initiators = {}, targets = {};
  std::vector<ComponentWait> waits = {};
  bool operator==(const ExternalComponent &) const = default;
};
// Timing results measured on one generated design (docs/timing-results.md). The path report and
// the stage planner use them in place of the estimates of Definition::link_timing. They never
// change the generated hardware. A delay is in ps, 0 to 1000000000; a slack is in ps,
// -1000000000 to 1000000000.
struct PathResult {
  // The analysis mode of the measurement, one of TimingResults::modes.
  std::string mode;
  // A stage of the link by the name the path report gives it, sender_end or receiver_end.
  std::string from, to;
  std::optional<std::int64_t> setup_slack_ps = std::nullopt, hold_slack_ps = std::nullopt;
  bool operator==(const PathResult &) const = default;
};
// The packets of one hardware link: both directions on shared paths, or the writes or the reads
// of a configured link with separate read and write paths (docs/read-write-paths.md).
enum class LinkCarries { Both, Writes, Reads };
// The results of one hardware link: its configured link, named like its LinkDelays entry, and
// what it carries. A span or crossing delay replaces the estimate of the same field. The worst
// setup slack of a path row gives the delay that the link has on the path, its bound minus the
// slack, which scales the estimates of the spans that the path passes.
struct LinkResults {
  LinkGraph graph = LinkGraph::Request;
  LinkCarries carries = LinkCarries::Both;
  std::string from, to;
  std::vector<SpanDelays> spans = {};
  std::optional<CrossingDelays> crossing = std::nullopt;
  std::vector<PathResult> paths = {};
  bool operator==(const LinkResults &) const = default;
};
// One path of a static timing report: the cell names of its two registers as the report prints
// them, its check and its slack.
enum class TimingCheck { Setup, Hold };
struct ReportedPath {
  std::string startpoint, endpoint;
  TimingCheck check = TimingCheck::Setup;
  std::int64_t slack_ps = 0;
  bool operator==(const ReportedPath &) const = default;
};
// The paths of one static timing report, in one analysis mode.
struct TimingReport {
  std::string mode;
  std::vector<ReportedPath> paths = {};
  bool operator==(const TimingReport &) const = default;
};
// A reported path with a negative slack that no switch link takes: the worst slack of its mode,
// check and two cells.
struct UnplacedFailure {
  std::string mode;
  ReportedPath path;
  bool operator==(const UnplacedFailure &) const = default;
};
struct TimingResults {
  // The measured design: fingerprints.rtl of its dependency file.
  std::string design;
  std::vector<std::string> modes = {};
  std::vector<LinkResults> links = {};
  // From timing reports: the cells that are not named as registers of a generated design and
  // are no port, the number of paths that no switch link takes, and those of them with a
  // negative slack.
  std::vector<std::string> unknown_registers = {};
  std::uint64_t unplaced_paths = 0;
  std::vector<UnplacedFailure> unplaced_failures = {};
  bool operator==(const TimingResults &) const = default;
};
// Definitions name each endpoint's protocol and data width. A network has 1..256
// initiators and targets. Without topology, it has one same-domain switch per direction.
// With a topology, each connected pair needs an explicit or unique directed route.
struct Definition {
  unsigned schema_version = 10;
  std::string name;
  unsigned address_width = 32;
  // Every reset port is used by at least one domain.
  std::vector<ResetPort> reset_ports;
  // A test port unused by any domain remains an unloaded module input.
  std::vector<TestPort> test_ports;
  std::vector<EnablePort> enable_ports;
  std::vector<UngatePort> ungate_ports;
  // Address inputs and the selectors over them that mapping conditions (AddressMapping::when)
  // name. Every input is compared by a selector, and every selector is named by a mapping.
  std::vector<AddressInput> address_inputs;
  std::vector<AddressSelector> address_selectors;
  // True enables automatic gates on switches and endpoints in gated domains.
  bool clock_gating = true;
  ResetCoverage reset_coverage = ResetCoverage::All;
  // Library cells behind the clock gate and synchronizer wrappers; unbound wrappers hold a
  // behavioral model.
  TechnologyCells cells = {};
  std::vector<ClockRoot> clock_roots;
  std::vector<ClockDomain> clock_domains;
  // Clocked graphs only: the register stages of every crossing synchronizer
  // chain, 2..10; absent means 2. Needs a crossing that takes it.
  std::optional<unsigned> synchronizer_stages = std::nullopt;
  // Clocked graphs only: per directed domain pair overrides.
  std::vector<ClockCrossing> clock_crossings;
  std::vector<Initiator> initiators;
  std::vector<Target> targets;
  // Default policy for every switch output without an override.
  ArbitrationPolicy arbitration = ArbitrationPolicy::RoundRobin;
  // Absent selects the TransportOptions defaults.
  std::optional<TransportOptions> transport;
  // Absent generates one switch per direction from connectivity.
  std::optional<ExchangeTopology> topology;
  ReadWritePaths read_write = ReadWritePaths::Shared;
  // Required; Connectivity::all admits every pair.
  std::optional<Connectivity> connectivity;
  // Error logs on the one target with log_registers.
  ErrorLogging error_logging = {};
  // Estimates and limits for the path report and plan; no effect on the hardware.
  std::optional<LinkTiming> link_timing = std::nullopt;
  // Waits of components outside the network; no effect on the hardware.
  std::vector<ExternalComponent> external_components = {};
  // Striped address regions spread round robin across memory targets.
  std::vector<AddressStripe> address_stripes = {};
  // Field by field, in order: equal definitions generate the same bytes.
  bool operator==(const Definition &) const = default;
};
// The limits of the route cycle report (docs/network.md#route-cycle-report) and rejected component
// wait cycles (docs/external-components.md#rejected-cycles). A limit in its range changes the
// diagnostics of a rejected definition only.
struct ValidationOptions {
  // The cycles reported for each route direction and for declared component waits, 1 to 1024: any
  // other value is rejected. A note tells when more cycles were omitted.
  unsigned cycle_limit = 4;
  // The routes listed for each wait of a cycle. 0 lists every route.
  unsigned contributor_limit = 8;
};
struct GenerationOptions {
  Backend backend = Backend::Verilog2001;
  RegisterReset register_reset = RegisterReset::Asynchronous;
  // Adds <top>.cdc.sdc (SDC 2.1 timing exceptions of every clock-domain crossing) and
  // <top>.cdc_preserve.txt (cells to keep through synthesis) and lists both in the bundle.
  // Requires a clocked network with at least one crossing. Off leaves every artifact unchanged.
  bool cdc_constraints = false;
  // Adds one address-window C header per initiator and a register header when error logs exist.
  bool c_header = false;
  ValidationOptions validation = {};
  // Adds JSON and CSV address tables for the initiators.
  bool address_table = false;
  // Adds an IP-XACT component with the default component identifier.
  bool ipxact = false;
  // Adds <top>.netlist.txt: the hardware that <top>.v prints, as text records. Off leaves every
  // artifact unchanged.
  bool netlist = false;
  // Adds <top>.netlist.txt and <top>.verify_manifest.json: the ports, the lowering step of every
  // netlist value, the registers, clocks, resets and boundary values of each step, the channels at
  // step boundaries with their fields, clock and reset, and named internal signals. The map keeps
  // the storage resources (docs/netlist.md#verify-manifest). Every other artifact but the bundle
  // keeps its bytes.
  bool verify_manifest = false;
  // Adds <top>.path_report.json: link stages, clock domains and pipe cycles of every path, the
  // delays of Definition::link_timing and the proposed stage lists. Every other artifact but the
  // bundle keeps its bytes.
  bool path_report = false;
  // Adds the read refinement map and the netlist it refers to for supported networks.
  bool refinement = false;
  // Timing results of this design (docs/timing-results.md). They are checked against the plan
  // and the generated RTL. The path report and plan_link_stages then use them in place of the
  // link_timing estimates. Every other artifact keeps its bytes.
  std::optional<TimingResults> timing_results = std::nullopt;
};
using SourceMap = std::map<std::string, SourceLocation>;
struct ParsedDefinition {
  Definition definition;
  GenerationOptions options;
  SourceMap sources;
};
} // namespace nocloom
