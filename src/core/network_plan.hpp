#pragma once
#include "async_fifo.hpp"
#include "axi5_ports.hpp"
#include "dependency_graph.hpp"
#include "error_logger.hpp"
#include "exclusive.hpp"
#include "id_class.hpp"
#include "register_bank.hpp"
#include "switch_graph.hpp"
#include "treadle.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <iterator>
#include <map>
#include <nocloom/definition.hpp>
#include <numeric>
#include <set>
#include <stdexcept>

namespace nocloom::detail {
// An endpoint path starts with source/<name> or target/<name>.
inline std::string endpoint_owner(const std::string &path) {
  return path.substr(0, path.find('/', 7));
}
// Only a complete protocol component after the endpoint name denotes its protocol zone.
inline std::string gate_owner(const std::string &path) {
  if (path.starts_with("source/") || path.starts_with("target/")) {
    const auto owner = endpoint_owner(path);
    if (path == owner + "/protocol")
      return owner;
  }
  return path;
}
// One mapping of a target: its own window, the local address at its base, its routing windows
// (the parts no smaller mapping overlapping it takes; layout_mappings) and, for each of its aligned
// power-of-two blocks holding another mapping, the packet boundary that keeps packets in that block
// out of the mappings it holds.
struct MappingPlan {
  AddressWindow window;
  std::uint64_t local_base = 0;
  std::vector<AddressWindow> routes;
  std::vector<std::pair<AddressWindow, std::uint64_t>> boundaries;
  // Whether a sub-page routing window of the mapping shares its page with another target.
  bool shared = false;
  // Its mode condition and plane (mode_planes): window, routes and boundaries lie in that plane.
  std::map<std::string, bool> when;
  unsigned plane = 0;
  // The target flow it reaches (AddressMapping::flow).
  unsigned flow = 0;
  // The AxREGION value of its requests (AddressMapping::region).
  unsigned region = 0;
  // Index in Target::mappings declaration order before base-order sorting.
  unsigned declared = 0;
  bool operator==(const MappingPlan &) const = default;
};
// One row of the address decode table, in base order: a routing window of one target mapping.
struct DecodeEntry {
  AddressWindow route;
  unsigned target = 0, mapping = 0;
  bool operator==(const DecodeEntry &) const = default;
};
// One member of a planned striped address region.
struct StripeMemberPlan {
  unsigned target = 0;
  unsigned flow = 0;
  std::uint64_t local_base = 0;
  unsigned index = 0;
  bool operator==(const StripeMemberPlan &) const = default;
};
// One planned striped address region, in base order.
struct StripePlan {
  std::string name;
  AddressWindow window;
  std::uint64_t stripe_bytes = 0;
  std::optional<std::uint64_t> line_bytes = std::nullopt;
  std::vector<StripeMemberPlan> members;
  unsigned destination_base = 0;
  AddressWindow admitted_pages() const {
    const auto first = window.base & ~std::uint64_t{4095};
    const auto end = (window.base + window.size + 4095) & ~std::uint64_t{4095};
    return {first, end - first};
  }
  std::vector<std::uint64_t> cut_pages() const {
    std::vector<std::uint64_t> pages;
    const auto end = window.base + window.size;
    if (window.base % 4096)
      pages.push_back(window.base / 4096);
    if (end % 4096 && (pages.empty() || pages.front() != end / 4096))
      pages.push_back(end / 4096);
    return pages;
  }
  bool operator==(const StripePlan &) const = default;
};
// One stripe membership attached to a target plan, in region base then member order.
struct TargetStripePlan {
  AddressWindow window;
  std::uint64_t stripe_bytes = 0;
  unsigned members = 0;
  unsigned member_index = 0;
  std::uint64_t local_base = 0;
  unsigned flow = 0;
  bool operator==(const TargetStripePlan &) const = default;
};
// The (write, read) state bits a converter adds to its burst engine.
using StateBits = std::pair<unsigned, unsigned>;
// A pipe inside an endpoint, in the endpoint's domain: its storage resource
// (<source|target>/<name>/pipe/<place>), its mode and the payload bits of one slot.
struct EndpointPipe {
  std::string name;
  LinkPipeline mode;
  unsigned bits = 0;
  bool operator==(const EndpointPipe &) const = default;
};
struct SourcePlan {
  unsigned tl_source_bits = 0, tl_size_bits = 2, tl_sink_bits = 0;
  unsigned tl_max_transfer_bytes = 4, tl_message_slots = 1;
  std::string name;
  // The network carries an APB initiator as an AXI4-Lite source; apb names its face. An AHB
  // initiator is an AXI4 source behind an AHB-Lite face (ahb), with no ID or length ports, and an
  // AXI3 initiator an AXI4 source behind AXI3 ports (axi3).
  // The declared port protocol is independent of the internal engine protocol.
  Protocol external_protocol = Protocol::Axi4;
  bool slverr_only = false;
  bool wishbone_word = false, wishbone_retry = false, wishbone_pipelined = false;
  bool wishbone_burst_tags = false;
  Protocol protocol = Protocol::Axi4;
  std::optional<Protocol> apb;
  bool ahb = false, axi3 = false, ahb5 = false;
  // The properties of an AXI5 or ACE5-Lite initiator (axi5_properties), an AXI4 source behind
  // AXI5 ports.
  std::optional<Axi5Properties> axi5;
  // A TL-UH face that admits ArithmeticData and LogicalData (Initiator::atomic).
  bool tl_atomic = false;
  // The face sends atomic transactions: an AXI5 or ACE5-Lite face with AWATOP, or such a TL-UH
  // face.
  bool atomics() const { return tl_atomic || (axi5 && axi5->atomic.value_or(false)); }
  unsigned hmaster_bits = 0, hprot_bits = 4;
  // hexcl: an AHB5 face with HEXCL and HEXOKAY (Ahb5Properties::exclusive).
  bool hnonsec = false, hexcl = false;
  unsigned apb_bits = 32, address_bits = 32, engine_bits = 32;
  // AxID and AxLEN port widths of a full AXI4 source.
  std::optional<unsigned> id_bits, axi_len_bits;
  // pooled: reads and writes share one pool of `outstanding` transactions in flight (every
  // source, read-only ones too, except APB ones, which hold one transfer); each burst holds one
  // entry from its first packet to its final packet's last answer, narrow-split pieces one each.
  bool read_only = false, write_only = false, split_narrow = false, pooled = false;
  // Shared source burst capacity and, above one: the AXI IDs per direction each engine binds
  // to destinations (axi4_initiator.hpp), every ID it can have in flight; id_keys, the
  // {direction, AXI ID} keys the source can have in flight (at most `outstanding`), direction-only
  // for Lite; and id_table, its ID table entries (Initiator::id_table_entries). The request merger
  // keeps the table (rejoin_requests) only when it can fill, id_table below id_keys.
  unsigned outstanding = 1, outstanding_ids = 0, id_keys = 0, id_table = 0;
  // Scheduling levels, the shaper and the marker.
  InitiatorQos qos{};
  std::optional<std::string> default_target;     // Initiator::default_target
  std::optional<std::string> translation_target; // Initiator::translation_target
  // AxUSER port width and the driver of every network user flag, in flag order.
  unsigned user_bits = 0, response_user_bits = 0;
  unsigned data_user_bits = 0;
  std::vector<AttributeBit> user_flags;
  // The driver of every audit flag, in name order.
  std::vector<AttributeBit> audit_flags;
  // State bits of the width clamp of a source wider than a target it reaches, and of the packet
  // splitter of every AXI4 source, counted in its burst engine.
  std::optional<StateBits> clamp, packets;
  // Slots of its engine: a source with a marker can hold requests in its packet stages.
  // These requests have left the merger, up to request_limit, and have no context yet.
  unsigned engine_slots = 1;
  // Requests past the merger of such a source, when its pipes can reach that many; zero otherwise.
  unsigned request_limit = 0;
  // Its pipes in data flow order: aw, w, ar, packets/write, packets/read, issue.
  std::vector<EndpointPipe> pipes;
  // Initiator::route_classes of an initiator of several classes; empty with one.
  std::vector<std::string> flows;
  std::vector<IdClassInterval> id_ranges;
  std::string default_class;
  std::optional<EndpointClockGates> clock_gating = std::nullopt;
  bool operator==(const SourcePlan &) const = default;
};
// One bank of a log bank target: where it sits in the target's window, and the output of the
// log bank switch it hangs on.
struct LogBank {
  RegisterBankPlan plan;
  std::uint64_t base = 0;
  unsigned branch = 0;
  std::map<std::string, std::vector<unsigned>> unreachable_words{};
  bool state_reachable = true;
  bool operator==(const LogBank &) const = default;
};
struct LogBankPlan {
  std::vector<LogBank> banks;
  // The clock domain of the banks and their loggers; empty: the target's.
  std::string domain{};
  bool operator==(const LogBankPlan &) const = default;
};
// What a branch adds to the names of its register stages: nothing on a target of one branch.
inline std::string log_bank_branch_suffix(const LogBankPlan &log_bank, unsigned branch) {
  return log_bank.banks.back().branch == 0 ? std::string{} : "/branch" + std::to_string(branch);
}
struct TargetPlan {
  unsigned tl_source_bits = 0, tl_size_bits = 2, tl_sink_bits = 0;
  unsigned tl_max_transfer_bytes = 4;
  std::string name;
  // An AXI3 target is an AXI4 target behind AXI3 ports (axi3).
  // The declared port protocol is independent of the internal engine protocol.
  Protocol external_protocol = Protocol::Axi4;
  bool wishbone_word = false, wishbone_retry = false, wishbone_pipelined = false;
  bool wishbone_burst_tags = false;
  Protocol protocol = Protocol::Axi4;
  bool axi3 = false, ahb5 = false;
  // The properties of an AXI5 or ACE5-Lite target (axi5_properties), an AXI4 target behind AXI5
  // ports.
  std::optional<Axi5Properties> axi5;
  // AWREGION and ARREGION ports (Target::region_port).
  bool region_port = false;
  // AWQOS and ARQOS of each scheduling level (Target::axqos_levels); empty has no port.
  std::vector<unsigned> axqos_levels;
  unsigned hmaster_bits = 0, hprot_bits = 4;
  bool hnonsec = false;
  std::vector<MappingPlan> mappings;     // in base order
  std::vector<TargetStripePlan> stripes; // in region base then member order
  // data_bits is the endpoint engine width (a narrow APB target keeps the network width) and
  // apb_bits a narrow APB target's physical width.
  unsigned local_bits = 32, data_bits = 32, apb_bits = 32, hresp_bits = 1, outstanding = 1;
  std::optional<TargetCapacitySplit> capacity_split = std::nullopt;
  std::optional<unsigned> wrap_start_words = std::nullopt; // Target::wrap_start_words
  // Target::flows: APB target interfaces, or the flow numbers in an AXI4 target's AxID.
  unsigned flows = 1;
  // AxID and AxLEN port widths of an AXI4 target; planning sets the default ID width when absent.
  std::optional<unsigned> id_bits, axi_len_bits;
  TargetIdPolicy id_policy = TargetIdPolicy::Automatic;
  // The explicit read block size in bytes. Zero disables interleaving.
  std::optional<unsigned> read_interleave_size;
  bool read_only = false, write_only = false, back_to_back = false, fixed_single = false,
       fixed_length = false, read_side_effects = false;
  bool logs_errors = false; // The target error record captures the original request address.
  // Some source sends its decode misses here (default_target); planning sets it.
  bool fallback = false;
  // Some source names this target as its translation_target; planning sets it.
  bool translation_target = false;
  std::optional<TargetAttributes> attributes;
  // AxUSER bit i: a constant or AttributeSource::User naming a network user flag by its index.
  std::vector<AttributeBit> user;
  unsigned data_user_bits = 0;
  unsigned response_user_bits = 0; // BUSER and RUSER port width
  std::optional<TargetTimeout> timeout;
  ExclusiveTarget exclusive{}; // mode None without support
  AtomicAccess atomic = AtomicAccess::None;
  // The state bits of the narrow-burst merge of a legacy upsized target, counted in its outlet
  // engine. Compact targets fuse width conversion directly into the outlet (fused_merge).
  std::optional<StateBits> upsize;
  bool fused_merge = false;
  // Its pipes in data flow order: arrival, dispatch, aw, w, ar, response.
  std::vector<EndpointPipe> pipes;
  // A log bank target (InternalNetwork): the banks it serves in place of APB ports.
  std::optional<LogBankPlan> log_bank;
  bool tilelink_packet_outlet() const {
    return external_protocol == Protocol::TlUh ||
           (external_protocol == Protocol::TlUl && outstanding > 1);
  }
  bool wishbone_packet_outlet() const { return wishbone_pipelined && outstanding > 1; }
  // The routing windows of its mappings, mapping by mapping in base order; of one flow's mappings
  // only with a flow.
  std::vector<AddressWindow> routes(std::optional<unsigned> flow = std::nullopt) const {
    std::vector<AddressWindow> out;
    for (const auto &m : mappings)
      if (!flow || m.flow == *flow)
        std::ranges::copy(m.routes, std::back_inserter(out));
    return out;
  }
  // The bits of a flow number, zero for one flow.
  unsigned flow_bits() const { return static_cast<unsigned>(std::bit_width(flows - 1)); }
  std::optional<EndpointClockGates> clock_gating = std::nullopt;
  bool operator==(const TargetPlan &) const = default;
};
// A connected (source, target) pair by index, with its packet limit in bytes (zero keeps the
// default) and the limit's configuration path.
struct PairPlan {
  unsigned source = 0, target = 0;
  std::uint64_t max_bytes = 0, boundary_bytes = 0;
  std::string limit_field{};
  bool operator==(const PairPlan &) const = default;
};
// The route of a source's decode misses: the default target, the window a miss moves into, its
// flow pair (target flow, lowest reaching route class), the winning mapping or stripe entry, its
// mode plane, and the error-log steering block and kept-bits mask.
struct MissRoute {
  unsigned target = 0;
  AddressWindow window{};
  unsigned target_path = 0, source_path = 0;
  std::size_t entry = 0;
  bool stripe = false;
  unsigned plane = 0;
  std::uint64_t kept_base = 0;
  std::uint64_t kept_bits = 0;
  bool operator==(const MissRoute &) const = default;
};
struct TargetReach {
  bool reached = false;
  std::vector<std::uint64_t> flows;
  bool operator==(const TargetReach &) const = default;
};
struct AddressHoles {
  unsigned count = 0;
  bool exact = true;
  bool operator==(const AddressHoles &) const = default;
};
// Compact endpoint-path indices in name order. The transaction word of a folded target ID
// (folds_target_id) is described from its lowest field upward.
struct TargetIdNumbering {
  unsigned initiator_bits = 0, target_bits = 0, sequence_bits = 0, direction_bits = 0;
  std::map<std::string, unsigned> initiators, targets;
  // The flows each numbered endpoint takes.
  std::map<std::string, unsigned> source_paths, target_paths;
  // For networks with more than 16 selectors, each count is a presence bit.
  std::map<std::string, AddressHoles> source_holes;
  struct Field {
    std::string_view name;
    unsigned bits = 0, lsb = 0;
  };
  std::array<Field, 4> fields() const {
    std::array<Field, 4> out{{{"direction", direction_bits},
                              {"sequence", sequence_bits},
                              {"source_path", initiator_bits},
                              {"target_path", target_bits}}};
    unsigned at = 0;
    for (auto &f : out) {
      f.lsb = at;
      at += f.bits;
    }
    return out;
  }
  unsigned shift(std::string_view name) const {
    const auto layout = fields();
    const auto at = std::ranges::find(layout, name, &Field::name);
    if (at == layout.end())
      throw std::logic_error("Unknown route field");
    return at->lsb;
  }
  bool operator==(const TargetIdNumbering &) const = default;
};
// What a target's AxID port carries (docs/transactions.md#target-identifiers), from its lowest
// bit: the target flow of the burst (flow_bits), the index of the request's route class among
// those that reach the target (index_bits), the initiator AxID (id_bits, the widest of those
// initiators). flows lists the route classes by that index: initiators in name order, the classes
// of each in local order. An ID composed this way depends only on the initiators connected to
// the target. A port narrower than the three fields carries the folded form instead
// (folds_target_id).
struct TargetIdLayout {
  struct Flow {
    unsigned source = 0, flow = 0;
    bool operator==(const Flow &) const = default;
  };
  unsigned flow_bits = 0, index_bits = 0, id_bits = 0;
  std::vector<Flow> flows;
  unsigned bits() const { return flow_bits + index_bits + id_bits; }
  bool operator==(const TargetIdLayout &) const = default;
};
// Derived once after route planning, indexed by source position. Either misses complete locally
// at the source (local = true, route = nullopt) or route to a target window (route set).
struct SourceMissPlan {
  bool local = false;
  std::optional<MissRoute> route;
  bool operator==(const SourceMissPlan &) const = default;
};
struct RouteIndex {
  std::vector<std::vector<TargetReach>> reaching;
  std::vector<SourceMissPlan> miss_plans;
  TargetIdNumbering target_ids;
  std::vector<TargetIdLayout> target_id_layouts; // by target
  bool operator==(const RouteIndex &) const = default;
};
// The names of records in order.
template <class Records> std::vector<std::string> names(const Records &records) {
  std::vector<std::string> out;
  std::ranges::transform(records, std::back_inserter(out), [](const auto &r) { return r.name; });
  return out;
}
// The word of a link without an explicit one, between end words from and to: the narrower end
// word that still carries the bandwidth of the slower end, at a frequency of 1 / period. With
// either period absent (one domain, or untimed domains) the ends count as equally fast, which
// takes the narrower word. Bandwidths are compared scaled by both periods.
inline unsigned edge_word(unsigned from, unsigned to, std::optional<ClockPeriod> from_ps,
                          std::optional<ClockPeriod> to_ps) {
  if (!from_ps || !to_ps || from == 0 || to == 0)
    return std::min(from, to);
  const auto unit = std::gcd(from, to);
  const auto f = from / unit, t = to / unit;
  const auto tf = *from_ps, tt = *to_ps;
  const auto slower = std::min(tt * f, tf * t);
  const bool from_fits = tf * f >= slower, to_fits = tt * t >= slower;
  return from_fits && to_fits ? std::min(from, to) : from_fits ? from : to;
}
// One switch of one direction: its hardware identity (req_node<k>, rsp_node<k>), its configured
// name and its transport word.
struct NodePlan {
  std::string id, name;
  unsigned word_bytes = 0;
  bool operator==(const NodePlan &) const = default;
};
// One stage of a link in data flow order, clocked by domain: a register slice (Pipe), a 2:1 width
// adapter of the width adapter chain (width_adapter.hpp) or the link's clock adapter (the
// ClockCut of that name).
enum class StageKind : std::uint8_t { Pipe, Adapter, Crossing };
// The pipes of one stage list (LinkStages::pipes).
inline constexpr std::size_t link_stage_pipes_max = 64;
struct StagePlan {
  StageKind kind = StageKind::Adapter;
  // Binding stem: pipeline/<link>, pipeline/<link>/out, pipeline/<link>/<side>/<word>/<index> for
  // a pipe of a stage list, adapter/<segment>/<hop> or cut/<link>. An adapter's segment is the
  // link, or <link>/link-in and <link>/link-out around an explicit link word; the receiver side
  // of a link without one is <link>/link-out too.
  std::string name, domain, segment;
  bool response = false, serializer = false; // serializer: wide -> narrow
  unsigned wide_bytes = 0, narrow_bytes = 0; // a pipe holds words of wide_bytes
  LinkPipeline pipe{};
  // The receiver's side: the crossing, the receiver's adapters and the pipes among and after them.
  bool receiver = false;
  // A pipe of a stage list: the list (LinkPlan::lists) and the pipe's place in it.
  std::optional<std::pair<unsigned, unsigned>> listed = std::nullopt;
  bool operator==(const StagePlan &) const = default;
};
// One link of one direction, "<req|rsp>/<from>><to>", between two placed objects (source/<name>,
// target/<name>, req/<node>, rsp/<node>): an endpoint attachment or a switch edge. Its stages are
// the sender pipe and adapters in the sender domain, the crossing, then the receiver adapters and
// pipe in the receiver domain (link_stages), with the pipes of the stage lists at their positions.
// A switch edge takes links[].sender_pipeline, links[].pipeline and links[].stages; an attachment
// takes its pipeline at the switch end.
struct LinkPlan {
  std::string name, from, to, from_domain, to_domain;
  bool response = false;
  unsigned from_bytes = 0, to_bytes = 0;
  // The explicit link word: adapt to it before the crossing and to the receiver after it.
  std::optional<unsigned> word;
  // The word without an explicit one (edge_word), placed the same way.
  unsigned edge_bytes = 0;
  LinkPipeline out_pipe{}, in_pipe{};
  // The stage lists of a switch edge and the configured names of its switches.
  std::vector<LinkStages> lists;
  std::string from_name, to_name;
  // The words that pass the positions of each side, in data flow order: the side's start word,
  // then the output word of each of its adapters.
  std::vector<unsigned> sender_words, receiver_words;
  std::vector<StagePlan> stages;
  bool from_split = false, split = false, to_split = false, read_lane = false;
  bool joins(bool receiver) const {
    return !read_lane && (receiver ? split && !to_split : from_split && !split);
  }
  std::string join_id(bool receiver) const {
    return "join/" + name + (receiver ? "/receiver" : "/sender");
  }
  unsigned crossing_bytes() const { return word.value_or(edge_bytes); }
  bool operator==(const LinkPlan &) const = default;
};
// The resolved arbiter of one physical output, shared by its read and write
// packets: candidates in hardware index order and the policy chosen for them.
struct ArbiterPlan {
  bool response = false;
  std::string node, output;
  std::vector<std::string> candidates;
  treadle::Spec spec;
  bool overridden = false; // set per output rather than by the default
  bool operator==(const ArbiterPlan &) const = default;
};
// Clock placement for an actual directed burst graph. Keys are scoped to
// source/<name>, target/<name>, req/<node>, rsp/<node>; request and response
// nodes with the same spelling remain distinct objects.
struct ClockRootPlan {
  std::string name, clock_port;
  std::optional<ClockPeriod> period_ps;
  bool operator==(const ClockRootPlan &) const = default;
};

struct ClockPlacement {
  // Domain order names the clock_domains[i] diagnostics; crossing order names
  // the clock_crossings[i] diagnostics.
  std::vector<DomainPlan> domains;
  std::map<std::string, std::string> objects;
  std::vector<ClockCrossing> crossings;
  // Synchronizer stages of a crossing without its own; absent means 2.
  std::optional<unsigned> synchronizer_stages;
  std::vector<ClockRootPlan> roots;
  bool operator==(const ClockPlacement &) const = default;
};
struct AsyncClockCut {
  CrossingDepth depth{};
  unsigned count_bits = 0, index_bits = 0;
  unsigned synchronizer_stages = 0;
  bool reset_handshake = false;
  bool operator==(const AsyncClockCut &) const = default;
};
struct RelatedClockCut {
  CrossingDepth depth{};
  unsigned count_bits = 0, index_bits = 0;
  bool fast = false;
  bool operator==(const RelatedClockCut &) const = default;
};
struct EdgeAlignedCut {
  bool slow_pipeline = true;
  bool slow_from_sender = false;
  bool operator==(const EdgeAlignedCut &) const = default;
};
struct RelatedLogCut {
  std::string log;
  unsigned probe = 0;
  std::string probe_scope() const {
    return "observe/" + log + "/probe" + std::to_string(probe) + ".";
  }
  bool operator==(const RelatedLogCut &) const = default;
};
using ClockCutOptions = std::variant<AsyncClockCut, RelatedClockCut, EdgeAlignedCut, RelatedLogCut>;
// One explicitly classified adapter per cut. Only AsyncClockCut has Gray-count synchronizers.
struct ClockCut {
  std::string name, segment, from_domain, to_domain;
  std::vector<std::pair<std::string, unsigned>> fields;
  unsigned payload_bits = 0;
  ClockCutOptions options = AsyncClockCut{};
  bool operator==(const ClockCut &) const = default;
};
// A common policy for every physical switch output without an override.
struct ArbitrationDefaults {
  std::optional<treadle::Policy> policy = treadle::Policy::RoundRobin;
  treadle::Policy choose(unsigned) const { return policy.value_or(treadle::Policy::RoundRobin); }
  bool operator==(const ArbitrationDefaults &) const = default;
};
// One per-output override, keyed in NetworkPlan::output_arbitration by
// "<req|rsp>/<node>><output>" (output "node/<id>" or "endpoint/<name>"). priority lists candidate
// keys ("node/<id>", "endpoint/<name>") highest first; field is the configuration path for
// diagnostics.
struct OutputArbiterRequest {
  treadle::Policy policy = treadle::Policy::RoundRobin;
  std::vector<std::string> priority;
  std::string field;
  bool operator==(const OutputArbiterRequest &) const = default;
};
// One aligned block of an observed target's mappings and its per-target decode entry index.
struct ObservedBlock {
  std::uint64_t base = 0, size = 0;
  unsigned entry = 0;
  bool operator==(const ObservedBlock &) const = default;
};
// How one source reaches an observed target: its visible decode entries, whether its route keeps
// an AxID, and its decode miss pair and kept address mask.
struct ObservedSource {
  unsigned source = 0;
  std::vector<ObservedBlock> blocks;
  // Its route carries its AxID when true.
  bool keeps_id = false;
  // A miss of this source here: its (target, entry) pair and kept address mask.
  unsigned miss_target = 0, miss_entry = 0;
  std::uint64_t miss_mask = 0;
  bool operator==(const ObservedSource &) const = default;
};
struct ObservedTarget {
  unsigned target = 0;
  std::vector<ObservedSource> sources;
  std::optional<unsigned> entry_address_bits;
  bool operator==(const ObservedTarget &) const = default;
};
// One first-error logger (error_logger.hpp), its bank on a log bank target.
struct ErrorLogPlan {
  ErrorLoggerPlan logger;
  unsigned log_bank = 0;
  unsigned bank = 0; // the first logger's in the target's banks; the chain's follow it
  std::vector<ObservedTarget> observed;
  // Per-log compact endpoint indices in ascending name order.
  std::map<std::string, unsigned> initiators, targets;
  // Per-watched-target decode entries in target mapping declaration order.
  std::map<std::string, std::vector<AddressWindow>> entries;
  // Per-observed-initiator reachable entry indices per watched target.
  std::map<std::string, std::map<std::string, std::vector<unsigned>>> reachable_entries;
  // Per-single-target-initiator unreachable (target, entry) miss pair.
  std::map<std::string, std::pair<unsigned, unsigned>> miss_values;
  // A record keeps the whole address and every user flag (ErrorLogRequest).
  bool whole_record = false;
  // Explicit low address bits kept on target errors; absent uses default 8.
  std::optional<unsigned> target_address_bits = std::nullopt;
  std::vector<std::string> parity_domains = {};
  bool operator==(const ErrorLogPlan &) const = default;
};
// The network plan, built once from the validated definition (build_network_plan): the settings
// it reads from the definition, the admitted routes, adapter chains, the burst control bundle, the
// resource and wait obligations and, for an explicitly clocked graph, the clock placement.
struct NetworkPlan {
  std::string name;
  unsigned address_bits = 32;
  // Carry the decode class for initiator responses or error records.
  bool failure_classes = false;
  // Carry three-bit internal response result codes (message.hpp point 8).
  // extended_result tracks untranslated PRI translation faults (also widens error log classes).
  // extended_read_ok tracks PREFETCHED / OKAYDIRTY read success codes; extended_write_result tracks
  // DEFER / UNSUPPORTED write response codes.
  bool extended_result = false;
  bool extended_read_ok = false;
  bool extended_write_result = false;
  unsigned result_bits() const {
    return (extended_result || extended_read_ok || extended_write_result) ? 3U : 2U;
  }
  // Memory tagging (message.hpp point 21): tag_op and payload granules when some tagged initiator
  // reaches a tagged target; tag_match when a standard initiator reaches a standard target.
  bool memory_tags = false;
  bool tag_match = false;
  // transport.max_outstanding, id_table_entries and transport_word_bytes as written (map only).
  unsigned max_outstanding = 1;
  std::optional<unsigned> id_table_entries;
  unsigned transport_word_bytes = 0;
  // The map's topology record as JSON text; it has "generated" without an explicit topology.
  std::string topology_record;
  ArbitrationDefaults arbitration;
  std::map<std::string, OutputArbiterRequest> output_arbitration;
  // The domain of the same-domain composition; a clocked graph places every endpoint and
  // directional switch explicitly.
  DomainPlan domain{"main"};
  std::optional<ClockPlacement> placement;
  std::vector<ResetPort> reset_ports;
  std::vector<TestPort> test_ports;
  std::vector<EnablePort> enable_ports;
  std::vector<UngatePort> ungate_ports;
  // Address inputs and selectors in name order; mode planes take plane_bits transport address bits
  // from plane_shift (the global address width) up (mode_planes).
  std::vector<AddressInput> address_inputs;
  std::vector<AddressSelector> address_selectors;
  unsigned plane_shift = 0, plane_bits = 0;
  bool clock_gating = false;
  ResetCoverage reset_coverage = ResetCoverage::All;
  // transport.link_parity: the protected parts of every link fragment.
  LinkParity link_parity{};
  TechnologyCells cells;
  // Until planned, exchange.request.graph and exchange.response.graph hold the switch graphs.
  ExchangePlan exchange;
  // Joint resource and wait obligations after alias merging. Switch objects carry no payload:
  // leaves alias the source descriptors, response leaves alias the reserved completions, and the
  // merges keep only owner state. Width adapters register as edge_pipeline resources (their
  // pipeline storage is inventoried) but add no wait edges: their waits coincide with the
  // message-level transfer wait of the segment they subdivide. A clocked plan replaces the
  // same-domain terminals with per-domain releases and routes the waits through the crossings.
  CrossGraph graph;
  // Sources and targets in name order, the connected pairs in (source, target) order and the
  // decode table.
  std::vector<SourcePlan> sources;
  std::vector<TargetPlan> targets;
  std::vector<ErrorLogPlan> error_logs;
  // Some error logger may record a decode miss's whole address: the transport keeps it.
  bool observes_miss_address = false;
  std::vector<PairPlan> pairs;
  std::vector<DecodeEntry> decode;
  std::vector<StripePlan> stripes;
  RouteIndex route_index;
  // Switches of both directions in identity order; the links of each direction (request first) in
  // graph order: entry attachments, switch edges, exit attachments.
  std::vector<NodePlan> nodes;
  std::vector<LinkPlan> links;
  unsigned source_bits = 0;
  // True when any switch node carries a transport word wider than the endpoint word; the flat
  // profile then switches channels to fragment layouts.
  bool laddered = false;
  unsigned burst_data_bits = 32, burst_id_bits = 0, packet_len_bits = 8; // ID, length: derived
  unsigned burst_source_data_bits = 32;
  // Some source or target data width differs from burst_data_bits: every endpoint attaches at its
  // own width.
  bool per_endpoint = false;
  // A target data width differs from burst_data_bits. upsize_targets selects the mergers.
  bool per_target = false;
  // Weft response steering tag width (message.hpp point 12): enough bits to number the bursts in
  // flight of the largest source capacity; zero when every source keeps one.
  unsigned burst_tag_bits = 0;
  // Weft route path width (message.hpp point 14): with a switch input whose routes of one exit
  // leave by different outputs where the exit and entry alone cannot choose (a response split,
  // or a request split between the route classes of one initiator), enough bits for the most route
  // classes of an initiator and the most return paths into one; zero otherwise.
  unsigned burst_path_bits = 0;
  // The low bits of the route path that tell the route classes of `source` apart. Zero without the
  // field, else at most burst_path_bits, which fits the most classes of any initiator.
  unsigned route_class_bits(const SourcePlan &source) const {
    return burst_path_bits && source.flows.size() > 1
               ? static_cast<unsigned>(std::bit_width(source.flows.size() - 1))
               : 0;
  }
  // Weft scheduling level width of the endpoint request faces (message.hpp point 15): three bits
  // when some source maps its AxQOS to levels (InitiatorQos::axqos_map), zero otherwise. The
  // transport carries it on every packet of a network with levels (transport_level_bits).
  unsigned burst_level_bits = 0;
  // Network user flags (message.hpp point 13), transport.user_flags in order; zero without them.
  unsigned burst_user_bits = 0, burst_response_user_bits = 0;
  // The byte group layout (axi5_ports.hpp): the data user bits per byte, and the poison and trace
  // bits where some initiator and some target have the ports. data_user_bits_per_byte is its width.
  ByteGroups byte_groups;
  unsigned data_user_bits_per_byte = 0;
  // AHB5 request metadata above the named flags: optional exclusive
  // controls, presence, HPROT and HMASTER.
  bool ahb5 = false, ahb5_pair = false;
  unsigned hmaster_bits = 0;
  // AXI5 request attributes above the AHB5 metadata, the top bits of burst_user_bits.
  Axi5Attributes axi5_attributes;
  // BurstProfile::record_bits, with an error logger whose lengths vary.
  unsigned burst_record_bits = 0;
  std::vector<std::string> user_flags;
  // BurstProfile::audit_bits and the audit flags in name order, the order a record keeps
  // them.
  unsigned burst_audit_bits = 0;
  std::vector<std::string> audit_flags;
  // The global address width of the endpoint faces.
  unsigned burst_address_bits = 32;
  // The transport layout (message.hpp point 16): the address bits a packet keeps between its
  // source and its target and the request route field.
  unsigned transport_address_bits = 32, target_bits = 0;
  // Transport fragment occupancy bits, from the widest endpoint word: six up to 32 bytes, seven for
  // 64 and eight for 128 (512/1024-bit attachments).
  unsigned occupancy_bits = 6;
  // Exclusive access: some target has network or target support. It adds the Weft exclusive fields
  // (message.hpp contract point 11) to every channel; false keeps the layout and bytes of the
  // default.
  bool exclusive = false;
  // Atomic transactions: true when some atomic initiator reaches a target with atomic support.
  // Adds the Weft atomic and pair_tag request fields (message.hpp point 22); false keeps the
  // layout and bytes of definitions without atomics.
  bool atomic = false;
  unsigned burst_pair_tag_bits = 0;
  // Every physical switch output with two or more candidates, keyed "<req|rsp>/<node>><output>";
  // burst profile only.
  std::map<std::string, ArbiterPlan> arbiters;
  // The response transport carries the segment marker cut (message.hpp point 17): some target
  // interleaves read data (interleaved_target) and some response switch output arbitrates.
  bool response_segments = false;
  // Some response link widens: its assembler gathers runs (message.hpp point 18).
  bool response_runs = false;
  // The address bits of the widest word a response run gathers to; zero without runs.
  unsigned response_run_bits() const {
    unsigned widest = 0;
    for (const auto &link : links)
      if (link.response)
        for (const auto &stage : link.stages)
          if (stage.kind == StageKind::Adapter && !stage.serializer)
            widest = std::max(widest, stage.wide_bytes);
    return widest ? static_cast<unsigned>(std::countr_zero(widest)) : 0U;
  }
  // Clock placement (plan_clocking), by domain name; empty for the same-domain composition, whose
  // every other clock field below stays empty or zero.
  std::vector<DomainPlan> domains;
  // The domain of every placed object (source/<name>, target/<name>, req/<node>, rsp/<node>) and
  // physical resource.
  std::map<std::string, std::string> object_domains, resource_domains;
  std::vector<ClockCut> cuts;
  // fifo_payload_bits counts every slot and receive register; fifo_control_bits
  // counts indexes, counts, out_valid and count synchronizer stages.
  unsigned fifo_control_bits = 0, fifo_payload_bits = 0;
  // Explicit depths and synchronizer stages by directed (sender, receiver)
  // domain pair; the other pairs take synchronizer_stages.
  std::map<std::pair<std::string, std::string>, unsigned> explicit_depths, explicit_stages;
  unsigned synchronizer_stages = 0;
  // The reset handshake of every crossing: explicit per pair, else on with two or more reset
  // ports.
  std::map<std::pair<std::string, std::string>, bool> explicit_handshakes;
  bool reset_handshake = false;
  // The dependency graph of this plan and its check (dependency_graph.hpp).
  DependencyGraph dependency;
  DependencyReport dependency_report;
  EndpointViewReport endpoint_view_report;
  bool clocked() const { return !domains.empty(); }
  std::optional<EndpointClockGates> endpoint_gating(const std::string &owner) const {
    const auto endpoint_name = owner.substr(owner.find('/') + 1);
    if (owner.starts_with("source/")) {
      const auto it = std::ranges::find(sources, endpoint_name, &SourcePlan::name);
      return it == sources.end() ? std::nullopt : it->clock_gating;
    }
    if (owner.starts_with("target/")) {
      const auto it = std::ranges::find(targets, endpoint_name, &TargetPlan::name);
      return it == targets.end() ? std::nullopt : it->clock_gating;
    }
    return std::nullopt;
  }
  const TargetPlan &target(std::string_view key) const {
    const auto it = std::ranges::lower_bound(targets, key, {}, &TargetPlan::name);
    if (it == targets.end() || it->name != key)
      throw std::out_of_range("No target " + std::string(key));
    return *it;
  }
  // The packet group of a target flow: the flows of the targets before it, then its flow (the
  // target's index without target flows).
  unsigned flow_group(unsigned index, unsigned flow) const {
    return std::accumulate(targets.begin(), targets.begin() + index, flow,
                           [](unsigned sum, const TargetPlan &t) { return sum + t.flows; });
  }
  unsigned target_index(std::string_view key) const {
    return static_cast<unsigned>(&target(key) - targets.data());
  }
  const NodePlan &node(std::string_view id) const {
    const auto it = std::ranges::lower_bound(nodes, id, {}, &NodePlan::id);
    if (it == nodes.end() || it->id != id)
      throw std::out_of_range("No switch " + std::string(id));
    return *it;
  }
  // A key naming a switch identity ("node/<id>") by its configured name; other keys unchanged.
  std::string label(const std::string &key) const {
    const auto it =
        std::ranges::find(nodes, key.substr(std::min<std::size_t>(5, key.size())), &NodePlan::id);
    return key.starts_with("node/") && it != nodes.end() ? "node/" + it->name : key;
  }
  // Every width adapter stage in link order.
  std::vector<StagePlan> adapters() const {
    std::vector<StagePlan> out;
    for (const auto &link : links)
      std::ranges::copy_if(link.stages, std::back_inserter(out),
                           [](const StagePlan &s) { return s.kind == StageKind::Adapter; });
    return out;
  }
  // Whether a source reaches a conditional mapping: its engine then holds a mode plane per
  // direction.
  bool decodes_modes(unsigned source) const {
    return std::ranges::any_of(pairs, [&](const PairPlan &x) {
      return x.source == source &&
             std::ranges::any_of(targets[x.target].mappings,
                                 [](const MappingPlan &m) { return m.plane; });
    });
  }
  // Some source sets a scheduling level, fixed or by its marker.
  bool levels() const {
    return std::ranges::any_of(sources, [](const SourcePlan &s) {
      return s.qos.levels.write || s.qos.levels.read || s.qos.picks() || !s.qos.axqos_map.empty();
    });
  }
  // Some source maps its AxQOS to levels: request packets then carry a level field.
  bool mapped() const {
    return std::ranges::any_of(sources,
                               [](const SourcePlan &s) { return !s.qos.axqos_map.empty(); });
  }
  // A target drives AxQOS from the levels of a network with levels: its requests carry the field.
  bool level_targets() const {
    return levels() && std::ranges::any_of(
                           targets, [](const TargetPlan &t) { return !t.axqos_levels.empty(); });
  }
  // The scheduling levels a packet may take: 0 to the highest configured level.
  unsigned level_count() const {
    unsigned top = 0;
    for (const auto &s : sources) {
      top = std::max({top, s.qos.levels.write, s.qos.levels.read});
      if (!s.qos.axqos_map.empty())
        top = std::max(top, s.qos.axqos_map.back());
      if (const auto &g = s.qos.marker)
        top = std::max({top, g->under_level, g->over_level});
    }
    return top + 1;
  }
  // The transport level field width (message.hpp point 15): three bits with scheduling levels.
  unsigned transport_level_bits() const { return levels() ? 3 : 0; }
  // The width of the inherited level sideband (thermometer: bit k is set while some packet it
  // covers is above level k), zero without levels above zero.
  unsigned inherited_level_bits() const { return levels() ? level_count() - 1 : 0; }
  // Some source has a marker.
  bool has_marker() const {
    return std::ranges::any_of(sources, [](const SourcePlan &s) { return s.qos.picks(); });
  }
  // The routing windows of every target in target order.
  std::vector<AddressWindow> windows() const {
    std::vector<AddressWindow> out;
    for (const auto &t : targets)
      std::ranges::copy(t.routes(), std::back_inserter(out));
    return out;
  }
  unsigned stages(const std::string &sender, const std::string &receiver) const {
    const auto it = explicit_stages.find({sender, receiver});
    return it == explicit_stages.end() ? synchronizer_stages : it->second;
  }
  // The domain of an error log's logger; only a clocked network asks.
  const std::string &observer_domain(const std::string &observer_name) const {
    const auto &observer = *std::ranges::find_if(
        error_logs, [&](const auto &o) { return o.logger.name == observer_name; });
    const auto &served = targets[observer.log_bank];
    return served.log_bank->domain.empty() ? object_domains.at("target/" + served.name)
                                           : served.log_bank->domain;
  }
  bool handshake(const std::string &sender, const std::string &receiver) const {
    const auto it = explicit_handshakes.find({sender, receiver});
    return it == explicit_handshakes.end() ? reset_handshake : it->second;
  }
  bool operator==(const NetworkPlan &) const = default;
};
// The route class of a source AxID in its total interval partition.
unsigned id_flow(const SourcePlan &source, std::uint64_t id);
// Definition queries shared by the definition checks (validation.cpp) and build_network_plan.
bool connects(const Definition &d, const std::string &source, const std::string &target);
// Whether it connects one flow pair of them (ConnectivityEntry).
bool connects(const Definition &d, const std::string &source, unsigned source_path,
              const std::string &target, unsigned target_path);
// Whether a v2+ AXI5/ACE5-Lite initiator with mmu_flow reaches a v2+ target with mmu_flow.
bool has_translation_fault_path(const Definition &d);
// The flow pairs (initiator, target, route class, target flow) of connected pairs that the
// matrix leaves out.
std::set<std::tuple<std::string, std::string, unsigned, unsigned>>
unconnected_flows(const Definition &d);
bool apb_initiator(const Initiator &initiator);
// The AXI5 request ports of an endpoint: the AXI4 ports without AXI5 properties. The properties
// come from axi5_properties, which fills in the defaults of the protocol.
Axi5RequestPorts axi5_request_ports(const std::optional<Axi5Properties> &properties);
// An AXI5 or ACE5-Lite port.
bool axi5_port(std::optional<Protocol> protocol);
// The AXI5 properties of an axi5 or ace5_lite endpoint with the defaults of its protocol for the
// shareable fields; none for another protocol.
std::optional<Axi5Properties> axi5_properties(std::optional<Protocol> protocol,
                                              const std::optional<Axi5Properties> &properties,
                                              bool default_atomic = false);
// Whether an AXI5 endpoint has data side ports (data user, poison or trace) in a network with byte
// groups: its burst components then move each group with its data byte.
bool data_side(const NetworkPlan &plan, const std::optional<Axi5Properties> &axi5,
               unsigned data_user_bits);
// Whether the width converters of an endpoint move each byte group with its data byte: an AXI5
// endpoint with data side ports, or an AHB5 endpoint with HWUSER and HRUSER.
bool moves_groups(const NetworkPlan &plan, const SourcePlan &s);
bool moves_groups(const NetworkPlan &plan, const TargetPlan &t);
Axi5DataPorts axi5_data_ports(const std::optional<Axi5Properties> &axi5, unsigned data_user_bits);
Axi5EchoPorts axi5_echo_ports(const std::optional<Axi5Properties> &axi5);
// A full AXI burst port: AXI4, AXI5, ACE5-Lite or AXI3, which the network carries as AXI4 (absent
// counts as AXI4).
bool full_axi(std::optional<Protocol> protocol);
// An AXI4, AXI5 or ACE5-Lite port: AXI4 bursts and signals without the AXI3 differences (absent
// counts as AXI4).
bool axi4_port(std::optional<Protocol> protocol);
bool axi_response_protocol(std::optional<Protocol> protocol);
unsigned source_engine_width(const Initiator &initiator, unsigned fallback);
// The network data width (transport.data_width, else the narrowest endpoint engine width, at most
// 64 bits) and the source width default.
unsigned network_data_width(const Definition &d);
unsigned source_data_width(const Definition &d, unsigned network_bits);
// The {source, AxID} keys of read-write sources that can reach a target: zero when no exclusive
// access can arrive.
unsigned exclusive_keys(const Definition &d, const Target &t);
unsigned exclusive_reservation_limit(const Definition &d, const Target &t);
// The hardware identity of each switch of one graph, by configured name: req_node<k> or
// rsp_node<k> in name order, skipping endpoint names (wreq_, wrsp_, rreq_ and rrsp_node<k> for
// separate read and write paths).
std::map<std::string, std::string> switch_identities(const Definition &d,
                                                     const ExchangeGraph &graph, bool response,
                                                     Carried carried = Carried::Both);
// Whether the definition is an explicitly clocked graph.
bool clocked_graph(const Definition &d);
// The mappings of every target cut into aligned power-of-two blocks, where blocks overlap the
// smaller one decoding (definition order of blocks: size, then base). Per target and mapping the
// routing windows its blocks keep (merged, then whole-page runs and power-of-two sub-pages) and,
// per block holding another mapping, its packet boundary: the smallest of the block size and of
// the alignments of the mappings directly inside it, except one starting at the block base or at
// another's end. overlaps lists (outer, inner, same size) block pairs.
struct MappingLayout {
  std::vector<std::vector<
      std::pair<std::vector<AddressWindow>, std::vector<std::pair<AddressWindow, std::uint64_t>>>>>
      mappings;
  std::set<std::tuple<std::pair<unsigned, unsigned>, std::pair<unsigned, unsigned>, bool>> overlaps;
};
MappingLayout layout_mappings(const Definition &d);
// Mode planes (docs/address-map.md#address-selectors): each distinct mapping condition, in
// condition order, takes plane 1, 2, ... of the transport address space, at address bits
// address_width and up; mappings without one stay in plane 0. Mappings of different planes never
// overlap there. A window as naturally aligned power-of-two blocks, lowest first.
std::vector<AddressWindow> aligned_blocks(const AddressWindow &window);
std::vector<std::map<std::string, bool>> mode_planes(const Definition &d);
unsigned plane_bits(const Definition &d);
unsigned mapping_plane(const Definition &d, const AddressMapping &m);
// Plans the network of a definition that passed the definition checks (network_plan.cpp): the
// switch graphs and their arbitration, the composition and clock planning stages, then the
// capability rules (capability.hpp) and the obligation self-check.
// What a network plan takes beside the definition and users cannot ask for yet.
struct ErrorLogRequest {
  std::string name;
  std::string log_bank; // the log bank target whose bank holds the logger
  std::vector<std::string> targets;
  std::vector<unsigned> excluded_classes;
  // Records keep a packet's whole transport address and every user flag.
  bool whole_record = false;
  // The values a record's flags must have for it to enter the logger; a flag not named may have
  // any.
  std::map<std::string, bool> user_filters{}, audit_filters{};
  // Where the logger's bank sits on the log bank target.
  std::uint64_t base = 0;
  // The record leaves to the next logger though this one logs it.
  bool pass_all = false;
  // The loggers after this one in the error log's chain.
  struct Chained {
    std::vector<unsigned> excluded_classes;
    std::map<std::string, bool> user_filters, audit_filters;
    std::uint64_t base = 0;
    bool pass_all = false;
    bool automatic_base = false;
  };
  std::vector<Chained> chain{};
  bool automatic_base = false;
  // The clock domain of the logger and its bank; empty: the log bank target's.
  std::string clock_domain = {};
  unsigned serial_word_bits = 32;
  bool capture_class = true;
  std::optional<unsigned> target_address_bits = std::nullopt;
  bool watch_parity = false;
};
// Audit flags apart from the user flags: each request carries them from its source to its
// target, where only an error logger reads them. They grant and deny nothing.
struct AuditFlagsRequest {
  std::vector<std::string> flags;
  // Per source, the driver of each flag.
  std::map<std::string, std::map<std::string, AttributeBit>> drivers;
};
struct InternalNetwork {
  // Targets by name that serve a register bank instead of their APB4 ports.
  std::map<std::string, RegisterBankPlan> log_bank_targets;
  std::vector<ErrorLogRequest> error_logs;
  AuditFlagsRequest audit;
};
Result<NetworkPlan> build_network_plan(const Definition &definition,
                                       const InternalNetwork &internal = {},
                                       const ValidationOptions &limits = {});
} // namespace nocloom::detail
