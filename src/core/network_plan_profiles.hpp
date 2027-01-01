#pragma once
#include "ahb_outlet.hpp"
#include "axi4_outlet.hpp"
#include "axi4_packetizer.hpp"
#include "axi4_upsize.hpp"
#include "axi4_width_clamp.hpp"
#include "exchange_composition.hpp"
#include "log_bank_outlet.hpp"
#include <span>

namespace nocloom::detail {
inline std::string flow_id(const std::string &source, const std::string &operation) {
  return "source/" + source + "/" + operation;
}
// Whether a source's address-map decode admits a target's windows (false for a v1/v2 initiator
// without translation_target reaching a non-MMU target).
bool admits_target(const SourcePlan &source, const TargetPlan &target);
bool reaches(const NetworkPlan &plan, const std::string &source, const std::string &target);
std::optional<unsigned> default_target(const NetworkPlan &plan, const std::string &source);
bool local_decode_miss(const NetworkPlan &plan, unsigned source);
// Reached mappings with global bases and target indices in name order.
std::optional<DecodeEntry> select_default_mapping(std::span<const DecodeEntry> mappings,
                                                  unsigned address_bits);
struct AutoDefaultChoice {
  unsigned target = 0;
  std::size_t entry = 0;
  bool stripe = false;
  bool operator==(const AutoDefaultChoice &) const = default;
};
// One aligned block of an ordinary mapping that retains at least one unshadowed byte, carrying the
// lowest unshadowed global address inside that block for narrow-initiator range checks.
struct LiveBlock {
  DecodeEntry entry{};
  std::uint64_t live_base = 0;
};
void append_live_blocks(std::vector<LiveBlock> &out, const AddressWindow &mapping_window,
                        std::span<const AddressWindow> live_routes, std::uint64_t plane_offset,
                        unsigned target, unsigned mapping);
// Unified automatic default selection for one source: smallest aligned block with an unshadowed
// byte below source_address_bits, else smallest first stripe below source_address_bits, else
// full-width fallback in the same order.
std::optional<AutoDefaultChoice> select_auto_default(std::span<const LiveBlock> ordinary_candidates,
                                                     std::span<const DecodeEntry> stripe_candidates,
                                                     unsigned source_address_bits);
// Unified miss and default-target plan for one source: local completion or routed target, flow,
// window and error-log steering block.
SourceMissPlan plan_source_miss(const NetworkPlan &plan, unsigned source);
// First stripe window of one member: [base + index * stripe_bytes, base + (index + 1) *
// stripe_bytes).
inline AddressWindow stripe_first_window(std::uint64_t base, std::uint64_t stripe_bytes,
                                         unsigned member_index) {
  return {base + std::uint64_t{member_index} * stripe_bytes, stripe_bytes};
}
// The route classes of a source (bit k for route class k) whose request routes reach one flow of a
// target.
std::uint64_t reaching_flows(const NetworkPlan &plan, const std::string &source,
                             const std::string &target, unsigned target_path);
// The route classes of a source whose request routes reach a striped region.
std::uint64_t stripe_reaches(const NetworkPlan &plan, const std::string &source,
                             const StripePlan &stripe);
// Every route class of a source.
std::uint64_t all_flows(const SourcePlan &source);
void build_route_index(NetworkPlan &plan);
struct WindowBlock {
  AddressWindow window;
  std::uint32_t required = 0, excluded = 0;
};
enum class WindowQuery { Count, Presence };
// Count is exact and requires at most 16 selectors. Presence returns 0 or 1 and can be
// conservative.
AddressHoles address_gaps(std::vector<WindowBlock> blocks, unsigned bits, WindowQuery query);
std::optional<MissRoute> miss_route(const NetworkPlan &plan, const std::string &source);
std::vector<unsigned> reaching_sources(const NetworkPlan &plan, const std::string &target);
void set_ahb5_domain_sources(Axi4OutletProfile &profile, const NetworkPlan &plan,
                             std::span<const unsigned> sources);
unsigned least_target_id_bits(const TargetPlan &target);
ExclusiveIdPlan exclusive_id_plan(const NetworkPlan &plan, unsigned target);
// Whether a target's AxID port carries the folded form instead of its layout's fields.
bool folds_target_id(const NetworkPlan &plan, unsigned target);
std::vector<ExclusiveWindow> exclusive_windows(const NetworkPlan &plan, const std::string &source);
std::vector<AtomicWindow> atomic_windows(const NetworkPlan &plan, unsigned source);
bool ahb_target(const NetworkPlan &plan, const std::string &target);
bool apb_target(const NetworkPlan &plan, const std::string &target);
bool lite_target(const NetworkPlan &plan, const std::string &target);
// With separate read and write paths, whether a target serves one transfer at a time (APB, AHB,
// AXI4-Lite) and so takes both request paths through one packet arbiter at its attachment.
bool joins_paths(const NetworkPlan &plan, const TargetPlan &target);
bool dedicated_protocol(Protocol protocol);
// Whether this source's clamp gathers each read apart (Axi4WidthClampProfile::reassembly).
bool clamp_reassembles(const NetworkPlan &plan, unsigned source);
// By target and by source: interleaved_target and clamp_reassembles, once for all.
std::vector<bool> interleaved_targets(const NetworkPlan &plan);
std::vector<bool> reassembling_sources(const NetworkPlan &plan,
                                       const std::vector<bool> &interleaved);
// Whether a source reaches a window or a translation target narrower than its own words. A narrower
// target whose mappings are all covered by smaller ones receives none of its bursts.
bool reaches_narrower(const NetworkPlan &plan, unsigned source);
Axi4WidthClampProfile clamp_profile(const NetworkPlan &plan, unsigned source,
                                    bool fixed_reject = false);
// Packet bytes, limit and boundary of a target or a (source, target) pair.
struct PacketLimits {
  std::uint64_t bytes = 4, max_bytes = 128, boundary_bytes = 0;
  std::string error;
};
PacketLimits pair_limits(const NetworkPlan &plan, const PairPlan &pair,
                         std::optional<std::size_t> mapping = std::nullopt,
                         std::uint64_t block = 0);
unsigned network_len_bits(const NetworkPlan &plan);
// Whether an AXI4 or AXI3 target uses the compact row-table outlet engine.
bool compact_axi_target(const TargetPlan &target);
// Low address bits retained in compact read and write rows for a target.
std::pair<unsigned, unsigned> compact_address_bits(const NetworkPlan &plan, unsigned target);
// Whether an AXI4 target aligns the WRAP reads of an AXI4 source (Axi4PacketWindow::align_wrap):
// both as wide as the target's word, with no width conversion between, no dispatch pipe at the
// target, no read side effects and an AXI4 (not AXI3) face at each end.
bool wrap_aligned(const NetworkPlan &plan, unsigned source, unsigned target);
// Whether an AXI4 target aligns the WRAP reads of any source reaching it.
bool aligns_wrap_reads(const NetworkPlan &plan, unsigned target);
Axi4PacketizerProfile packet_profile(const NetworkPlan &plan, unsigned source);
// The source reaches a target with read side effects (its splitter sends exact packets).
bool exact_packets(const NetworkPlan &plan, unsigned source);
Axi4UpsizeProfile upsize_profile(const NetworkPlan &plan, unsigned target);
std::set<std::string> upsize_targets(const NetworkPlan &plan);
// Explicit read interleaving uses the configured block size. Otherwise full AXI targets
// can interleave multi-beat reads when they have multiple flows, an ID port or a write path.
// Packet-based TileLink targets can interleave reads across multiple contexts.
bool interleaved_target(const NetworkPlan &plan, const TargetPlan &target);
// The target words a read of the target keeps together: one, or the explicit multi-word granule.
unsigned interleave_words(const TargetPlan &target);
// The source reaches a target with a read interleave size above one word.
bool reads_granule_target(const NetworkPlan &plan, unsigned index);
// Select a direct response join for a readable target with interleave size zero, or a
// single-flow read-only multi-beat AXI target with no ID port and no explicit interleave size.
bool joins_directly(const TargetPlan &target);
// A decode packet is marked with the error flag (decode_packet.hpp): some target's result waits on
// readiness, or an error logger reads each word's result.
bool decode_flag(const NetworkPlan &plan);
// An outlet that joins its responses itself: an interleaved or a direct one.
bool joined_target(const NetworkPlan &plan, const TargetPlan &target);
unsigned whole_target_id_bits(const NetworkPlan &plan, const TargetPlan &target);
// The component profiles of one source or target, by index.
Axi4InitiatorProfile initiator_profile(const NetworkPlan &plan, unsigned source);
// The block holding every global address that reaches a target's outlet, and the address bits
// its registers keep.
AddressBlock arrival_block(const NetworkPlan &plan, const TargetPlan &target);
unsigned arrival_bits(const NetworkPlan &plan, const TargetPlan &target);
// The transport span of a target (message.hpp point 16): the aligned block of its routing windows
// widened to whole pages, with the page above them when it answers some source's misses; none
// when that reaches the top of the global address space.
AddressBlock transport_span(const NetworkPlan &plan, const TargetPlan &target);
// The burst layouts of a plan: the endpoint faces' and the transport's.
BurstProfile endpoint_burst(const NetworkPlan &plan);
BurstProfile transport_burst(const NetworkPlan &plan);
BurstOutletProfile outlet_profile(const NetworkPlan &plan, unsigned target);
Axi4OutletProfile axi4_outlet_profile(const NetworkPlan &plan, unsigned target);
// A target whose word equals a 64-byte or 128-byte transport word, reached without width adapters
// by AXI4 sources of its width.
bool wide_uniform_target(const NetworkPlan &plan, unsigned target);
// The start-word stores of a wide target whose interleaved reads share them (Target::
// wrap_start_words): none without that sharing, 0 when no reaching source can send a read that
// replays its start word, else the configured or default count.
std::optional<unsigned> wrap_start_words(const NetworkPlan &plan, unsigned target);
// Rejects wrap_start_words on a target that keeps no shared start words.
Status check_wrap_start_words(const NetworkPlan &plan);
LogBankOutletProfile log_bank_outlet_profile(const NetworkPlan &plan, unsigned target);
unsigned record_last_offset_bits(const NetworkPlan &plan);
Result<ErrorLogPlan> plan_error_log(const NetworkPlan &plan, const ErrorLogRequest &request,
                                    std::size_t log_index = 0);
} // namespace nocloom::detail
